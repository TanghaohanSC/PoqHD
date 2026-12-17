/*
 * PoqHD fixes: places where the 2002 engine assumed an 800x600 screen or
 * took a shortcut that is no longer needed.
 *
 *  - weather: the rain/snow particle count is picked for 640/800/1024 wide
 *    screens; scaled by screen area so the density matches the original.
 *  - positional sound: audible distances were tuned for an 800 pixel wide
 *    view and scale with the view now; the hard DirectSound pan law (the far
 *    ear only, in decibels) is replaced by a constant power pan.
 *  - scene fade: 8 shade levels stepped every 3 ticks; the two neighbouring
 *    levels are now mixed per pixel by the tick in between (24 steps at the
 *    full tick rate, smoothed further by the renderer's deband).
 *  - StretchPaint (minimap, enlarged monsters, scaled effects): nearest
 *    neighbour; now an area average when shrinking and bilinear when
 *    enlarging, with soft colour key edges.
 */
#include <windows.h>
#include <commctrl.h>
#include <math.h>
#include "core.h"
#include "poqhd.h"

/* Poq.exe (build 8087562) */
#define RVA_THUNK_WEATHER       0x3B4D
#define RVA_WEATHER             0x44BC0
#define RVA_THUNK_FADE          0x7509
#define RVA_FADE                0xA6770
#define RVA_SND_MIN_DIST        0x554978
#define RVA_SND_MAX_DIST        0x55497C
#define RVA_SND_PAN_RANGE       0x554B1C

/* Gfx3D.dll: the jump every DBUF/CDD/SBMP vtable uses for StretchPaint */
#define RVA_GFX_STRETCH_THUNK   0x1B5E
#define RVA_GFX_STRETCH         0x6A9F0     /* DBUF::StretchPaint */

typedef struct
{
    int x, y, w, h;
} GRECT4;

typedef int(__fastcall* WEATHERPROC)(BYTE* self, void* edx, int percent);
typedef int(__fastcall* FADEPROC)(BYTE* self, void* edx, BYTE* dst);
typedef int(__fastcall* STRETCHPROC)(BYTE* self, void* edx, BYTE* dst, int x, int y, int dw, int dh, int sx, int sy,
    int flags, int sw, int sh, GRECT4* clip);
typedef long(__cdecl* SNDPLAYEXPROC)(DWORD id, int a, DWORD vol, int pan, int mode, int b, int c);
typedef long(__cdecl* SNDADJUSTPROC)(DWORD id, DWORD vol, int pan, DWORD flags, int a, int b);
typedef BYTE* (__fastcall* PREPAREPROC)(BYTE* self, void* edx, void* rect);
typedef void(__fastcall* UNPREPAREPROC)(BYTE* self);

static BYTE* g_base;
static WEATHERPROC g_weather_orig;
static FADEPROC g_fade_orig;
static STRETCHPROC g_stretch_orig;
static SNDPLAYEXPROC g_play_orig;
static SNDADJUSTPROC g_adjust_orig;

static void* fix_thunk(BYTE* module, DWORD thunk_rva, DWORD target_rva, void* hook)
{
    BYTE* t = module + thunk_rva;

    if (t[0] != 0xE9 || (target_rva && t + 5 + *(int*)(t + 1) != module + target_rva))
        return NULL;

    void* target = t + 5 + *(int*)(t + 1);
    DWORD old_protect;

    VirtualProtect(t + 1, 4, PAGE_EXECUTE_READWRITE, &old_protect);
    *(int*)(t + 1) = (int)((BYTE*)hook - (t + 5));
    VirtualProtect(t + 1, 4, old_protect, &old_protect);
    FlushInstructionCache(GetCurrentProcess(), t, 5);
    return target;
}

static void* fix_import(BYTE* module, void* fn, void* hook)
{
    IMAGE_NT_HEADERS* nt = (IMAGE_NT_HEADERS*)(module + ((IMAGE_DOS_HEADER*)module)->e_lfanew);
    IMAGE_DATA_DIRECTORY* dir = &nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];

    if (!fn || !dir->VirtualAddress)
        return NULL;

    for (IMAGE_IMPORT_DESCRIPTOR* d = (void*)(module + dir->VirtualAddress); d->Name; d++)
    {
        for (void** slot = (void**)(module + d->FirstThunk); *slot; slot++)
        {
            if (*slot == fn)
            {
                DWORD old_protect;
                VirtualProtect(slot, 4, PAGE_READWRITE, &old_protect);
                *slot = hook;
                VirtualProtect(slot, 4, old_protect, &old_protect);
                return fn;
            }
        }
    }

    return NULL;
}

static BYTE* dbuf_prepare(BYTE* d)
{
    return ((PREPAREPROC)(*(void***)d)[0x44 / 4])(d, NULL, NULL);
}

static void dbuf_unprepare(BYTE* d)
{
    ((UNPREPAREPROC)(*(void***)d)[0x48 / 4])(d);
}

/* -------------------------------------------------------------------------
 * weather
 */

static int __fastcall fix_weather(BYTE* self, void* edx, int percent)
{
    int ret = g_weather_orig(self, edx, percent);
    int w = g_ddraw.width, h = g_ddraw.height;

    /* the 256 base count was meant for 1024x768 (640 and 800 wide screens have their own) */
    if (w != 640 && w != 800 && w * h > 1024 * 768)
        *(int*)(self + 4) = (int)((LONGLONG)*(int*)(self + 4) * w * h / (1024 * 768));

    return ret;
}

/* -------------------------------------------------------------------------
 * positional sound
 */

static void fix_sound_distances()
{
    static int orig_min, orig_max, set_min, set_max;
    int* dmin = (int*)(g_base + RVA_SND_MIN_DIST);
    int* dmax = (int*)(g_base + RVA_SND_MAX_DIST);

    /* the sound system (re)initialises them with the 800x600 values */
    if (*dmin != set_min || *dmax != set_max)
    {
        orig_min = *dmin;
        orig_max = *dmax;
    }

    if (orig_min <= 0 || orig_max <= orig_min)
        return;

    double k = !g_poqhd.menu && g_ddraw.width > 800 ? g_ddraw.width / 800.0 : 1.0;

    set_min = (int)(orig_min * k);
    set_max = (int)(orig_max * k);
    *dmin = set_min;
    *dmax = set_max;
}

/*
 * The game's pan is a position (-range .. range, |dx| / distance). Mfx turns
 * it into DSBPAN = pan * 100 mB, i.e. the far ear is attenuated by |pan| dB
 * (a sound a third of the way to the side lost 37 dB on one ear). Here the
 * position is spread with a constant power law and the far ear attenuated by
 * the matching level difference.
 */
static int fix_pan(int pan)
{
    int range = *(int*)(g_base + RVA_SND_PAN_RANGE);

    if (!pan || range <= 0)
        return pan;

    double p = fabs((double)pan / range);

    if (p > 1.0)
        p = 1.0;

    double a = (p + 1.0) * 3.14159265358979 / 4.0;
    double g_far = cos(a), g_near = sin(a);
    double db = g_far > 1e-5 ? 20.0 * log10(g_near / g_far) : 100.0;
    int v = (int)(db * range / 100.0 + 0.5);

    if (v > range)
        v = range;

    return pan < 0 ? -v : v;
}

static long __cdecl fix_snd_play(DWORD id, int a, DWORD vol, int pan, int mode, int b, int c)
{
    fix_sound_distances();
    return g_play_orig(id, a, vol, fix_pan(pan), mode, b, c);
}

static long __cdecl fix_snd_adjust(DWORD id, DWORD vol, int pan, DWORD flags, int a, int b)
{
    fix_sound_distances();
    return g_adjust_orig(id, vol, fix_pan(pan), flags, a, b);
}

/* -------------------------------------------------------------------------
 * scene fade
 *
 * this+0x08 counter (one per tick), level = counter / 3 (mode 2: 7 - that),
 * this+0x10 frames left, this+0x14 mode 1..3. The original draws the level;
 * the level 3 counts further is drawn as well and the two are mixed by the
 * counter's position in between.
 */

static const BYTE BAYER4[4][4] =
{
    {   8, 136,  40, 168 },
    { 200,  72, 232, 104 },
    {  56, 184,  24, 152 },
    { 248, 120, 216,  88 },
};

static int __fastcall fix_fade(BYTE* self, void* edx, BYTE* dst)
{
    int mode = *(int*)(self + 0x14);
    int counter = *(int*)(self + 0x08);
    int frames = *(int*)(self + 0x10);
    int part = counter % 3;

    /* nothing to mix: before/after the fade, at a whole level, or the next one would be off the end */
    if (mode < 1 || mode > 3 || part == 0 || counter < 0 || counter + 3 > 23 || !dst || dst[0x40] != 16)
        return g_fade_orig(self, edx, dst);

    int ret = g_fade_orig(self, edx, dst);

    BYTE* px = dbuf_prepare(dst);
    int pitch = *(int*)(dst + 0x5C);
    int w = *(int*)(dst + 0x0C), h = *(int*)(dst + 0x10);
    WORD* first = px ? malloc((size_t)w * h * 2) : NULL;

    if (first)
        for (int y = 0; y < h; y++)
            memcpy(first + (size_t)y * w, px + y * pitch, (size_t)w * 2);

    if (px)
        dbuf_unprepare(dst);

    if (!first)
        return ret;

    /* the neighbouring level, without advancing the fade twice */
    *(int*)(self + 0x08) = counter + 3;
    *(int*)(self + 0x10) = frames;
    g_fade_orig(self, edx, dst);
    *(int*)(self + 0x08) = counter;

    px = dbuf_prepare(dst);

    if (px)
    {
        /* towards the neighbour by part / 3 */
        int t = part * 256 / 3;

        for (int y = 0; y < h; y++)
        {
            WORD* d = (WORD*)(px + y * pitch);
            const WORD* a = first + (size_t)y * w;
            const BYTE* bayer = BAYER4[y & 3];

            for (int x = 0; x < w; x++)
                d[x] = t > bayer[x & 3] ? d[x] : a[x];
        }

        dbuf_unprepare(dst);
    }

    free(first);
    return ret;
}

/* -------------------------------------------------------------------------
 * StretchPaint
 */

static inline void unpack565(WORD c, int* r, int* g, int* b)
{
    *r = c >> 11;
    *g = (c >> 5) & 63;
    *b = c & 31;
}

static int __fastcall fix_stretch(BYTE* self, void* edx, BYTE* dst, int x, int y, int dw, int dh, int sx, int sy,
    int flags, int sw, int sh, GRECT4* clip)
{
    if (!g_poqhd.filter_stretch || !self || !dst || self[0x40] != 16 || dst[0x40] != 16 || (flags != 0 && flags != 1) ||
        dw <= 0 || dh <= 0 || sw <= 0 || sh <= 0 || (dw == sw && dh == sh))
    {
        return g_stretch_orig(self, edx, dst, x, y, dw, dh, sx, sy, flags, sw, sh, clip);
    }

    int src_w = *(int*)(self + 0x0C), src_h = *(int*)(self + 0x10);

    if (sx < 0 || sy < 0 || sx + sw > src_w || sy + sh > src_h)
        return g_stretch_orig(self, edx, dst, x, y, dw, dh, sx, sy, flags, sw, sh, clip);

    /* destination area: the rectangle within the buffer and the clip */
    int x0 = max(x, 0), y0 = max(y, 0);
    int x1 = min(x + dw, *(int*)(dst + 0x0C)), y1 = min(y + dh, *(int*)(dst + 0x10));

    if (clip)
    {
        x0 = max(x0, clip->x);
        y0 = max(y0, clip->y);
        x1 = min(x1, clip->x + clip->w);
        y1 = min(y1, clip->y + clip->h);
    }

    if (x1 <= x0 || y1 <= y0)
        return 1;

    BOOL keyed = flags == 0;
    WORD key = (WORD)*(int*)(self + 0x20);

    BYTE* sp = dbuf_prepare(self);
    int spitch = *(int*)(self + 0x5C);
    BYTE* dp = sp ? dbuf_prepare(dst) : NULL;
    int dpitch = *(int*)(dst + 0x5C);

    if (!sp || !dp)
    {
        if (sp)
            dbuf_unprepare(self);

        return g_stretch_orig(self, edx, dst, x, y, dw, dh, sx, sy, flags, sw, sh, clip);
    }

    BOOL shrink_x = sw > dw, shrink_y = sh > dh;

    for (int py = y0; py < y1; py++)
    {
        WORD* drow = (WORD*)(dp + py * dpitch);

        /* source span of this row: [ya, yb) in 16.16 */
        LONGLONG ya = ((LONGLONG)(py - y) * sh << 16) / dh, yb = ((LONGLONG)(py - y + 1) * sh << 16) / dh;
        LONGLONG yc = ((LONGLONG)(2 * (py - y) + 1) * sh << 16) / (2 * dh) - 32768;

        for (int px = x0; px < x1; px++)
        {
            LONGLONG xa = ((LONGLONG)(px - x) * sw << 16) / dw, xb = ((LONGLONG)(px - x + 1) * sw << 16) / dw;
            LONGLONG xc = ((LONGLONG)(2 * (px - x) + 1) * sw << 16) / (2 * dw) - 32768;

            /* weighted sum over the footprint (shrinking) or the 2x2 neighbourhood (enlarging), 8 bit weights */
            int tx0, tx1, ty0, ty1;

            if (shrink_x) { tx0 = (int)(xa >> 16); tx1 = (int)((xb + 65535) >> 16); }
            else { tx0 = (int)(max(xc, 0) >> 16); tx1 = tx0 + 2; }

            if (shrink_y) { ty0 = (int)(ya >> 16); ty1 = (int)((yb + 65535) >> 16); }
            else { ty0 = (int)(max(yc, 0) >> 16); ty1 = ty0 + 2; }

            DWORD wr = 0, wg = 0, wb = 0, wsum = 0, wall = 0;

            for (int ty = ty0; ty < ty1; ty++)
            {
                int wy;

                if (shrink_y)
                {
                    LONGLONG lo = max((LONGLONG)ty << 16, ya), hi = min((LONGLONG)(ty + 1) << 16, yb);
                    wy = (int)((hi - lo) >> 8);
                }
                else
                {
                    int f = (int)(max(yc, 0) & 65535) >> 8;
                    wy = ty == ty0 ? 256 - f : f;
                }

                if (wy <= 0)
                    continue;

                const WORD* srow = (const WORD*)(sp + (sy + min(ty, sh - 1)) * spitch) + sx;

                for (int tx = tx0; tx < tx1; tx++)
                {
                    int wx;

                    if (shrink_x)
                    {
                        LONGLONG lo = max((LONGLONG)tx << 16, xa), hi = min((LONGLONG)(tx + 1) << 16, xb);
                        wx = (int)((hi - lo) >> 8);
                    }
                    else
                    {
                        int f = (int)(max(xc, 0) & 65535) >> 8;
                        wx = tx == tx0 ? 256 - f : f;
                    }

                    if (wx <= 0)
                        continue;

                    DWORD wt = (DWORD)wx * wy;
                    WORD c = srow[min(tx, sw - 1)];

                    wall += wt;

                    if (keyed && c == key)
                        continue;

                    int r, g, b;
                    unpack565(c, &r, &g, &b);
                    wr += r * wt;
                    wg += g * wt;
                    wb += b * wt;
                    wsum += wt;
                }
            }

            if (!wsum || !wall)
                continue;

            int r = (int)((wr + wsum / 2) / wsum), g = (int)((wg + wsum / 2) / wsum), b = (int)((wb + wsum / 2) / wsum);

            /* soft key edge: blend by how much of the footprint is not transparent */
            if (wsum < wall)
            {
                if (wsum * 8 < wall)
                    continue;

                int a = (int)((ULONGLONG)wsum * 256 / wall);
                int dr, dg, db;
                unpack565(drow[px], &dr, &dg, &db);
                r = (r * a + dr * (256 - a) + 128) >> 8;
                g = (g * a + dg * (256 - a) + 128) >> 8;
                b = (b * a + db * (256 - a) + 128) >> 8;
            }

            drow[px] = (WORD)((r << 11) | (g << 5) | b);
        }
    }

    dbuf_unprepare(dst);
    dbuf_unprepare(self);
    return 1;
}

/* -------------------------------------------------------------------------
 * camera pans
 *
 * CViewPort's smooth pan (0xAEBC50) steps the camera with OmUtil's
 * MoveForAngle, which truncates cos * v and sin * v toward zero every tick:
 * diagonal pans move unevenly and drift toward the axes. Only that call is
 * redirected (projectiles keep their exact paths): the step is taken with
 * 1024x the speed for the precise direction and the sub-pixel remainder is
 * carried to the next tick.
 */

#define RVA_CAMERA_MOVE_CALL    0x5BD28     /* call [MoveForAngle] at 0xAEBD28 */

typedef void(__cdecl* MOVEFORANGLEPROC)(int* out, const int* from, float angle, float speed);
static MOVEFORANGLEPROC g_move_for_angle;

static void __cdecl fix_camera_move(int* out, const int* from, float angle, float speed)
{
    static int last_x, last_y;
    static double ax, ay;
    int hi[2] = { 0, 0 };

    /* the camera was placed by something else: start over */
    if (from[0] != last_x || from[1] != last_y)
        ax = ay = 0.0;

    g_move_for_angle(hi, from, angle, speed * 1024.0f);

    double ex = from[0] + ax + (hi[0] - from[0]) / 1024.0;
    double ey = from[1] + ay + (hi[1] - from[1]) / 1024.0;

    out[0] = (int)floor(ex + 0.5);
    out[1] = (int)floor(ey + 0.5);
    ax = ex - out[0];
    ay = ey - out[1];
    last_x = out[0];
    last_y = out[1];
}

static void fix_camera_init()
{
    BYTE* at = g_base + RVA_CAMERA_MOVE_CALL;
    HMODULE omutil = GetModuleHandleA("OmUtil.dll");
    void* fn = omutil ? (void*)GetProcAddress(omutil, "?MoveForAngle@@YAXPAVGPOINT@@PBV1@MM@Z") : NULL;

    if (!fn || at[0] != 0xFF || at[1] != 0x15 || **(void***)(at + 2) != fn)
        return;

    g_move_for_angle = (MOVEFORANGLEPROC)fn;

    DWORD old_protect;
    VirtualProtect(at, 6, PAGE_EXECUTE_READWRITE, &old_protect);
    at[0] = 0xE8;
    *(int*)(at + 1) = (int)((BYTE*)fix_camera_move - (at + 5));
    at[5] = 0x90;
    VirtualProtect(at, 6, old_protect, &old_protect);
    FlushInstructionCache(GetCurrentProcess(), at, 6);
}

/* -------------------------------------------------------------------------
 * multiplayer dialog animation
 *
 * UIWndEx_CreateDlg (called at start up) opens Res\MutliPlayer\cdk_moive.avi
 * in an animation control, which maps the whole 206 MB file for the rest of
 * the session although the dialog is only shown from the multiplayer menu.
 * That is a tenth of the 2 GB address space the game has. The file is now
 * closed right after the dialog is made and open only while it is shown.
 * The game shows it only when the multiplayer check says yes, which PoqHD's
 * answer (poqhd.c) never does: it is opened again only if that patch is not
 * made (another POQ.exe).
 */

#define MP_ANIM_FILE ".\\Res\\MutliPlayer\\cdk_moive.avi"

typedef BYTE(__cdecl* MPCREATEPROC)(HWND main);
typedef void(__cdecl* MPSHOWPROC)(BYTE show);

static MPCREATEPROC g_mp_create_orig;
static MPSHOWPROC g_mp_show_orig;
static HWND g_mp_anim;

static BOOL CALLBACK fix_mp_find_child(HWND hwnd, LPARAM lp)
{
    char cls[32];

    if (GetClassNameA(hwnd, cls, sizeof(cls)) && lstrcmpiA(cls, ANIMATE_CLASSA) == 0)
    {
        *(HWND*)lp = hwnd;
        return FALSE;
    }

    return TRUE;
}

static BOOL CALLBACK fix_mp_find(HWND hwnd, LPARAM lp)
{
    EnumChildWindows(hwnd, fix_mp_find_child, lp);
    return *(HWND*)lp == NULL;
}

static BYTE __cdecl fix_mp_create(HWND main)
{
    BYTE ok = g_mp_create_orig(main);

    g_mp_anim = NULL;
    EnumThreadWindows(GetCurrentThreadId(), fix_mp_find, (LPARAM)&g_mp_anim);

    if (g_mp_anim)
        SendMessageA(g_mp_anim, ACM_OPENA, 0, 0);

    poqhd_log("fix: multiplayer animation %s\n", g_mp_anim ? "closed (opened only while its dialog is shown)" : "not found");
    return ok;
}

static void __cdecl fix_mp_show(BYTE show)
{
    if (show && g_mp_anim)
        SendMessageA(g_mp_anim, ACM_OPENA, 0, (LPARAM)MP_ANIM_FILE);

    g_mp_show_orig(show);

    if (!show && g_mp_anim)
        SendMessageA(g_mp_anim, ACM_OPENA, 0, 0);
}

static void fix_mp_init()
{
    HMODULE ui = GetModuleHandleA("UIWndEx.dll");

    if (!ui)
        return;

    g_mp_create_orig = (MPCREATEPROC)fix_import(g_base, (void*)GetProcAddress(ui, MAKEINTRESOURCEA(1)), (void*)fix_mp_create);
    g_mp_show_orig = (MPSHOWPROC)fix_import(g_base, (void*)GetProcAddress(ui, MAKEINTRESOURCEA(2)), (void*)fix_mp_show);

    /* both or neither */
    if (g_mp_create_orig && !g_mp_show_orig)
        fix_import(g_base, (void*)fix_mp_create, (void*)g_mp_create_orig);
}

/* -------------------------------------------------------------------------
 * setup
 */

void poqhd_fix_init()
{
    g_base = (BYTE*)GetModuleHandleA(NULL);

    g_weather_orig = (WEATHERPROC)fix_thunk(g_base, RVA_THUNK_WEATHER, RVA_WEATHER, (void*)fix_weather);
    g_fade_orig = (FADEPROC)fix_thunk(g_base, RVA_THUNK_FADE, RVA_FADE, (void*)fix_fade);

    HMODULE mfx = GetModuleHandleA("Mfx.dll");

    if (mfx)
    {
        g_play_orig = (SNDPLAYEXPROC)fix_import(g_base,
            (void*)GetProcAddress(mfx, "?Mfx_SND_PlayEx@@YAJKHKHW4ENUM_MFX_PLAYMODE@@HH@Z"), (void*)fix_snd_play);
        g_adjust_orig = (SNDADJUSTPROC)fix_import(g_base,
            (void*)GetProcAddress(mfx, "?Mfx_SND_Adjust@@YAJKKHKHH@Z"), (void*)fix_snd_adjust);
    }

    fix_camera_init();
    fix_mp_init();

    HMODULE gfx = poqhd_gfx_module();

    if (gfx)
        g_stretch_orig = (STRETCHPROC)fix_thunk((BYTE*)gfx, RVA_GFX_STRETCH_THUNK, RVA_GFX_STRETCH, (void*)fix_stretch);

    poqhd_log("fix: weather %s, fade %s, sound %s/%s, stretch %s, camera %s\n",
        g_weather_orig ? "ok" : "-", g_fade_orig ? "ok" : "-", g_play_orig ? "ok" : "-", g_adjust_orig ? "ok" : "-",
        g_stretch_orig ? "ok" : "-", g_move_for_angle ? "ok" : "-");
}
