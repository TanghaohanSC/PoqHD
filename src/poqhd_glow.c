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
 * The sprite is painted keyed and opaque over a copy of the area it covers,
 * the pixels that changed are its pixels; they are then blended with the copy.
 * If the sprite reaches past the area (an offset not accounted for), the area
 * is restored and painted as the original did.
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
typedef BYTE* (__fastcall* PREPAREPROC)(BYTE* self, void* edx, void* rect);
typedef int(__fastcall* UNPREPAREPROC)(BYTE* self, void* edx);

static FRAMEPAINTPROC g_frame_paint;
static FRAMESPRITEPROC g_frame_sprite;
static WORD* g_copy;
static size_t g_copy_size;

static const float BAYER4[16] =
{
    0 / 16.0f, 8 / 16.0f, 2 / 16.0f, 10 / 16.0f,
    12 / 16.0f, 4 / 16.0f, 14 / 16.0f, 6 / 16.0f,
    3 / 16.0f, 11 / 16.0f, 1 / 16.0f, 9 / 16.0f,
    15 / 16.0f, 7 / 16.0f, 13 / 16.0f, 5 / 16.0f,
};

static BYTE* prepare(BYTE* buf)
{
    return ((PREPAREPROC)(*(void***)buf)[0x44 / 4])(buf, NULL, NULL);
}

static void unprepare(BYTE* buf)
{
    ((UNPREPAREPROC)(*(void***)buf)[0x48 / 4])(buf, NULL);
}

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

    float k = BAYER4[(y & 3) * 4 + (x & 3)];
    int ri = (int)(r * 31 + k), gi = (int)(g * 63 + k), bi = (int)(b * 31 + k);

    ri = ri > 31 ? 31 : ri;
    gi = gi > 63 ? 63 : gi;
    bi = bi > 31 ? 31 : bi;
    return (WORD)(ri << 11 | gi << 5 | bi);
}

/* the effect's frame paint (0xA98332): frames, dst, x, y, flags, clip */
static int __fastcall glow_frame_paint(BYTE* frames, void* edx, BYTE* dst, int x, int y, int flags, int* clip)
{
    if (!g_poqhd.effect_glow || flags != FLAG_HALF || !frames || !dst || dst[0x40] != 16)
        return g_frame_paint(frames, edx, dst, x, y, flags, clip);

    /* where the sprite goes (as 0xB2E2E0 places it), with a margin all round */
    BYTE* entry = *(BYTE**)frames + *(int*)(frames + 4) * 0x16;
    BYTE* sprite = g_frame_sprite(entry, NULL);

    if (!sprite)
        return g_frame_paint(frames, edx, dst, x, y, flags, clip);

    int sx = x + *(short*)(entry + 0x0E) - *(short*)(entry + 0x12);
    int sy = y + *(short*)(entry + 0x10) - *(short*)(entry + 0x14);
    int sw = *(int*)(sprite + 0x0C), sh = *(int*)(sprite + 0x10);
    int margin = 16;

    int dw = *(int*)(dst + 0x0C), dh = *(int*)(dst + 0x10);
    int x0 = max(sx - margin, 0), y0 = max(sy - margin, 0);
    int x1 = min(sx + sw + margin, dw), y1 = min(sy + sh + margin, dh);

    if (sw <= 0 || sh <= 0 || sw > 2048 || sh > 2048)
        return g_frame_paint(frames, edx, dst, x, y, flags, clip);

    if (x1 <= x0 || y1 <= y0)
        return g_frame_paint(frames, edx, dst, x, y, flags, clip);

    int w = x1 - x0, h = y1 - y0;
    size_t need = (size_t)w * h;

    if (g_copy_size < need)
    {
        free(g_copy);
        g_copy = malloc(need * 2);
        g_copy_size = g_copy ? need : 0;

        if (!g_copy)
            return g_frame_paint(frames, edx, dst, x, y, flags, clip);
    }

    BYTE* pixels = prepare(dst);

    if (!pixels)
        return g_frame_paint(frames, edx, dst, x, y, flags, clip);

    int pitch = *(int*)(dst + 0x5C);

    for (int j = 0; j < h; j++)
        memcpy(g_copy + j * w, pixels + (y0 + j) * pitch + x0 * 2, (size_t)w * 2);

    unprepare(dst);

    /* the sprite as it is, keyed and opaque */
    int ret = g_frame_paint(frames, edx, dst, x, y, 0, clip);

    pixels = prepare(dst);

    if (!pixels)
        return ret;

    /* a change on the border: the sprite reaches beyond the area, do it the original way */
    BOOL outside = FALSE;

    for (int j = 0; j < h && !outside; j++)
    {
        WORD* row = (WORD*)(pixels + (y0 + j) * pitch) + x0;
        WORD* old = g_copy + j * w;

        if (j == 0 || j == h - 1)
            outside = (y0 + j > 0 && y0 + j < dh - 1) && memcmp(row, old, (size_t)w * 2) != 0;
        else
            outside = (x0 > 0 && row[0] != old[0]) || (x1 < dw && row[w - 1] != old[w - 1]);
    }

    if (outside)
    {
        for (int j = 0; j < h; j++)
            memcpy(pixels + (y0 + j) * pitch + x0 * 2, g_copy + j * w, (size_t)w * 2);

        unprepare(dst);
        return g_frame_paint(frames, edx, dst, x, y, flags, clip);
    }

    for (int j = 0; j < h; j++)
    {
        WORD* row = (WORD*)(pixels + (y0 + j) * pitch) + x0;
        WORD* old = g_copy + j * w;

        for (int i = 0; i < w; i++)
        {
            if (row[i] != old[i])
                row[i] = glow(old[i], row[i], x0 + i, y0 + j);
        }
    }

    unprepare(dst);
    return ret;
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

    if (!g_poqhd.effect_glow || flags != FLAG_HALF || !dst || dst[0x40] != 16 || dw <= 0 || dh <= 0)
        return orig(self, edx, dst, x, y, dw, dh, sx, sy, flags, sw, sh, clip);

    int x0 = max(x, 0), y0 = max(y, 0);
    int x1 = min(x + dw, *(int*)(dst + 0x0C)), y1 = min(y + dh, *(int*)(dst + 0x10));

    if (clip)
    {
        x0 = max(x0, clip[0]);
        y0 = max(y0, clip[1]);
        x1 = min(x1, clip[0] + clip[2]);
        y1 = min(y1, clip[1] + clip[3]);
    }

    if (x1 <= x0 || y1 <= y0)
        return 1;

    int w = x1 - x0, h = y1 - y0;
    size_t need = (size_t)w * h;

    if (g_copy_size < need)
    {
        free(g_copy);
        g_copy = malloc(need * 2);
        g_copy_size = g_copy ? need : 0;

        if (!g_copy)
            return orig(self, edx, dst, x, y, dw, dh, sx, sy, flags, sw, sh, clip);
    }

    BYTE* pixels = prepare(dst);

    if (!pixels)
        return orig(self, edx, dst, x, y, dw, dh, sx, sy, flags, sw, sh, clip);

    int pitch = *(int*)(dst + 0x5C);

    for (int j = 0; j < h; j++)
        memcpy(g_copy + j * w, pixels + (y0 + j) * pitch + x0 * 2, (size_t)w * 2);

    unprepare(dst);

    /* the scaled sprite, keyed and opaque (stays within its rectangle) */
    int ret = orig(self, edx, dst, x, y, dw, dh, sx, sy, 0, sw, sh, clip);

    pixels = prepare(dst);

    if (!pixels)
        return ret;

    for (int j = 0; j < h; j++)
    {
        WORD* row = (WORD*)(pixels + (y0 + j) * pitch) + x0;
        WORD* old = g_copy + j * w;

        for (int i = 0; i < w; i++)
        {
            if (row[i] != old[i])
                row[i] = glow(old[i], row[i], x0 + i, y0 + j);
        }
    }

    unprepare(dst);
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

    DWORD old_protect;
    VirtualProtect(call + 1, 4, PAGE_EXECUTE_READWRITE, &old_protect);
    *(int*)(call + 1) = (int)((BYTE*)glow_frame_paint - (call + 5));
    VirtualProtect(call + 1, 4, old_protect, &old_protect);
    FlushInstructionCache(GetCurrentProcess(), call, 5);

    /* scaled effects */
    BYTE* site = base + RVA_EFFECT_STRETCH_CALL;
    static const BYTE expect[6] = { 0xFF, 0x75, 0x08, 0xFF, 0x57, 0x1C };

    if (memcmp(site, expect, 6) == 0)
    {
        g_glow_stretch_target = (void*)glow_stretch;

        BYTE code[6] = { 0xE8, 0, 0, 0, 0, 0x90 };
        *(int*)(code + 1) = (int)((BYTE*)glow_stretch_stub - (site + 5));

        VirtualProtect(site, 6, PAGE_EXECUTE_READWRITE, &old_protect);
        memcpy(site, code, 6);
        VirtualProtect(site, 6, old_protect, &old_protect);
        FlushInstructionCache(GetCurrentProcess(), site, 6);
    }
    else
    {
        poqhd_log("glow: scaled effect paint not recognized, left as it is\n");
    }

    poqhd_log("glow: 50%% effects blend by brightness (%s)\n", g_poqhd.effect_glow ? "on" : "off");
}
