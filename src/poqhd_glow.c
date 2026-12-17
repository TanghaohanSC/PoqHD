/*
 * PoqHD effect glow.
 *
 * Spell, projectile and other effects (CNormalEffect, CFlyCycleObj,
 * CGhostMan, CMethodUnit: all drawn by 0xACD500) pick a blend mode from their
 * data. The engine has no additive blending, so glowing effects (fire,
 * lightning, magic) were made 50% translucent, (src + dst) / 2 truncated to
 * 16 bit: they look grey and wash out over bright ground.
 *
 * With effect_glow=1 those 50% effect paints blend by brightness instead:
 * bright effect pixels lighten like light does (screen blend), dark ones
 * (smoke, shadows) stay a 50% mix, in between is a smooth transition; the
 * result is dithered to 16 bit instead of truncated.
 *
 * The sprite is painted keyed and opaque, clipped to the area it is to cover
 * (with a margin), over a copy of it: the pixels that changed are its pixels,
 * they are then blended with the copy. If the sprite is not where it was
 * looked for (it reaches the margin's edge, or is not in the area: an offset
 * not accounted for), the area is restored and it is painted as the original
 * did.
 *
 * Scaled effects go through StretchPaint, see glow_stretch.
 */
#include <windows.h>
#include <string.h>
#include <math.h>
#include "core.h"
#include "poqhd.h"

#define RVA_EFFECT_FRAME_CALL   0x3D65C     /* call 0xA98332 (frame paint) in 0xACD500 */
#define RVA_FRAME_PAINT_THUNK   0x8332
#define RVA_EFFECT_STRETCH_CALL 0x3D5C8     /* push [ebp+8]; call [edi+1Ch] (scaled effects) in 0xACD500 */
#define RVA_FRAME_SPRITE_THUNK  0x625D      /* frame entry -> its sprite */
#define FLAG_HALF               0x80

typedef int(__fastcall* FRAMEPAINTPROC)(BYTE* frames, void* edx, BYTE* dst, int x, int y, int flags, void* clip);
typedef BYTE* (__fastcall* FRAMESPRITEPROC)(BYTE* entry, void* edx);

static FRAMEPAINTPROC g_frame_paint;
static FRAMESPRITEPROC g_frame_sprite;
static WORD* g_copy;
static size_t g_copy_size;

/* the glow blend of effect pixel s over background d (RGB565), dithered at (x, y) */
static WORD glow(WORD d, WORD s, int x, int y)
{
    float dr = (d >> 11) / 31.0f, dg = ((d >> 5) & 63) / 63.0f, db = (d & 31) / 31.0f;
    float sr = (s >> 11) / 31.0f, sg = ((s >> 5) & 63) / 63.0f, sb = (s & 31) / 31.0f;

    /* how much the effect pixel is light: 0 below 20% brightness, 1 above 70% */
    float lum = 0.299f * sr + 0.587f * sg + 0.114f * sb;
    float t = (lum - 0.2f) / 0.5f;
    t = t < 0 ? 0 : t > 1 ? 1 : t;
    t = t * t * (3 - 2 * t);

    float r = (dr + sr) * 0.5f, g = (dg + sg) * 0.5f, b = (db + sb) * 0.5f;
    r += t * ((1 - (1 - dr) * (1 - sr)) - r);
    g += t * ((1 - (1 - dg) * (1 - sg)) - g);
    b += t * ((1 - (1 - db) * (1 - sb)) - b);

    float k = (g_poqhd_bayer[y & 3][x & 3] - 8) / 256.0f;    /* 0..15/16 */
    int ri = (int)(r * 31 + k), gi = (int)(g * 63 + k), bi = (int)(b * 31 + k);

    ri = ri > 31 ? 31 : ri;
    gi = gi > 63 ? 63 : gi;
    bi = bi > 31 ? 31 : bi;
    return (WORD)(ri << 11 | gi << 5 | bi);
}

/* a rectangle of a 16 bit drawing buffer */
typedef struct
{
    BYTE* dst;
    int x, y, w, h;
} AREA;

/* the area's pixels kept in g_copy */
static BOOL area_save(const AREA* a)
{
    size_t need = (size_t)a->w * a->h;

    if (g_copy_size < need)
    {
        free(g_copy);
        g_copy = malloc(need * 2);
        g_copy_size = g_copy ? need : 0;
    }

    BYTE* pixels = g_copy ? poqhd_dbuf_lock(a->dst) : NULL;

    if (!pixels)
        return FALSE;

    int pitch = *(int*)(a->dst + DBUF_PITCH);

    for (int j = 0; j < a->h; j++)
        memcpy(g_copy + j * a->w, pixels + (a->y + j) * pitch + a->x * 2, (size_t)a->w * 2);

    poqhd_dbuf_unlock(a->dst);
    return TRUE;
}

/*
 * The pixels of the area a sprite painted keyed and opaque changed, blended
 * with the kept ones. When it changed none, or one on an edge watched (1 left,
 * 2 top, 4 right, 8 bottom: it reaches past the area), the area is given back
 * its kept pixels instead: FALSE.
 */
static BOOL area_glow(const AREA* a, int edges)
{
    BYTE* pixels = poqhd_dbuf_lock(a->dst);

    if (!pixels)
        return TRUE;

    int pitch = *(int*)(a->dst + DBUF_PITCH), changed = 0, edge = 0;

    for (int j = 0; j < a->h; j++)
    {
        WORD* row = (WORD*)(pixels + (a->y + j) * pitch) + a->x;
        WORD* old = g_copy + j * a->w;

        for (int i = 0; i < a->w; i++)
        {
            if (row[i] != old[i])
            {
                changed++;
                edge |= (i == 0) | (j == 0) << 1 | (i == a->w - 1) << 2 | (j == a->h - 1) << 3;
            }
        }
    }

    BOOL ok = changed && !(edge & edges);

    for (int j = 0; j < a->h; j++)
    {
        WORD* row = (WORD*)(pixels + (a->y + j) * pitch) + a->x;
        WORD* old = g_copy + j * a->w;

        if (!ok)
            memcpy(row, old, (size_t)a->w * 2);
        else
            for (int i = 0; i < a->w; i++)
                if (row[i] != old[i])
                    row[i] = glow(old[i], row[i], a->x + i, a->y + j);
    }

    poqhd_dbuf_unlock(a->dst);
    return ok;
}

/* the effect's frame paint (0xA98332): frames, dst, x, y, flags, clip (GRECT x, y, w, h or NULL) */
static int __fastcall glow_frame_paint(BYTE* frames, void* edx, BYTE* dst, int x, int y, int flags, int* clip)
{
    if (!g_poqhd.effect_glow || flags != FLAG_HALF || !frames || !dst || dst[DBUF_BPP] != 16)
        return g_frame_paint(frames, edx, dst, x, y, flags, clip);

    /* where the sprite goes (as 0xB2E2E0 places it) */
    BYTE* entry = *(BYTE**)frames + *(int*)(frames + 4) * 0x16;
    BYTE* sprite = g_frame_sprite(entry, NULL);
    int sw = sprite ? *(int*)(sprite + DBUF_W) : 0, sh = sprite ? *(int*)(sprite + DBUF_H) : 0;

    if (sw <= 0 || sh <= 0 || sw > 2048 || sh > 2048)
        return g_frame_paint(frames, edx, dst, x, y, flags, clip);

    /* the area: the sprite with a margin all round, within dst and the clip; edges watched where the margin is inside them */
    int mx0 = x + *(short*)(entry + 0x0E) - *(short*)(entry + 0x12) - 16;
    int my0 = y + *(short*)(entry + 0x10) - *(short*)(entry + 0x14) - 16;
    int mx1 = mx0 + sw + 32, my1 = my0 + sh + 32;
    int cx0 = 0, cy0 = 0, cx1 = *(int*)(dst + DBUF_W), cy1 = *(int*)(dst + DBUF_H);

    if (clip)
    {
        cx0 = max(cx0, clip[0]);
        cy0 = max(cy0, clip[1]);
        cx1 = min(cx1, clip[0] + clip[2]);
        cy1 = min(cy1, clip[1] + clip[3]);
    }

    AREA a = { dst, max(mx0, cx0), max(my0, cy0) };
    int edges = (mx0 > cx0) | (my0 > cy0) << 1 | (mx1 < cx1) << 2 | (my1 < cy1) << 3;

    a.w = min(mx1, cx1) - a.x;
    a.h = min(my1, cy1) - a.y;

    if (a.w <= 0 || a.h <= 0 || !area_save(&a))
        return g_frame_paint(frames, edx, dst, x, y, flags, clip);

    /* the sprite as it is, keyed and opaque, within the area only */
    int area_clip[4] = { a.x, a.y, a.w, a.h };
    int ret = g_frame_paint(frames, edx, dst, x, y, 0, area_clip);

    /* not where it was looked for (an offset not accounted for): painted as the original did */
    return area_glow(&a, edges) ? ret : g_frame_paint(frames, edx, dst, x, y, flags, clip);
}

/*
 * Scaled effects: StretchPaint(dst, x, y, dw, dh, sx, sy, flags, sw, sh, clip)
 * through the sprite's vtable +1Ch. RTBMP::StretchPaint only knows flags 0, 1
 * and 0x100: 50% effects were silently not drawn at all when scaled. They are
 * drawn here (keyed, then blended), so they appear; without effect_glow the
 * original call is made and they stay invisible as before.
 */
typedef int(__fastcall* STRETCHPROC)(BYTE* self, void* edx, BYTE* dst, int x, int y, int dw, int dh, int sx, int sy,
    int flags, int sw, int sh, int* clip);

static int __fastcall glow_stretch(BYTE* self, void* edx, BYTE* dst, int x, int y, int dw, int dh, int sx, int sy,
    int flags, int sw, int sh, int* clip)
{
    STRETCHPROC orig = (STRETCHPROC)(*(void***)self)[0x1C / 4];

    if (!g_poqhd.effect_glow || flags != FLAG_HALF || !dst || dst[DBUF_BPP] != 16 || dw <= 0 || dh <= 0)
        return orig(self, edx, dst, x, y, dw, dh, sx, sy, flags, sw, sh, clip);

    int x0 = max(x, 0), y0 = max(y, 0);
    int x1 = min(x + dw, *(int*)(dst + DBUF_W)), y1 = min(y + dh, *(int*)(dst + DBUF_H));

    if (clip)
    {
        x0 = max(x0, clip[0]);
        y0 = max(y0, clip[1]);
        x1 = min(x1, clip[0] + clip[2]);
        y1 = min(y1, clip[1] + clip[3]);
    }

    AREA a = { dst, x0, y0, x1 - x0, y1 - y0 };

    if (a.w <= 0 || a.h <= 0)
        return 1;

    if (!area_save(&a))
        return orig(self, edx, dst, x, y, dw, dh, sx, sy, flags, sw, sh, clip);

    /* the scaled sprite, keyed and opaque (stays within its rectangle) */
    int ret = orig(self, edx, dst, x, y, dw, dh, sx, sy, 0, sw, sh, clip);

    area_glow(&a, 0);
    return ret;
}
/*
 * At 0xACD5C8 "push [ebp+8]; call [edi+1Ch]" (6 bytes) becomes "call stub; nop":
 * the stub pushes dst itself and continues in glow_stretch with ecx = the sprite.
 */
void* g_glow_stretch_target __asm__("poqhd_glow_stretch_target");

__attribute__((naked)) static void glow_stretch_stub(void)
{
    __asm__ volatile(
        "popl %eax\n\t"
        "pushl 8(%ebp)\n\t"
        "pushl %eax\n\t"
        "jmp *poqhd_glow_stretch_target\n\t");
}

void poqhd_glow_init()
{
    BYTE* base = (BYTE*)GetModuleHandleA(NULL);
    BYTE* call = base + RVA_EFFECT_FRAME_CALL;

    if (call[0] != 0xE8 || call + 5 + *(int*)(call + 1) != base + RVA_FRAME_PAINT_THUNK)
    {
        poqhd_log("glow: effect paint not recognized, effects keep their blend\n");
        return;
    }

    g_frame_paint = (FRAMEPAINTPROC)(base + RVA_FRAME_PAINT_THUNK);
    g_frame_sprite = (FRAMESPRITEPROC)(base + RVA_FRAME_SPRITE_THUNK);

    poqhd_patch_rel32(call, (void*)glow_frame_paint);

    /* scaled effects */
    BYTE* site = base + RVA_EFFECT_STRETCH_CALL;
    static const BYTE expect[6] = { 0xFF, 0x75, 0x08, 0xFF, 0x57, 0x1C };

    if (memcmp(site, expect, 6) == 0)
    {
        g_glow_stretch_target = (void*)glow_stretch;

        BYTE code[6] = { 0xE8, 0, 0, 0, 0, 0x90 };

        *(int*)(code + 1) = (int)((BYTE*)glow_stretch_stub - (site + 5));
        poqhd_patch(site, code, 6);
    }
    else
    {
        poqhd_log("glow: scaled effect paint not recognized, left as it is\n");
    }

    poqhd_log("glow: 50%% effects blend by brightness (%s)\n", g_poqhd.effect_glow ? "on" : "off");
}
