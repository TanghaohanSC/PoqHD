/*
 * PoqHD weather: rain and snow drawn by the Direct3D 11 renderer.
 *
 * The game draws every raindrop as an opaque 2x10 block and every snowflake
 * as a 3x3 block from tiny sprites (CRAIN/CSnow, vtable +14h), at integer
 * positions; at 4K a raindrop is a solid 4x20 bar. Here the two paint
 * functions record the particles instead (position, velocity, the colour of
 * the sprite the game built for them) and the renderer draws them at display
 * resolution: raindrops as thin translucent streaks along their direction of
 * fall, as long as the distance they cover in a tick (motion blur), snowflakes
 * as soft round flakes.
 *
 * The particles of a frame are handed over when the game shows that frame, so
 * they always match the picture. Snow retires flakes whose paint call drew
 * nothing; that result (on screen or not) is computed exactly as Paint does.
 * weather_hd=0 keeps the original drawing.
 */
#include <windows.h>
#include <string.h>
#include "core.h"
#include "poqhd.h"

#define RVA_RAIN_VTBL   0x1ECF78    /* CRAIN */
#define RVA_SNOW_VTBL   0x1ECFA8    /* CSnow */
#define RVA_CLIP_RECT   0x25C9DC    /* GRECT { x, y, w, h }: the screen, the clip of all particle paints */
#define VT_PAINT        0x14

/* particle, 0x34 bytes */
#define P_SIZE  0x34
#define P_LIFE  0x04
#define P_TYPE  0x08
#define P_X     0x0C
#define P_Y     0x10
#define P_W     0x1C
#define P_H     0x20
#define P_VX    0x28
#define P_VY    0x2C

/* DBUF: +0Ch/+10h size, +40h bits per pixel, +5Ch pitch; virtuals +44h Prepare, +48h Unprepare */
typedef BYTE* (__fastcall* DBUFPREPAREPROC)(BYTE* self, void* edx, void* rect);
typedef int(__fastcall* DBUFUNPREPAREPROC)(BYTE* self, void* edx);
typedef void(__fastcall* WEATHERPAINTPROC)(BYTE* self, void* edx, BYTE* dst);

#define MAX_PARTICLES 8192

static CRITICAL_SECTION g_cs;
static BOOL g_hooked;
static WEATHERPAINTPROC g_rain_paint, g_snow_paint;
static int* g_clip;

static POQHD_PARTICLE g_pending[MAX_PARTICLES];
static int g_pending_n;
static BOOL g_painted;            /* a weather paint ran since the last hand-over */
static DWORD g_last_paint;
static POQHD_PARTICLE g_shown[MAX_PARTICLES];
static int g_shown_n;
static DWORD g_shown_serial;

/* average colour of a particle sprite (premultiplied by nothing, 0..1) */
static void sprite_colour(BYTE* sprite, float* rgb)
{
    rgb[0] = rgb[1] = rgb[2] = 0.8f;

    if (!sprite || sprite[0x40] != 16)
        return;

    int w = *(int*)(sprite + 0x0C), h = *(int*)(sprite + 0x10);
    BYTE* pixels = ((DBUFPREPAREPROC)(*(void***)sprite)[0x44 / 4])(sprite, NULL, NULL);

    if (!pixels)
        return;

    int pitch = *(int*)(sprite + 0x5C);
    float r = 0, g = 0, b = 0;
    int n = 0;

    for (int y = 0; y < h && y < 64; y++)
    {
        for (int x = 0; x < w && x < 64; x++)
        {
            WORD c = *(WORD*)(pixels + y * pitch + x * 2);

            /* black is the colour key */
            if (!c)
                continue;

            r += (c >> 11) / 31.0f;
            g += ((c >> 5) & 63) / 63.0f;
            b += (c & 31) / 31.0f;
            n++;
        }
    }

    ((DBUFUNPREPAREPROC)(*(void***)sprite)[0x48 / 4])(sprite, NULL);

    if (n)
    {
        rgb[0] = r / n;
        rgb[1] = g / n;
        rgb[2] = b / n;
    }
}

/* what DBUF::Paint draws of a w x h block at x, y on dst: TRUE if anything */
static BOOL on_screen(BYTE* dst, int x, int y, int w, int h)
{
    int x0 = max(max(x, g_clip[0]), 0);
    int y0 = max(max(y, g_clip[1]), 0);
    int x1 = min(min(x + w, g_clip[0] + g_clip[2]), *(int*)(dst + 0x0C));
    int y1 = min(min(y + h, g_clip[1] + g_clip[3]), *(int*)(dst + 0x10));

    return x1 > x0 && y1 > y0;
}

static void add_particle(float x0, float y0, float x1, float y1, float width, float kind, const float* rgb, float alpha)
{
    if (g_pending_n >= MAX_PARTICLES)
        return;

    POQHD_PARTICLE* p = &g_pending[g_pending_n++];
    p->tail[0] = x0;
    p->tail[1] = y0;
    p->head[0] = x1;
    p->head[1] = y1;
    p->width = width;
    p->kind = kind;
    p->rgba[0] = rgb[0];
    p->rgba[1] = rgb[1];
    p->rgba[2] = rgb[2];
    p->rgba[3] = alpha;
}

/* CRAIN +14h: particles [this+8], count [this+4], sprites [this+1Ch + type * 4] */
static void __fastcall rain_paint(BYTE* self, void* edx, BYTE* dst)
{
    if (!g_poqhd.weather_hd)
    {
        g_rain_paint(self, edx, dst);
        return;
    }

    int count = *(int*)(self + 4);
    BYTE* parts = *(BYTE**)(self + 8);
    float colour[3][3];

    for (int t = 0; t < 3; t++)
        sprite_colour(*(BYTE**)(self + 0x1C + t * 4), colour[t]);

    EnterCriticalSection(&g_cs);
    g_painted = TRUE;
    g_last_paint = GetTickCount();

    for (int i = 0; i < count && parts; i++)
    {
        BYTE* p = parts + i * P_SIZE;
        int type = *(int*)(p + P_TYPE);

        if (*(int*)(p + P_LIFE) <= 0 || type < 0 || type > 2)
            continue;

        int x = *(int*)(p + P_X), y = *(int*)(p + P_Y), w = *(int*)(p + P_W), h = *(int*)(p + P_H);
        float vx = (float)*(int*)(p + P_VX), vy = (float)*(int*)(p + P_VY);

        if (!on_screen(dst, x, y, w, h))
            continue;

        /*
         * The streak ends where the original drop ends and reaches back over
         * the distance covered in one tick (at least the original length).
         */
        float hx = x + w * 0.5f, hy = (float)(y + h);
        float len2 = vx * vx + vy * vy;
        float k = len2 > 1.0f ? 1.0f : 0.0f;
        float tx = hx - vx * k, ty = hy - vy * k;

        if ((hx - tx) * (hx - tx) + (hy - ty) * (hy - ty) < (float)(h * h))
        {
            tx = hx;
            ty = hy - h;
        }

        add_particle(tx, ty, hx, hy, w * 0.6f, 0.0f, colour[type], 0.55f);
    }

    LeaveCriticalSection(&g_cs);
}

/* CSnow +14h: particles [this+8], count [this+24h], one sprite [this+14h]; a flake drawn nowhere dies */
static void __fastcall snow_paint(BYTE* self, void* edx, BYTE* dst)
{
    if (!g_poqhd.weather_hd)
    {
        g_snow_paint(self, edx, dst);
        return;
    }

    int count = *(int*)(self + 0x24);
    BYTE* parts = *(BYTE**)(self + 8);
    float colour[3];

    sprite_colour(*(BYTE**)(self + 0x14), colour);

    EnterCriticalSection(&g_cs);
    g_painted = TRUE;
    g_last_paint = GetTickCount();

    for (int i = 0; i < count && parts; i++)
    {
        BYTE* p = parts + i * P_SIZE;
        int x = *(int*)(p + P_X), y = *(int*)(p + P_Y), w = *(int*)(p + P_W), h = *(int*)(p + P_H);

        if (!on_screen(dst, x, y, w, h))
        {
            *(int*)(p + P_LIFE) = 0;
            continue;
        }

        float cx = x + w * 0.5f, cy = y + h * 0.5f;
        add_particle(cx, cy, cx, cy, max(w, h) * 0.65f, 1.0f, colour, 0.9f);
    }

    LeaveCriticalSection(&g_cs);
}

/* the game showed a frame: its particles become the ones drawn */
void poqhd_weather_frame()
{
    if (!g_hooked)
        return;

    EnterCriticalSection(&g_cs);

    /*
     * The primary is updated more than once per frame (frame, cursor): only a
     * frame that painted weather replaces the particles, and they go away once
     * no weather has been painted for a while (it stopped, another scene).
     */
    if (g_painted)
    {
        memcpy(g_shown, g_pending, g_pending_n * sizeof(POQHD_PARTICLE));
        g_shown_n = g_pending_n;
        g_shown_serial++;
        g_pending_n = 0;
        g_painted = FALSE;
    }
    else if (g_shown_n && GetTickCount() - g_last_paint > 100)
    {
        g_shown_n = 0;
        g_shown_serial++;
    }

    LeaveCriticalSection(&g_cs);
}

/* copies the particles of the frame on screen, logical coordinates; returns the count */
int poqhd_weather_particles(POQHD_PARTICLE* out, int max_n)
{
    if (!g_hooked)
        return 0;

    EnterCriticalSection(&g_cs);
    int n = min(g_shown_n, max_n);
    memcpy(out, g_shown, n * sizeof(POQHD_PARTICLE));
    LeaveCriticalSection(&g_cs);
    return n;
}

static BOOL patch_vtable(BYTE* slot, void* hook, void** orig, const BYTE* base)
{
    void* cur = *(void**)slot;

    /* the slot must point into the game */
    if ((BYTE*)cur < base || (BYTE*)cur >= base + 0x600000)
        return FALSE;

    DWORD old_protect;

    if (!VirtualProtect(slot, 4, PAGE_READWRITE, &old_protect))
        return FALSE;

    *orig = cur;
    *(void**)slot = hook;
    VirtualProtect(slot, 4, old_protect, &old_protect);
    return TRUE;
}

void poqhd_weather_init()
{
    BYTE* base = (BYTE*)GetModuleHandleA(NULL);

    InitializeCriticalSection(&g_cs);
    g_clip = (int*)(base + RVA_CLIP_RECT);

    /* the slots hold jmp thunks to 0xAD5700 (rain) and 0xAD60B0 (snow) */
    BYTE* rain = *(BYTE**)(base + RVA_RAIN_VTBL + VT_PAINT);
    BYTE* snow = *(BYTE**)(base + RVA_SNOW_VTBL + VT_PAINT);

    if (rain[0] != 0xE9 || rain + 5 + *(int*)(rain + 1) != base + 0x45700 ||
        snow[0] != 0xE9 || snow + 5 + *(int*)(snow + 1) != base + 0x460B0)
    {
        poqhd_log("weather: paint functions not recognized, original drawing kept\n");
        return;
    }

    if (!patch_vtable(base + RVA_RAIN_VTBL + VT_PAINT, (void*)rain_paint, (void**)&g_rain_paint, base) ||
        !patch_vtable(base + RVA_SNOW_VTBL + VT_PAINT, (void*)snow_paint, (void**)&g_snow_paint, base))
    {
        poqhd_log("weather: hook failed\n");
        return;
    }

    g_hooked = TRUE;
    poqhd_log("weather: rain and snow drawn by the renderer (%s)\n", g_poqhd.weather_hd ? "on" : "off, original");
}
