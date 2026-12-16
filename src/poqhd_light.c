/*
 * PoqHD light: the engine's 16 bit lighting, redone.
 *
 * The engine lights the scene and sprites through a grid of light levels
 * (one byte per 4x4 pixel cell) and 18 precomputed 64K colour tables, one
 * per level. Each table scales R, G and B by a level dependent factor (blue
 * less than red and green at night) and truncates. Five functions use them:
 *
 *   0xB35010  whole scene, level per cell
 *   0xB34460  opaque sprite, level per cell
 *   0xB33F80  50% transparent sprite, level per cell, halving with truncation
 *   0xB348B0  object sprite, levels along the grid row under its base
 *   0xB34CF0  sprite with one fixed level (also 0xB348B0's fallback)
 *
 * Shortcuts of their time: light in 4x4 blocks and up to 16 visible steps,
 * truncation that cuts a dark sprite's 32 shades down to about 13, a 50%
 * blend that darkens and drops the green LSB, an integer division per pixel,
 * and slightly different grid lookups per function (an object's base could
 * be lit one cell off from the ground under it).
 *
 * Here every function uses one per pixel light value, bilinear between cell
 * centres, and multiplies exactly by the factors recovered from the game's
 * own tables, then dithers to 565 (the renderer's deband pass smooths the
 * dither). Average brightness matches the truncating original, fully lit
 * pixels are bit exact. Anything unusual (other cell sizes, other bit
 * depths, tables that are not plain per channel factors) goes to the
 * original code.
 */
#include <windows.h>
#include <emmintrin.h>
#include <immintrin.h>
#include <cpuid.h>
#include "core.h"
#include "poqhd.h"

/* Poq.exe (build 8087562): incremental-link thunks and the functions they jump to */
static const struct { DWORD thunk, target; } HOOKS[] =
{
    { 0x8BF7, 0xA5010 },    /* scene */
    { 0x9381, 0xA4460 },    /* opaque sprite */
    { 0x5AAB, 0xA3F80 },    /* transparent sprite */
    { 0x9318, 0xA48B0 },    /* object sprite */
    { 0x30F8, 0xA4CF0 },    /* fixed level sprite */
};

/* light manager */
#define LIGHT_CELL              0x60
#define LIGHT_AMBIENT           0x64    /* byte: level used outside the grid */
#define LIGHT_TABLES            0x65

/* light grid */
#define GRID_STRIDE             0x1C
#define GRID_ROWS               0x20
#define GRID_LEVELS             0x28

/* DBUF / VPaper */
#define DBUF_RECT               0x04
#define DBUF_BPP                0x40
#define DBUF_DIRECTION          0x5A    /* DBUF: signed WORD row direction; VPaper: RLE data pointer */
#define DBUF_PITCH              0x5C
#define DBUF_PREPARE            0x44
#define DBUF_UNPREPARE          0x48

#define LEVELS                  18
#define STEPS                   16      /* light resolution between two levels */
#define KTAB                    ((LEVELS - 1) * STEPS + 1)
#define MAX_COLUMNS             2048

typedef struct
{
    int x, y, w, h;
    int extra;
} GRECT;

typedef void(__fastcall* SCENEPROC)(BYTE* mgr, void* edx, BYTE* dst, BYTE* src, BYTE* grid, GRECT rect);
typedef int(__fastcall* SPRITEGRIDPROC)(BYTE* mgr, void* edx, BYTE* dst, BYTE* spr, BYTE* grid, int x, int y, GRECT* clip);
typedef int(__fastcall* SPRITEROWPROC)(BYTE* mgr, void* edx, BYTE* dst, BYTE* spr, BYTE* grid, int x, int y, GRECT* clip, int base_y);
typedef int(__fastcall* SPRITELEVELPROC)(BYTE* mgr, void* edx, BYTE* dst, BYTE* spr, int x, int y, int level, GRECT* clip);
typedef int(__fastcall* GRECTINTERSECTPROC)(GRECT* self, void* edx, const GRECT* other);
typedef void(__fastcall* GRECTDTORPROC)(GRECT* self);
typedef BYTE* (__fastcall* PREPAREPROC)(BYTE* self, void* edx, void* rect);
typedef void(__fastcall* UNPREPAREPROC)(BYTE* self);

static SCENEPROC g_scene_orig;
static SPRITEGRIDPROC g_opaque_orig;
static SPRITEGRIDPROC g_blend_orig;
static SPRITEROWPROC g_row_orig;
static SPRITELEVELPROC g_level_orig;
static GRECTINTERSECTPROC g_rect_intersect;
static GRECTDTORPROC g_rect_dtor;

/*
 * Per channel factors for every light value, 4.12 fixed point, packed
 * r | g << 16 in g_k_rg and b in g_k_b. Index = level * STEPS + fraction.
 */
static DWORD g_k_rg[KTAB];
static WORD g_k_b[KTAB];

/* the factors of every whole level per channel (+ one more = the last), for computing g_k_* in SIMD */
static short g_k_level[3][LEVELS + 1];
static BOOL g_k_level_ok;
static BOOL g_simd_ok;
static BOOL g_avx2;              /* scene lighting 16 pixels at a time */
static BOOL scene_selftest();
static BOOL g_k_valid;
static WORD* g_k_tables;
static WORD g_k_signature[LEVELS];
static float g_k_float[LEVELS][4];

/* 4x4 Bayer thresholds, 0..255 */
static const BYTE BAYER[4][4] =
{
    {   8, 136,  40, 168 },
    { 200,  72, 232, 104 },
    {  56, 184,  24, 152 },
    { 248, 120, 216,  88 },
};

static BYTE* dbuf_prepare(BYTE* d)
{
    return ((PREPAREPROC)(*(void***)d)[DBUF_PREPARE / 4])(d, NULL, NULL);
}

static void dbuf_unprepare(BYTE* d)
{
    ((UNPREPAREPROC)(*(void***)d)[DBUF_UNPREPARE / 4])(d);
}

/* -------------------------------------------------------------------------
 * factors
 */

/*
 * Recovers k for one channel of one table: every entry must be
 * floor(c * k), clamped to the channel maximum. Returns k in 4.12, or -1 if
 * no single factor explains the table.
 */
static int light_factor(const WORD* table, int shift, int max)
{
    double lo = 0.0, hi = 4.0;

    for (int c = 1; c <= max; c++)
    {
        int v = (table[c << shift] >> shift) & max;

        if ((double)v / c > lo)
            lo = (double)v / c;

        if (v < max && (double)(v + 1) / c < hi)
            hi = (double)(v + 1) / c;
    }

    if (lo >= hi)
        return -1;

    /* exactly 1 where it fits, so lit pixels stay bit exact */
    double k = lo <= 1.0 && 1.0 < hi ? 1.0 : (lo + hi) / 2.0;
    return (int)(k * 4096.0 + 0.5);
}

/* (re)derives the factors whenever the game rebuilds its tables */
static BOOL light_sync(BYTE* mgr)
{
    WORD* tables = *(WORD**)(mgr + LIGHT_TABLES);

    if (!tables)
        return FALSE;

    BOOL same = tables == g_k_tables;

    for (int l = 0; l < LEVELS && same; l++)
        same = g_k_signature[l] == tables[(l << 16) | 0xFFFF];

    if (same)
        return g_k_valid;

    int k[LEVELS][3];
    BOOL valid = TRUE;

    for (int l = 0; l < LEVELS; l++)
    {
        const WORD* t = tables + ((size_t)l << 16);

        k[l][0] = light_factor(t, 11, 31);
        k[l][1] = light_factor(t, 5, 63);
        k[l][2] = light_factor(t, 0, 31);

        valid = valid && k[l][0] >= 0 && k[l][1] >= 0 && k[l][2] >= 0;

        /* the channels must be independent */
        for (int c = 0; valid && c < 65536; c += 97)
        {
            WORD sep = (t[c & 0xF800] & 0xF800) | (t[c & 0x07E0] & 0x07E0) | (t[c & 0x001F] & 0x001F);
            valid = t[c] == sep;
        }

        g_k_signature[l] = tables[(l << 16) | 0xFFFF];
    }

    g_k_tables = tables;

    if (valid)
    {
        for (int i = 0; i < KTAB; i++)
        {
            int l = i / STEPS, f = i % STEPS, n = f ? l + 1 : l;

            int r = (k[l][0] * (STEPS - f) + k[n][0] * f) / STEPS;
            int g = (k[l][1] * (STEPS - f) + k[n][1] * f) / STEPS;
            int b = (k[l][2] * (STEPS - f) + k[n][2] * f) / STEPS;

            g_k_rg[i] = (DWORD)r | ((DWORD)g << 16);
            g_k_b[i] = (WORD)b;
        }

        for (int l = 0; l < LEVELS; l++)
            for (int ch = 0; ch < 3; ch++)
                g_k_float[l][ch] = k[l][ch] / 4096.0f;

        /* (K[l] * (16 - f) + K[l + 1] * f) >> 4 must give the table exactly */
        g_k_level_ok = TRUE;

        for (int ch = 0; ch < 3; ch++)
        {
            for (int l = 0; l <= LEVELS; l++)
            {
                int kv = k[l < LEVELS ? l : LEVELS - 1][ch];
                g_k_level_ok = g_k_level_ok && kv >= 0 && kv < 32768;
                g_k_level[ch][l] = (short)kv;
            }
        }

        for (int i = 0; i < KTAB && g_k_level_ok; i++)
        {
            int l = i / STEPS, f = i % STEPS;
            int r = (g_k_level[0][l] * (STEPS - f) + g_k_level[0][l + 1] * f) >> 4;
            int g = (g_k_level[1][l] * (STEPS - f) + g_k_level[1][l + 1] * f) >> 4;
            int b = (g_k_level[2][l] * (STEPS - f) + g_k_level[2][l + 1] * f) >> 4;

            g_k_level_ok = r == (int)(g_k_rg[i] & 0xFFFF) && g == (int)(g_k_rg[i] >> 16) && b == g_k_b[i];
        }

        poqhd_log("light: factors computed in SIMD %s\n", g_k_level_ok ? "(match the tables)" : "differ, tables used");

        /* the whole SIMD scene pass against the original algorithm, with these factors, SSE2 and AVX2 */
        BOOL avx2 = g_avx2;
        g_avx2 = FALSE;
        BOOL sse_same = scene_selftest();
        g_avx2 = avx2;

        if (avx2 && sse_same && !scene_selftest())
        {
            g_avx2 = FALSE;
            poqhd_log("light: AVX2 scene pass differs from the original, SSE2 used\n");
        }

        if (g_simd_ok && g_k_level_ok && !sse_same)
        {
            g_simd_ok = FALSE;
            poqhd_log("light: SIMD scene pass differs from the original, scalar used\n");
        }
        else if (g_simd_ok && g_k_level_ok)
        {
            poqhd_log("light: SIMD scene pass identical to the original (%s)\n", g_avx2 ? "AVX2" : "SSE2");
        }

        poqhd_log("light: factors level 0 = %.3f %.3f %.3f, level %d = %.3f %.3f %.3f\n",
            k[0][0] / 4096.0, k[0][1] / 4096.0, k[0][2] / 4096.0, LEVELS - 1,
            k[LEVELS - 1][0] / 4096.0, k[LEVELS - 1][1] / 4096.0, k[LEVELS - 1][2] / 4096.0);
    }
    else
    {
        poqhd_log("light: tables are not per channel factors, original code used\n");
    }

    g_k_valid = valid;
    return valid;
}

/*
 * One channel: value * k (4.12) plus a dither threshold, truncated. Below
 * k = 1 half a step is taken off so the average matches the original's
 * truncation; at k = 1 the value passes unchanged.
 */
static inline int light_channel(int value, int k, int dither, int max)
{
    int v = value * k + dither * 16 - (k < 4096 ? 2048 : 0);
    v = v < 0 ? 0 : v >> 12;
    return v > max ? max : v;
}

static inline WORD light_pixel(WORD c, int ki, int dither)
{
    DWORD rg = g_k_rg[ki];

    int r = light_channel(c >> 11, rg & 0xFFFF, dither, 31);
    int g = light_channel((c >> 5) & 63, rg >> 16, dither, 63);
    int b = light_channel(c & 31, g_k_b[ki], dither, 31);

    return (WORD)((r << 11) | (g << 5) | b);
}

/* 50% blend of the lit pixel with what is underneath, at full precision */
static inline int blend_channel(int value, int k, int under, int dither, int max)
{
    int v = (value * k - (k < 4096 ? 2048 : 0) + (under << 12)) / 2 + dither * 16;
    v = v < 0 ? 0 : v >> 12;
    return v > max ? max : v;
}

static inline WORD blend_pixel(WORD c, WORD under, int ki, int dither)
{
    DWORD rg = g_k_rg[ki];

    int r = blend_channel(c >> 11, rg & 0xFFFF, under >> 11, dither, 31);
    int g = blend_channel((c >> 5) & 63, rg >> 16, (under >> 5) & 63, dither, 63);
    int b = blend_channel(c & 31, g_k_b[ki], under & 31, dither, 31);

    return (WORD)((r << 11) | (g << 5) | b);
}

/* -------------------------------------------------------------------------
 * light values
 *
 * The scene function advances its grid row pointer after every pixel row
 * with y % 4 == 0, so it lights row y with grid row ceil(y / 4): grid row R
 * is centred on y = 4R - 1.5, column C on x = 4C + 1.5. Everything uses that
 * placement, so sprites get exactly the light of the ground under them.
 */

typedef struct
{
    const BYTE* levels;
    int stride;
    int rows;
    int cols;
} GRID;

static void grid_get(GRID* g, BYTE* grid)
{
    g->levels = *(BYTE**)(grid + GRID_LEVELS);
    g->stride = *(int*)(grid + GRID_STRIDE);
    g->rows = *(int*)(grid + GRID_ROWS);
    g->cols = g->stride;
}

/* light at pixel (x, y), level * 256 */
static int grid_level(const GRID* g, int x, int y)
{
    int fy = 64 * y + 96, fx = 64 * x - 96;
    int r0 = fy >> 8, wy = fy & 255;
    int c0 = fx >> 8, wx = fx & 255;

    if (fy < 0) { r0 = 0; wy = 0; }
    if (fx < 0) { c0 = 0; wx = 0; }
    if (r0 >= g->rows - 1) { r0 = g->rows - 1; wy = 0; }
    if (c0 >= g->cols - 1) { c0 = g->cols - 1; wx = 0; }

    const BYTE* a = g->levels + r0 * g->stride + c0;
    const BYTE* b = wy ? a + g->stride : a;
    int c1 = wx ? 1 : 0;

    int top = a[0] * (256 - wx) + a[c1] * wx;
    int bottom = b[0] * (256 - wx) + b[c1] * wx;

    return (top * (256 - wy) + bottom * wy) >> 8;
}

static inline int level_index(int level)
{
    int i = level / (256 / STEPS);
    return i < 0 ? 0 : i >= KTAB ? KTAB - 1 : i;
}

/* -------------------------------------------------------------------------
 * the light grid of each frame, for GPU drawing: copied when the scene is
 * lit, kept for GRID_KEEP frames (the renderer works a frame or two behind)
 */
#define GRID_KEEP 8

static POQHD_LIGHTMAP g_grids[GRID_KEEP];
static size_t g_grid_size[GRID_KEEP];
static volatile LONG g_grid_id;

static void grid_snapshot(const GRID* g)
{
    if (!poqhd_gpu_draw() || g->rows <= 0 || g->cols <= 0)
        return;

    DWORD id = (DWORD)g_grid_id + 1;
    int k = id % GRID_KEEP;
    size_t n = (size_t)g->rows * g->cols;
    POQHD_LIGHTMAP* s = &g_grids[k];

    if (g_grid_size[k] < n)
    {
        BYTE* p = realloc(s->levels, n);

        if (!p)
            return;

        s->levels = p;
        g_grid_size[k] = n;
    }

    s->id = 0;
    for (int r = 0; r < g->rows; r++)
        memcpy(s->levels + (size_t)r * g->cols, g->levels + (size_t)r * g->stride, g->cols);

    s->rows = g->rows;
    s->cols = g->cols;
    s->id = id;
    InterlockedExchange(&g_grid_id, (LONG)id);
}

DWORD poqhd_light_grid_now()
{
    return (DWORD)g_grid_id;
}

const POQHD_LIGHTMAP* poqhd_light_grid(DWORD id)
{
    const POQHD_LIGHTMAP* s = &g_grids[id % GRID_KEEP];

    return id && s->id == id && (DWORD)g_grid_id - id < GRID_KEEP - 2 ? s : NULL;
}

int poqhd_light_grid_level(const POQHD_LIGHTMAP* g, int x, int y)
{
    GRID q = { g->levels, g->cols, g->rows, g->cols };

    return grid_level(&q, x, y);
}

WORD poqhd_light_pixel(WORD c, int level, int x, int y)
{
    return light_pixel(c, level_index(level), BAYER[y & 3][x & 3]);
}

WORD poqhd_light_blend(WORD c, WORD under, int level, int x, int y)
{
    return blend_pixel(c, under, level_index(level), BAYER[y & 3][x & 3]);
}

/* -------------------------------------------------------------------------
 * scene
 */

typedef struct
{
    const BYTE* src_base;
    int src_pitch;
    BYTE* dst_base;
    int dst_pitch;
    int x0, y0, w;
    GRID grid;
    int r_max;
    SURFACE* lt;            /* GPU light: records of the destination, or NULL */
} SCENEJOB;

/* one channel of 8 pixels, exactly light_channel: max(0, value * k + dither * 16 - bias) >> 12, at most max */
static inline __m128i light_channel8(__m128i value, __m128i k, __m128i add_lo, __m128i add_hi, __m128i max)
{
    /* value <= 63 and k < 32768: the 16 x 16 bit products are exact as 32 bit */
    __m128i lo = _mm_mullo_epi16(value, k), hi = _mm_mulhi_epi16(value, k);
    __m128i p0 = _mm_add_epi32(_mm_unpacklo_epi16(lo, hi), add_lo);
    __m128i p1 = _mm_add_epi32(_mm_unpackhi_epi16(lo, hi), add_hi);
    __m128i v = _mm_packs_epi32(_mm_srai_epi32(p0, 12), _mm_srai_epi32(p1, 12));

    return _mm_min_epi16(_mm_max_epi16(v, _mm_setzero_si128()), max);
}

/* sign extended 16 -> 32 bit halves */
static inline void widen8(__m128i v, __m128i* lo, __m128i* hi)
{
    *lo = _mm_srai_epi32(_mm_unpacklo_epi16(v, v), 16);
    *hi = _mm_srai_epi32(_mm_unpackhi_epi16(v, v), 16);
}

/* the SIMD channel must give exactly what light_channel gives */
static void light_selftest()
{
    unsigned seed = 12345;
    int bad = 0;

    for (int n = 0; n < 100000 && !bad; n += 8)
    {
        short value[8], k[8], dither[8], out[8];

        for (int t = 0; t < 8; t++)
        {
            seed = seed * 1103515245u + 12345u;
            value[t] = (short)((seed >> 8) & 63);
            k[t] = (short)((seed >> 14) % 16384);
            dither[t] = (short)(((seed >> 3) & 255) * 16);
        }

        __m128i vk = _mm_loadu_si128((const __m128i*)k);
        __m128i add = _mm_sub_epi16(_mm_loadu_si128((const __m128i*)dither),
            _mm_and_si128(_mm_cmpgt_epi16(_mm_set1_epi16(4096), vk), _mm_set1_epi16(2048)));
        __m128i lo, hi;
        widen8(add, &lo, &hi);
        _mm_storeu_si128((__m128i*)out, light_channel8(_mm_loadu_si128((const __m128i*)value), vk, lo, hi, _mm_set1_epi16(63)));

        for (int t = 0; t < 8; t++)
            bad += out[t] != light_channel(value[t], k[t], dither[t] / 16, 63);
    }

    g_simd_ok = !bad;
    poqhd_log("light: SIMD scene lighting %s\n", g_simd_ok ? "verified" : "differs, scalar used");
}

/*
 * (P[j], P[j + 1]) per pixel for 8 pixels from P[q..q + 3]: pairs (0,1) (0,1) (1,2) (1,2)
 * for the first four, (1,2) (1,2) (2,3) (2,3) for the others.
 */
static inline void column_pairs(const short* p, __m128i* lo, __m128i* hi)
{
    __m128i v = _mm_loadl_epi64((const __m128i*)p);
    __m128i p01 = _mm_shuffle_epi32(v, 0);
    __m128i p12 = _mm_shuffle_epi32(_mm_srli_si128(v, 2), 0);
    __m128i p23 = _mm_shuffle_epi32(_mm_srli_si128(v, 4), 0);

    *lo = _mm_unpacklo_epi64(p01, p12);
    *hi = _mm_unpacklo_epi64(p12, p23);
}

/* the factors of one channel for 8 pixels: (K[l] * (16 - f) + K[l + 1] * f) >> 4, all pixels on level l */static inline __m128i level_factors8(const short* k, int l, __m128i wpair_lo, __m128i wpair_hi)
{
    __m128i kk = _mm_set1_epi32((int)(unsigned short)k[l] | ((int)k[l + 1] << 16));
    __m128i lo = _mm_srai_epi32(_mm_madd_epi16(kk, wpair_lo), 4);
    __m128i hi = _mm_srai_epi32(_mm_madd_epi16(kk, wpair_hi), 4);
    return _mm_packs_epi32(lo, hi);
}

/* (256 - w, w) weight pairs of the 4 pixel phases, twice */
#define WEIGHT_PAIRS 96, 160, 32, 224, 224, 32, 160, 96

/* 8 pixels: light, factors, lit colour; P = column pairs from the first pixel's column */
static inline void scene_block8(const short* P, const WORD* s, WORD* d, WORD* levels, __m128i dither)
{
    const __m128i max5 = _mm_set1_epi16(31), max6 = _mm_set1_epi16(63);
    const __m128i one = _mm_set1_epi16(4096), bias = _mm_set1_epi16(2048);
    const __m128i m5 = _mm_set1_epi16(31), m6 = _mm_set1_epi16(63), m15 = _mm_set1_epi16(15);
    const __m128i wl = _mm_setr_epi16(WEIGHT_PAIRS);

    /* light of the 8 pixels */
    __m128i ab_lo, ab_hi;
    column_pairs(P, &ab_lo, &ab_hi);

    __m128i lev = _mm_packs_epi32(_mm_srai_epi32(_mm_madd_epi16(ab_lo, wl), 8), _mm_srai_epi32(_mm_madd_epi16(ab_hi, wl), 8));
    _mm_storeu_si128((__m128i*)levels, lev);

    /* factor index ki = level / 16 = l * 16 + f */
    __m128i ki = _mm_srli_epi16(lev, 4);
    __m128i lv = _mm_srli_epi16(ki, 4);
    __m128i k_r, k_g, k_b;
    int l0 = _mm_extract_epi16(lv, 0);

    if (_mm_movemask_epi8(_mm_cmpeq_epi16(lv, _mm_set1_epi16((short)l0))) == 0xFFFF)
    {
        /* (16 - f, f) pairs */
        __m128i f = _mm_and_si128(ki, m15);
        __m128i g16 = _mm_sub_epi16(_mm_set1_epi16(16), f);
        __m128i wp_lo = _mm_unpacklo_epi16(g16, f), wp_hi = _mm_unpackhi_epi16(g16, f);

        k_r = level_factors8(g_k_level[0], l0, wp_lo, wp_hi);
        k_g = level_factors8(g_k_level[1], l0, wp_lo, wp_hi);
        k_b = level_factors8(g_k_level[2], l0, wp_lo, wp_hi);
    }
    else
    {
        /* the 8 pixels cross a whole level: from the tables */
        WORD kr[8], kg[8], kb[8];

        for (int t = 0; t < 8; t++)
        {
            int idx = level_index(levels[t]);
            kr[t] = (WORD)(g_k_rg[idx] & 0xFFFF);
            kg[t] = (WORD)(g_k_rg[idx] >> 16);
            kb[t] = g_k_b[idx];
        }

        k_r = _mm_loadu_si128((const __m128i*)kr);
        k_g = _mm_loadu_si128((const __m128i*)kg);
        k_b = _mm_loadu_si128((const __m128i*)kb);
    }

    __m128i c = _mm_loadu_si128((const __m128i*)s);
    __m128i r = _mm_srli_epi16(c, 11);
    __m128i g = _mm_and_si128(_mm_srli_epi16(c, 5), m6);
    __m128i b = _mm_and_si128(c, m5);

    /* dither * 16 - (k < 1.0 ? 2048 : 0), per channel */
    __m128i ar_lo, ar_hi, ag_lo, ag_hi, ab_lo2, ab_hi2;

    widen8(_mm_sub_epi16(dither, _mm_and_si128(_mm_cmpgt_epi16(one, k_r), bias)), &ar_lo, &ar_hi);
    widen8(_mm_sub_epi16(dither, _mm_and_si128(_mm_cmpgt_epi16(one, k_g), bias)), &ag_lo, &ag_hi);
    widen8(_mm_sub_epi16(dither, _mm_and_si128(_mm_cmpgt_epi16(one, k_b), bias)), &ab_lo2, &ab_hi2);

    r = light_channel8(r, k_r, ar_lo, ar_hi, max5);
    g = light_channel8(g, k_g, ag_lo, ag_hi, max6);
    b = light_channel8(b, k_b, ab_lo2, ab_hi2, max5);

    _mm_storeu_si128((__m128i*)d, _mm_or_si128(_mm_or_si128(_mm_slli_epi16(r, 11), _mm_slli_epi16(g, 5)), b));
}

/* --- AVX2: 16 pixels, same arithmetic (256 bit lanes work as two independent 128 bit halves) --- */

#define AVX2 __attribute__((target("avx2")))

static inline AVX2 __m256i light_channel16(__m256i value, __m256i k, __m256i add_lo, __m256i add_hi, __m256i max)
{
    __m256i lo = _mm256_mullo_epi16(value, k), hi = _mm256_mulhi_epi16(value, k);
    __m256i p0 = _mm256_add_epi32(_mm256_unpacklo_epi16(lo, hi), add_lo);
    __m256i p1 = _mm256_add_epi32(_mm256_unpackhi_epi16(lo, hi), add_hi);
    __m256i v = _mm256_packs_epi32(_mm256_srai_epi32(p0, 12), _mm256_srai_epi32(p1, 12));

    return _mm256_min_epi16(_mm256_max_epi16(v, _mm256_setzero_si256()), max);
}

static inline AVX2 void widen16(__m256i v, __m256i* lo, __m256i* hi)
{
    *lo = _mm256_srai_epi32(_mm256_unpacklo_epi16(v, v), 16);
    *hi = _mm256_srai_epi32(_mm256_unpackhi_epi16(v, v), 16);
}

static inline AVX2 __m256i level_factors16(const short* k, int l, __m256i wp_lo, __m256i wp_hi)
{
    __m256i kk = _mm256_set1_epi32((int)(unsigned short)k[l] | ((int)k[l + 1] << 16));
    return _mm256_packs_epi32(_mm256_srai_epi32(_mm256_madd_epi16(kk, wp_lo), 4), _mm256_srai_epi32(_mm256_madd_epi16(kk, wp_hi), 4));
}

/* 16 pixels when they are all on one whole level; FALSE (nothing done) otherwise */
static AVX2 BOOL scene_block16_avx2(const short* P, const WORD* s, WORD* d, WORD* levels, const BYTE* bayer)
{
    __m128i a_lo, a_hi, b_lo, b_hi;
    column_pairs(P, &a_lo, &a_hi);          /* pixels 0..7 */
    column_pairs(P + 2, &b_lo, &b_hi);      /* pixels 8..15 */

    __m256i ab_lo = _mm256_set_m128i(b_lo, a_lo), ab_hi = _mm256_set_m128i(b_hi, a_hi);
    __m256i wl = _mm256_setr_epi16(WEIGHT_PAIRS, WEIGHT_PAIRS);

    __m256i lev = _mm256_packs_epi32(_mm256_srai_epi32(_mm256_madd_epi16(ab_lo, wl), 8),
        _mm256_srai_epi32(_mm256_madd_epi16(ab_hi, wl), 8));

    __m256i ki = _mm256_srli_epi16(lev, 4);
    __m256i lv = _mm256_srli_epi16(ki, 4);
    int l0 = _mm256_extract_epi16(lv, 0);

    if (_mm256_movemask_epi8(_mm256_cmpeq_epi16(lv, _mm256_set1_epi16((short)l0))) != -1)
        return FALSE;

    _mm256_storeu_si256((__m256i*)levels, lev);

    __m256i f = _mm256_and_si256(ki, _mm256_set1_epi16(15));
    __m256i g16 = _mm256_sub_epi16(_mm256_set1_epi16(16), f);
    __m256i wp_lo = _mm256_unpacklo_epi16(g16, f), wp_hi = _mm256_unpackhi_epi16(g16, f);

    __m256i k_r = level_factors16(g_k_level[0], l0, wp_lo, wp_hi);
    __m256i k_g = level_factors16(g_k_level[1], l0, wp_lo, wp_hi);
    __m256i k_b = level_factors16(g_k_level[2], l0, wp_lo, wp_hi);

    __m256i dither = _mm256_setr_epi16(bayer[0] * 16, bayer[1] * 16, bayer[2] * 16, bayer[3] * 16,
        bayer[0] * 16, bayer[1] * 16, bayer[2] * 16, bayer[3] * 16, bayer[0] * 16, bayer[1] * 16, bayer[2] * 16,
        bayer[3] * 16, bayer[0] * 16, bayer[1] * 16, bayer[2] * 16, bayer[3] * 16);

    const __m256i one = _mm256_set1_epi16(4096), bias = _mm256_set1_epi16(2048);
    __m256i ar_lo, ar_hi, ag_lo, ag_hi, ab_lo2, ab_hi2;

    widen16(_mm256_sub_epi16(dither, _mm256_and_si256(_mm256_cmpgt_epi16(one, k_r), bias)), &ar_lo, &ar_hi);
    widen16(_mm256_sub_epi16(dither, _mm256_and_si256(_mm256_cmpgt_epi16(one, k_g), bias)), &ag_lo, &ag_hi);
    widen16(_mm256_sub_epi16(dither, _mm256_and_si256(_mm256_cmpgt_epi16(one, k_b), bias)), &ab_lo2, &ab_hi2);

    __m256i c = _mm256_loadu_si256((const __m256i*)s);
    __m256i r = _mm256_srli_epi16(c, 11);
    __m256i g = _mm256_and_si256(_mm256_srli_epi16(c, 5), _mm256_set1_epi16(63));
    __m256i b = _mm256_and_si256(c, _mm256_set1_epi16(31));

    r = light_channel16(r, k_r, ar_lo, ar_hi, _mm256_set1_epi16(31));
    g = light_channel16(g, k_g, ag_lo, ag_hi, _mm256_set1_epi16(63));
    b = light_channel16(b, k_b, ab_lo2, ab_hi2, _mm256_set1_epi16(31));

    _mm256_storeu_si256((__m256i*)d,
        _mm256_or_si256(_mm256_or_si256(_mm256_slli_epi16(r, 11), _mm256_slli_epi16(g, 5)), b));
    return TRUE;
}

/* AVX2 usable: the CPU has it and the system saves the 256 bit registers */
static BOOL cpu_avx2()
{
    unsigned a, b, c, d;

    if (__get_cpuid_max(0, NULL) < 7 || !__get_cpuid(1, &a, &b, &c, &d))
        return FALSE;

    /* OSXSAVE and AVX */
    if (!(c & (1u << 27)) || !(c & (1u << 28)))
        return FALSE;

    unsigned xcr0_lo, xcr0_hi;
    __asm__ volatile("xgetbv" : "=a"(xcr0_lo), "=d"(xcr0_hi) : "c"(0));

    if ((xcr0_lo & 6) != 6)
        return FALSE;

    __cpuid_count(7, 0, a, b, c, d);
    return (b & (1u << 5)) != 0;
}
static void scene_rows(void* ctx, int begin, int end)
{
    SCENEJOB* j = ctx;
    short P[MAX_COLUMNS + 4];
    WORD levels[MAX_COLUMNS * 4 + 8];
    int c_min = j->x0 / 4, c_max = (j->x0 + j->w - 1) / 4;
    int n = c_max - c_min + 1;

    /*
     * x0 is a multiple of 4: pixel i lies between column entries j and j + 1 of
     * P (the row's light per column, padded by one entry at both ends) with
     * j = i / 4 + (i & 2 ? 1 : 0) and weight 160, 224, 32, 96 for i & 3 = 0..3,
     * exactly the original's clamped interpolation. As (256 - w, w) pairs:
     */
    for (int y = j->y0 + begin; y < j->y0 + end; y++)
    {
        int fy = 64 * y + 96;
        int r0 = fy >> 8, wy = fy & 255;

        if (r0 >= j->r_max) { r0 = j->r_max; wy = 0; }

        const BYTE* la = j->grid.levels + r0 * j->grid.stride + c_min;
        const BYTE* lb = wy ? la + j->grid.stride : la;

        /* light of this pixel row at every column centre, level * 256 (at most 17 * 256) */
        for (int c = 0; c < n; c++)
            P[c + 1] = (short)(la[c] * (256 - wy) + lb[c] * wy);

        P[0] = P[1];
        P[n + 1] = P[n];
        P[n + 2] = P[n];

        const WORD* s = (const WORD*)(j->src_base + (size_t)(j->src_pitch / 2) * y * 2) + j->x0;
        WORD* d = (WORD*)(j->dst_base + (size_t)(j->dst_pitch / 2) * y * 2) + j->x0;
        const BYTE* bayer = BAYER[y & 3];

        /* dither * 16 for 8 pixels starting at x0 (the pattern repeats every 4, x0 is a multiple of 4) */
        __m128i dither = _mm_setr_epi16(bayer[0] * 16, bayer[1] * 16, bayer[2] * 16, bayer[3] * 16,
            bayer[0] * 16, bayer[1] * 16, bayer[2] * 16, bayer[3] * 16);

        int i = 0;

        for (; g_simd_ok && g_k_level_ok && i + 8 <= j->w;)
        {
            if (g_avx2 && i + 16 <= j->w && scene_block16_avx2(P + (i >> 2), s + i, d + i, levels + i, bayer))
            {
                i += 16;
                continue;
            }

            scene_block8(P + (i >> 2), s + i, d + i, levels + i, dither);
            i += 8;
        }
        /* the rest (and everything when SIMD is off), as the original */
        for (; i < j->w; i++)
        {
            int x = j->x0 + i;
            int jj = (i >> 2) + ((i & 2) ? 1 : 0);
            static const int W[4] = { 160, 224, 32, 96 };
            int level = (P[jj] * (256 - W[i & 3]) + P[jj + 1] * W[i & 3]) >> 8;

            levels[i] = (WORD)level;
            d[i] = light_pixel(s[i], level_index(level), bayer[x & 3]);
        }

        if (j->lt)
        {
            /* read again only by the frame copy at the end of the frame */
            size_t o = (size_t)y * (j->lt->pitch / 2) + j->x0;

            core_stream_copy(j->lt->lt_expect + o, d, (size_t)j->w * 2);
            core_stream_copy(j->lt->lt_unlit + o, s, (size_t)j->w * 2);
            core_stream_copy(j->lt->lt_level + o, levels, (size_t)j->w * 2);
        }
    }

    _mm_sfence();
}
/*
 * Self test of the whole scene pass: the original per pixel algorithm
 * (reference) against scene_rows on random light grids and pixels.
 */
static void scene_reference(const SCENEJOB* j, int y, WORD* d, WORD* levels)
{
    int c_min = j->x0 / 4, c_max = (j->x0 + j->w - 1) / 4;
    int fy = 64 * y + 96;
    int r0 = fy >> 8, wy = fy & 255;

    if (r0 >= j->r_max) { r0 = j->r_max; wy = 0; }

    const BYTE* la = j->grid.levels + r0 * j->grid.stride;
    const BYTE* lb = wy ? la + j->grid.stride : la;
    const WORD* s = (const WORD*)(j->src_base + (size_t)(j->src_pitch / 2) * y * 2) + j->x0;

    for (int i = 0; i < j->w; i++)
    {
        int x = j->x0 + i;
        int fx = 64 * x - 96;
        int c0, wx;

        if (fx < c_min * 256) { c0 = c_min; wx = 0; }
        else { c0 = fx >> 8; wx = fx & 255; }

        if (c0 >= c_max) { c0 = c_max; wx = 0; }

        int c1 = c0 < c_max ? c0 + 1 : c_max;
        int a = la[c0] * (256 - wy) + lb[c0] * wy, b = la[c1] * (256 - wy) + lb[c1] * wy;
        int level = (a * (256 - wx) + b * wx) >> 8;

        levels[i] = (WORD)level;
        d[i] = light_pixel(s[i], level_index(level), BAYER[y & 3][x & 3]);
    }
}

static BOOL scene_selftest()
{
    enum { W = 200, H = 12, GW = 64, GH = 8 };
    static WORD src[W * H], dst[W * H], ref_d[W], ref_l[W];
    static BYTE grid[GW * GH];
    static SURFACE lt;
    static WORD lt_e[W * H], lt_u[W * H], lt_l[W * H];
    unsigned seed = 777;
    int bad = 0;

    for (int round = 0; round < 40 && !bad; round++)
    {
        for (int i = 0; i < W * H; i++)
        {
            seed = seed * 1103515245u + 12345u;
            src[i] = (WORD)(seed >> 8);
        }

        for (int i = 0; i < GW * GH; i++)
        {
            seed = seed * 1103515245u + 12345u;
            grid[i] = (BYTE)((seed >> 16) % LEVELS);
        }

        SCENEJOB j;
        memset(&j, 0, sizeof(j));
        j.src_base = (const BYTE*)src;
        j.src_pitch = W * 2;
        j.dst_base = (BYTE*)dst;
        j.dst_pitch = W * 2;
        j.x0 = 4 * (round % 5);
        j.y0 = 0;
        j.w = W - j.x0 - (round % 7);
        j.grid.levels = grid;
        j.grid.stride = GW;
        j.grid.rows = GH;
        j.grid.cols = GW;
        j.r_max = (H - 1 + 3) / 4;
        lt.pitch = W * 2;
        lt.lt_expect = lt_e;
        lt.lt_unlit = lt_u;
        lt.lt_level = lt_l;
        j.lt = &lt;

        scene_rows(&j, 0, H);

        for (int y = 0; y < H && !bad; y++)
        {
            scene_reference(&j, y, ref_d, ref_l);

            for (int i = 0; i < j.w; i++)
            {
                bad += dst[y * W + j.x0 + i] != ref_d[i];
                bad += lt_l[y * W + j.x0 + i] != ref_l[i];
                bad += lt_u[y * W + j.x0 + i] != src[y * W + j.x0 + i];
            }
        }
    }

    return !bad;
}

static void __fastcall light_scene(BYTE* mgr, void* edx, BYTE* dst, BYTE* src, BYTE* grid, GRECT rect)
{
    POQHD_TRACE("light.scene", src, dst, rect.x, rect.y, rect.w, rect.h, 0);

    if (!g_poqhd.light_smooth || *(int*)(mgr + LIGHT_CELL) != 4 || (rect.x & 3) || (rect.y & 3) ||
        src[DBUF_BPP] != 16 || dst[DBUF_BPP] != 16 || !light_sync(mgr))
    {
        g_scene_orig(mgr, edx, dst, src, grid, rect);
        return;
    }

    if (g_rect_intersect(&rect, NULL, (GRECT*)(dst + DBUF_RECT)))
    {
        GRECT* src_rect = (GRECT*)(src + DBUF_RECT);
        GRECT* dst_rect = (GRECT*)(dst + DBUF_RECT);
        SCENEJOB j;

        j.src_base = dbuf_prepare(src);
        j.src_pitch = *(int*)(src + DBUF_PITCH);
        j.dst_base = dbuf_prepare(dst);
        j.dst_pitch = *(int*)(dst + DBUF_PITCH);
        j.x0 = rect.x;
        j.y0 = rect.y;
        j.w = min(min(rect.w, src_rect->w), dst_rect->w);
        grid_get(&j.grid, grid);
        j.lt = NULL;

        if (g_poqhd.light_smooth == 2)
        {
            SURFACE* ds = core_surface_from_bits(j.dst_base);

            if (ds && core_surface_light_alloc(ds))
            {
                j.lt = ds;
                ds->lt_fresh = TRUE;
            }
        }

        int h = min(min(rect.h, src_rect->h), dst_rect->h);

        /* the last grid row the original reads */
        j.r_max = (j.y0 + h - 1 + 3) / 4;

        if (j.w > 0 && h > 0 && (j.x0 + j.w - 1) / 4 - j.x0 / 4 + 1 <= MAX_COLUMNS)
        {
            core_parallel_for(h, scene_rows, &j);
            grid_snapshot(&j.grid);
            poqhd_hdart_lit(src, dst, j.x0, j.y0, j.w, h, NULL, FALSE, POQHD_LIGHT_SCENE, 0);
        }

        dbuf_unprepare(src);
        dbuf_unprepare(dst);
    }

    g_rect_dtor(&rect);
}

/* -------------------------------------------------------------------------
 * sprites
 *
 * VPaper RLE: DWORD line offsets at the data pointer (+0x5A), each line a
 * sequence of WORD transparent byte count, WORD opaque byte count, opaque
 * pixel data, ... until the sprite width is used up.
 */

enum
{
    LIGHT_GRID,         /* per pixel from the grid */
    LIGHT_ROW,          /* per pixel, on the grid line under the object's base */
    LIGHT_FIXED,        /* one level */
};

typedef struct
{
    int mode;
    BOOL blend;
    GRID grid;
    int base_y;
    int level;          /* LIGHT_FIXED: level * 256 */
    SURFACE* lt;        /* GPU light: records of the destination, or NULL */
    WORD* lt_base;      /* its pixel memory, to index the records */
} SPRITELIGHT;

static BOOL rect_intersect(GRECT* out, const GRECT* a, const GRECT* b)
{
    int x0 = max(a->x, b->x), y0 = max(a->y, b->y);
    int x1 = min(a->x + a->w, b->x + b->w), y1 = min(a->y + a->h, b->y + b->h);

    if (x1 <= x0 || y1 <= y0)
        return FALSE;

    out->x = x0;
    out->y = y0;
    out->w = x1 - x0;
    out->h = y1 - y0;
    return TRUE;
}

/* average of two 565 colours, as Gfx3D's 50% blend (truncated): the unlit colours of a blend are those of a blend before the light */
static inline WORD avg565(WORD a, WORD b)
{
    int r = ((a >> 11) + (b >> 11)) >> 1;
    int g = (((a >> 5) & 63) + ((b >> 5) & 63)) >> 1;
    int bl = ((a & 31) + (b & 31)) >> 1;
    return (WORD)((r << 11) | (g << 5) | bl);
}

static void sprite_run(WORD* d, const WORD* s, int n, int x, int y, const SPRITELIGHT* l)
{
    const BYTE* bayer = BAYER[y & 3];
    int level = l->level;
    int ly = l->mode == LIGHT_ROW ? l->base_y : y;
    size_t o = l->lt ? (size_t)(d - l->lt_base) : 0;

    for (int i = 0; i < n; i++, x++)
    {
        if (l->mode != LIGHT_FIXED)
            level = grid_level(&l->grid, x, ly);

        int ki = level_index(level);
        WORD under = d[i];

        d[i] = l->blend ? blend_pixel(s[i], under, ki, bayer[x & 3]) : light_pixel(s[i], ki, bayer[x & 3]);

        if (l->lt)
        {
            WORD* lv = &l->lt->lt_level[o + i];

            if (!l->blend)
            {
                l->lt->lt_unlit[o + i] = s[i];
                *lv = (WORD)level;
            }
            else if (*lv != LIGHT_NONE && under == l->lt->lt_expect[o + i] && (*lv == (WORD)level || s[i] == 0))
            {
                /*
                 * over our own pixel at the same light: the blend of the unlit colours, lit later;
                 * black (shadows) is black at any light: the pixel keeps the light below
                 */
                l->lt->lt_unlit[o + i] = avg565(s[i], l->lt->lt_unlit[o + i]);
            }
            else
            {
                *lv = LIGHT_NONE;
            }

            l->lt->lt_expect[o + i] = d[i];
        }
    }
}

/* returns 1 if any of the sprite was in view, like the original */
static int sprite_draw(BYTE* dst, BYTE* spr, int x, int y, GRECT* clip, const SPRITELIGHT* l)
{
    GRECT* sr = (GRECT*)(spr + DBUF_RECT);
    GRECT* dr = (GRECT*)(dst + DBUF_RECT);
    GRECT a = { x, y, sr->w, sr->h };
    GRECT b = { 0, 0, dr->w, dr->h };
    GRECT c;

    if (clip && !rect_intersect(&b, &b, clip))
        return 0;

    if (!rect_intersect(&c, &a, &b))
        return 0;

    BYTE* base = dbuf_prepare(dst);
    SPRITELIGHT lt = *l;

    /* GPU light records, only on top of this frame's lit scene */
    lt.lt = NULL;

    if (g_poqhd.light_smooth == 2)
    {
        SURFACE* ds = core_surface_from_bits(base);

        if (ds && ds->lt_expect && ds->lt_fresh)
        {
            lt.lt = ds;
            lt.lt_base = (WORD*)ds->surface;
        }
    }

    l = &lt;
    int row_step = *(short*)(dst + DBUF_DIRECTION) * *(int*)(dst + DBUF_PITCH);
    BYTE* drow = base + row_step * c.y + c.x * 2;

    const BYTE* data = *(const BYTE**)(spr + DBUF_DIRECTION);
    const DWORD* lines = (const DWORD*)data + (c.y - y);
    int vis_bytes = c.w * 2;
    int skip_bytes = (c.x - x) * 2;

    for (int row = 0; row < c.h; row++, drow += row_step)
    {
        const BYTE* p = data + lines[row];
        int skip = skip_bytes, remaining = vis_bytes;
        BYTE* d = drow;
        int px = c.x, py = c.y + row;
        int op;

        int trans = *(const WORD*)p;
        p += 2;

        for (;;)
        {
            /* clipped on the left: consume runs until the visible part starts */
            if (skip > 0)
            {
                if (trans >= skip)
                {
                    trans -= skip;
                    skip = 0;
                }
                else
                {
                    skip -= trans;
                    op = *(const WORD*)p;
                    p += 2;

                    if (op < skip)
                    {
                        p += op;
                        skip -= op;
                        trans = *(const WORD*)p;
                        p += 2;
                        continue;
                    }

                    p += skip;
                    op -= skip;
                    skip = 0;
                    goto opaque;
                }
            }

            remaining -= trans;
            d += trans;
            px += trans / 2;

            if (remaining <= 0)
                break;

            op = *(const WORD*)p;
            p += 2;

        opaque:
            {
                int n = min(op, remaining);
                sprite_run((WORD*)d, (const WORD*)p, n / 2, px, py, l);
                p += op;
                d += n;
                px += n / 2;
                remaining -= op;
            }

            if (remaining <= 0)
                break;

            trans = *(const WORD*)p;
            p += 2;
        }
    }

    dbuf_unprepare(dst);
    poqhd_hdart_lit(spr, dst, x, y, sr->w, sr->h, (const int*)clip, l->blend,
        l->mode == LIGHT_FIXED ? POQHD_LIGHT_FIXED : l->mode == LIGHT_ROW ? POQHD_LIGHT_ROW : POQHD_LIGHT_GRID,
        l->mode == LIGHT_FIXED ? l->level : l->mode == LIGHT_ROW ? l->base_y : 0);
    return 1;
}

static BOOL sprite_supported(BYTE* mgr, BYTE* dst, BYTE* spr)
{
    return g_poqhd.light_smooth && *(int*)(mgr + LIGHT_CELL) == 4 &&
        dst[DBUF_BPP] == 16 && spr[DBUF_BPP] == 16 && light_sync(mgr);
}

static int __fastcall light_opaque(BYTE* mgr, void* edx, BYTE* dst, BYTE* spr, BYTE* grid, int x, int y, GRECT* clip)
{
    POQHD_TRACE("light.opaque", spr, dst, x, y, *(int*)(spr + 0xC), *(int*)(spr + 0x10), 0);

    if (!sprite_supported(mgr, dst, spr))
        return g_opaque_orig(mgr, edx, dst, spr, grid, x, y, clip);

    SPRITELIGHT l = { LIGHT_GRID, FALSE };
    grid_get(&l.grid, grid);
    return sprite_draw(dst, spr, x, y, clip, &l);
}

static int __fastcall light_blend(BYTE* mgr, void* edx, BYTE* dst, BYTE* spr, BYTE* grid, int x, int y, GRECT* clip)
{
    POQHD_TRACE("light.blend50", spr, dst, x, y, *(int*)(spr + 0xC), *(int*)(spr + 0x10), 0);

    if (!sprite_supported(mgr, dst, spr))
        return g_blend_orig(mgr, edx, dst, spr, grid, x, y, clip);

    SPRITELIGHT l = { LIGHT_GRID, TRUE };
    grid_get(&l.grid, grid);
    return sprite_draw(dst, spr, x, y, clip, &l);
}

static int __fastcall light_row(BYTE* mgr, void* edx, BYTE* dst, BYTE* spr, BYTE* grid, int x, int y, GRECT* clip, int base_y)
{
    POQHD_TRACE("light.row", spr, dst, x, y, *(int*)(spr + 0xC), *(int*)(spr + 0x10), base_y);

    if (!sprite_supported(mgr, dst, spr))
        return g_row_orig(mgr, edx, dst, spr, grid, x, y, clip, base_y);

    SPRITELIGHT l = { LIGHT_ROW, FALSE };
    grid_get(&l.grid, grid);
    l.base_y = base_y;

    /* outside the grid the original lights the object with the ambient level */
    if (base_y < 0 || base_y / 4 >= l.grid.rows)
    {
        l.mode = LIGHT_FIXED;
        l.level = mgr[LIGHT_AMBIENT] * 256;
    }

    return sprite_draw(dst, spr, x, y, clip, &l);
}

static int __fastcall light_fixed(BYTE* mgr, void* edx, BYTE* dst, BYTE* spr, int x, int y, int level, GRECT* clip)
{
    POQHD_TRACE("light.fixed", spr, dst, x, y, *(int*)(spr + 0xC), *(int*)(spr + 0x10), level);

    if (!sprite_supported(mgr, dst, spr) || level < 0 || level >= LEVELS)
        return g_level_orig(mgr, edx, dst, spr, x, y, level, clip);

    SPRITELIGHT l = { LIGHT_FIXED, FALSE };
    l.level = level * 256;
    return sprite_draw(dst, spr, x, y, clip, &l);
}

/* -------------------------------------------------------------------------
 * sprites with an alpha channel
 *
 * The shared sprite path (0xB123D0) lights sprites through the functions
 * above, except sprites with an alpha channel (+0x52), which it paints with
 * plain alpha blending (flag 0x100), so they stayed fully bright at night.
 * The call is redirected here: the sprite is painted as before and the
 * pixels it changed are lit like the rest of the scene.
 */

#define RVA_ALPHA_PUSHES        0x82483     /* the argument pushes and call [edx+10h] at 0xB12483 */
#define RVA_LIGHT_MANAGER       0x4C4218
#define RVA_LIGHT_GRID          0x4C4240

static const BYTE ALPHA_ORIG[24] =
{
    0xFF, 0x75, 0x10,               /* push [ebp+10h]   clip */
    0x8B, 0xC8,                     /* mov ecx, eax     sprite */
    0x68, 0x00, 0x01, 0x00, 0x00,   /* push 100h        alpha */
    0xFF, 0x75, 0xE4,               /* push [ebp-1Ch]   y */
    0x8B, 0x10,                     /* mov edx, [eax] */
    0xFF, 0x75, 0xE0,               /* push [ebp-20h]   x */
    0xFF, 0x75, 0x08,               /* push [ebp+8]     dst */
    0xFF, 0x52, 0x10,               /* call [edx+10h]   Paint(dst, x, y, flags, clip) */
};

typedef int(__fastcall* SPRITEPAINTPROC)(BYTE* spr, void* edx, BYTE* dst, int x, int y, DWORD flags, GRECT* clip);

static int __stdcall light_alpha_sprite(BYTE* spr, BYTE* dst, int x, int y, GRECT* clip)
{
    SPRITEPAINTPROC paint = (SPRITEPAINTPROC)(*(void***)spr)[0x10 / 4];
    BYTE* base = (BYTE*)GetModuleHandleA(NULL);
    BYTE* mgr = base + RVA_LIGHT_MANAGER;

    if (!g_poqhd.light_smooth || !dst || dst[DBUF_BPP] != 16 || *(int*)(mgr + LIGHT_CELL) != 4 || !light_sync(mgr))
        return paint(spr, NULL, dst, x, y, 0x100, clip);

    GRECT* sr = (GRECT*)(spr + DBUF_RECT);
    GRECT* dr = (GRECT*)(dst + DBUF_RECT);
    GRECT a = { x, y, sr->w, sr->h };
    GRECT b = { 0, 0, dr->w, dr->h };
    GRECT r;

    if ((clip && !rect_intersect(&b, &b, clip)) || !rect_intersect(&r, &a, &b))
        return paint(spr, NULL, dst, x, y, 0x100, clip);

    BYTE* px = dbuf_prepare(dst);
    int pitch = *(int*)(dst + DBUF_PITCH);
    WORD* before = px ? malloc((size_t)r.w * r.h * 2) : NULL;

    if (before)
        for (int j = 0; j < r.h; j++)
            memcpy(before + (size_t)j * r.w, (WORD*)(px + (r.y + j) * pitch) + r.x, (size_t)r.w * 2);

    if (px)
        dbuf_unprepare(dst);

    int ret = paint(spr, NULL, dst, x, y, 0x100, clip);

    if (!before)
        return ret;

    GRID g;
    grid_get(&g, base + RVA_LIGHT_GRID);
    px = dbuf_prepare(dst);

    if (px)
    {
        for (int j = 0; j < r.h; j++)
        {
            WORD* d = (WORD*)(px + (r.y + j) * pitch) + r.x;
            const WORD* o = before + (size_t)j * r.w;
            int yy = r.y + j;

            for (int i = 0; i < r.w; i++)
            {
                /* changed by the sprite: lit like the scene at this pixel */
                if (d[i] != o[i])
                    d[i] = light_pixel(d[i], level_index(grid_level(&g, r.x + i, yy)), BAYER[yy & 3][(r.x + i) & 3]);
            }
        }

        dbuf_unprepare(dst);
    }

    free(before);
    return ret;
}

static void light_alpha_init(BYTE* base)
{
    BYTE* at = base + RVA_ALPHA_PUSHES;

    if (memcmp(at, ALPHA_ORIG, sizeof(ALPHA_ORIG)) != 0)
    {
        poqhd_log("light: alpha sprite call not as expected, left alone\n");
        return;
    }

    BYTE code[24];
    int n = 0;

    /* push clip; push y; push x; push dst; push eax (sprite); call light_alpha_sprite; nop... */
    code[n++] = 0xFF; code[n++] = 0x75; code[n++] = 0x10;
    code[n++] = 0xFF; code[n++] = 0x75; code[n++] = 0xE4;
    code[n++] = 0xFF; code[n++] = 0x75; code[n++] = 0xE0;
    code[n++] = 0xFF; code[n++] = 0x75; code[n++] = 0x08;
    code[n++] = 0x50;
    code[n++] = 0xE8;
    *(int*)(code + n) = (int)((BYTE*)light_alpha_sprite - (at + n + 4));
    n += 4;

    while (n < (int)sizeof(code))
        code[n++] = 0x90;

    DWORD old_protect;
    VirtualProtect(at, sizeof(code), PAGE_EXECUTE_READWRITE, &old_protect);
    memcpy(at, code, sizeof(code));
    VirtualProtect(at, sizeof(code), old_protect, &old_protect);
    FlushInstructionCache(GetCurrentProcess(), at, sizeof(code));
}
/* -------------------------------------------------------------------------
 * setup
 */

void poqhd_light_init()
{
    BYTE* base = (BYTE*)GetModuleHandleA(NULL);
    HMODULE omutil = GetModuleHandleA("OmUtil.dll");
    void* hooks[] = { (void*)light_scene, (void*)light_opaque, (void*)light_blend, (void*)light_row, (void*)light_fixed };
    int n = sizeof(HOOKS) / sizeof(HOOKS[0]);

    for (int i = 0; i < n; i++)
    {
        BYTE* t = base + HOOKS[i].thunk;

        if (!omutil || t[0] != 0xE9 || t + 5 + *(int*)(t + 1) != base + HOOKS[i].target)
        {
            poqhd_log("light: unexpected code at %08X, light functions left as they are\n", (unsigned)HOOKS[i].thunk);
            return;
        }
    }

    g_rect_intersect = (GRECTINTERSECTPROC)GetProcAddress(omutil, "?Intersect@GRECT@@QAEHABV1@@Z");
    g_rect_dtor = (GRECTDTORPROC)GetProcAddress(omutil, "??1GRECT@@QAE@XZ");

    if (!g_rect_intersect || !g_rect_dtor)
        return;

    g_scene_orig = (SCENEPROC)(base + HOOKS[0].target);
    g_opaque_orig = (SPRITEGRIDPROC)(base + HOOKS[1].target);
    g_blend_orig = (SPRITEGRIDPROC)(base + HOOKS[2].target);
    g_row_orig = (SPRITEROWPROC)(base + HOOKS[3].target);
    g_level_orig = (SPRITELEVELPROC)(base + HOOKS[4].target);

    for (int i = 0; i < n; i++)
    {
        BYTE* t = base + HOOKS[i].thunk;
        DWORD old_protect;

        VirtualProtect(t + 1, 4, PAGE_EXECUTE_READWRITE, &old_protect);
        *(int*)(t + 1) = (int)((BYTE*)hooks[i] - (t + 5));
        VirtualProtect(t + 1, 4, old_protect, &old_protect);
        FlushInstructionCache(GetCurrentProcess(), t, 5);
    }

    light_alpha_init(base);
    g_avx2 = cpu_avx2();
    light_selftest();
    poqhd_log("light: scene and sprite lighting replaced (%s)\n", g_poqhd.light_smooth ? "on" : "off");
}

/* the light factors per level for the renderer (r, g, b, 0); FALSE if not known */
BOOL poqhd_light_factors(float k[LEVELS][4])
{
    if (!g_k_valid)
        return FALSE;

    memcpy(k, g_k_float, sizeof(g_k_float));
    return TRUE;
}
