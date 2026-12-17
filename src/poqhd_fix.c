/*
 * PoqHD fixes: places where the 2002 engine assumed an 800x600 screen or
 * took a shortcut that is no longer needed.
 *
 *  - weather: the rain/snow particle count is picked for 640/800/1024 wide
 *    screens; scaled by screen area so the density matches the original.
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

typedef int(__fastcall* WEATHERPROC)(BYTE* self, void* edx, int percent);

static BYTE* g_base;
static WEATHERPROC g_weather_orig;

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

    fix_camera_init();
    fix_mp_init();

    poqhd_log("fix: weather %s, camera %s\n", g_weather_orig ? "ok" : "-", g_move_for_angle ? "ok" : "-");
}
