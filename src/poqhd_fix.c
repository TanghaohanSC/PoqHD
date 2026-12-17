/*
 * PoqHD fixes: places where the 2002 engine assumed an 800x600 screen or
 * took a shortcut that is no longer needed.
 *
 *  - weather: the rain/snow particle count is picked for 640/800/1024 wide
 *    screens; scaled by screen area so the density matches the original.
 *  - positional sound: audible distances were tuned for an 800 pixel wide
 *    view and scale with the view now; the hard DirectSound pan law (the far
 *    ear only, in decibels) is replaced by a constant power pan.
 *  - camera pans: the step is truncated every tick (uneven diagonals); the
 *    remainder is carried.
 *  - multiplayer: the activation check (a closed service) answers no at
 *    once; its unused 206 MB animation is not kept mapped.
 */
#include <windows.h>
#include <commctrl.h>
#include <math.h>
#include "core.h"
#include "poqhd.h"

/* Poq.exe (build 8087562) */
#define RVA_THUNK_WEATHER       0x3B4D
#define RVA_WEATHER             0x44BC0
#define RVA_SND_MIN_DIST        0x554978
#define RVA_SND_MAX_DIST        0x55497C
#define RVA_SND_PAN_RANGE       0x554B1C


typedef int(__fastcall* WEATHERPROC)(BYTE* self, void* edx, int percent);
typedef long(__cdecl* SNDPLAYEXPROC)(DWORD id, int a, DWORD vol, int pan, int mode, int b, int c);
typedef long(__cdecl* SNDADJUSTPROC)(DWORD id, DWORD vol, int pan, DWORD flags, int a, int b);

static BYTE* g_base;
static WEATHERPROC g_weather_orig;
static SNDPLAYEXPROC g_play_orig;
static SNDADJUSTPROC g_adjust_orig;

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

    /* call dword ptr [import] -> call fix_camera_move; nop */
    BYTE call[6] = { 0xE8, 0, 0, 0, 0, 0x90 };

    *(int*)(call + 1) = (int)((BYTE*)fix_camera_move - (at + 5));
    poqhd_patch(at, call, 6);
}

/* -------------------------------------------------------------------------
 * multiplayer
 *
 * The multiplayer button asks the publisher's server whether multiplayer is
 * activated for this machine (UIWndEx.dll ordinal 7: an HTTP request with the
 * machine's MAC address, made on the window's thread). The multiplayer
 * service is closed: the answer was always "no", after many seconds in which
 * the window stopped answering. It is now "no" at once, and nothing is sent;
 * the game shows its own "not open yet" message as before.
 *
 * UIWndEx_CreateDlg (ordinal 1, called at start up) opens
 * Res\MutliPlayer\cdk_moive.avi in an animation control of the multiplayer
 * dialog, which maps the whole 206 MB file for the rest of the session, in
 * the game's 32 bit address space. The dialog is shown only when
 * the check says yes, which it no longer does: the file is closed right after
 * the dialog is made.
 */

typedef BYTE(__cdecl* MPCREATEPROC)(HWND main);

static MPCREATEPROC g_mp_create_orig;

static char __cdecl fix_mp_check()
{
    poqhd_log("multiplayer: closed (the publisher's service is gone), not asked\n");
    return 0;
}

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
    HWND anim = NULL;

    EnumThreadWindows(GetCurrentThreadId(), fix_mp_find, (LPARAM)&anim);

    if (anim)
        SendMessageA(anim, ACM_OPENA, 0, 0);

    poqhd_log("fix: multiplayer animation %s\n", anim ? "closed" : "not found");
    return ok;
}

static void fix_mp_init()
{
    if (!poqhd_patch_import((HMODULE)g_base, "UIWndEx.dll", MAKEINTRESOURCEA(7), (void*)fix_mp_check))
    {
        poqhd_log("multiplayer: import not found, check left as it was\n");
        return;
    }

    g_mp_create_orig = (MPCREATEPROC)poqhd_patch_import((HMODULE)g_base, "UIWndEx.dll", MAKEINTRESOURCEA(1), (void*)fix_mp_create);
}

/* -------------------------------------------------------------------------
 * setup
 */

void poqhd_fix_init()
{
    g_base = (BYTE*)GetModuleHandleA(NULL);

    g_weather_orig = (WEATHERPROC)poqhd_patch_thunk(g_base, RVA_THUNK_WEATHER, RVA_WEATHER, (void*)fix_weather);
    g_play_orig = (SNDPLAYEXPROC)poqhd_patch_import((HMODULE)g_base, "Mfx.dll",
        "?Mfx_SND_PlayEx@@YAJKHKHW4ENUM_MFX_PLAYMODE@@HH@Z", (void*)fix_snd_play);
    g_adjust_orig = (SNDADJUSTPROC)poqhd_patch_import((HMODULE)g_base, "Mfx.dll", "?Mfx_SND_Adjust@@YAJKKHKHH@Z", (void*)fix_snd_adjust);

    fix_camera_init();
    fix_mp_init();

    poqhd_log("fix: weather %s, sound %s/%s, camera %s\n", g_weather_orig ? "ok" : "-", g_play_orig ? "ok" : "-",
        g_adjust_orig ? "ok" : "-", g_move_for_angle ? "ok" : "-");
}
