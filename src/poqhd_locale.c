/*
 * PoqHD: the game's text is GBK (code page 936) and its modules convert it
 * with the system's ANSI code page: the engine turns strings into Unicode for
 * its bitmap font with MultiByteToWideChar(CP_ACP), splits them with
 * IsDBCSLeadByte and the CRT's multibyte functions, and passes them to the
 * ANSI window and GDI functions. On a Windows whose language for non-Unicode
 * programs is not Chinese (Simplified) all of that turns into garbage.
 *
 * These replacements are put into the game's modules' imports instead (core.c,
 * with its own replacements) and do the same with code page 936, so the game does not depend on
 * the system language. They are only installed when the ANSI code page is not
 * 936 already (gbk_text=2 installs them anyway, for testing).
 *
 * Not covered: Chinese typed through an IME arrives as WM_CHAR in the system
 * code page (the game hardly takes text input).
 */
#include <windows.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include "core.h"
#include "poqhd.h"

#define GBK 936

static UINT fix_cp(UINT cp)
{
    return cp == CP_ACP || cp == CP_THREAD_ACP ? GBK : cp;
}

/* GBK -> UTF-16; n < 0: zero terminated. Small strings use the caller's buffer. */
static WCHAR* to_wide(const char* s, int n, WCHAR* buf, int buf_len, int* out_len)
{
    if (!s)
    {
        *out_len = 0;
        return NULL;
    }

    int len = MultiByteToWideChar(GBK, 0, s, n, NULL, 0);
    WCHAR* w = len <= buf_len ? buf : malloc(len * sizeof(WCHAR));

    /* nothing (or no memory): an empty string */
    if (len <= 0 || !w)
    {
        buf[0] = 0;
        *out_len = 0;
        return buf;
    }

    MultiByteToWideChar(GBK, 0, s, n, w, len);
    *out_len = n < 0 ? len - 1 : len;
    return w;
}

static void free_wide(WCHAR* w, WCHAR* buf)
{
    if (w != buf)
        free(w);
}

/* UTF-16 -> GBK into s of n bytes, zero terminated: cut after the last character that fits; its length */
static int to_gbk(const WCHAR* w, int wn, char* s, int n)
{
    int len = 0;

    if (n <= 0)
        return 0;

    /* n - 1 = 0 would ask for the size instead */
    while (n > 1 && wn > 0 && !(len = WideCharToMultiByte(GBK, 0, w, wn, s, n - 1, NULL, NULL)))
        wn -= wn > 1 && IS_LOW_SURROGATE(w[wn - 1]) ? 2 : 1;

    s[len] = 0;
    return len;
}

/* --- kernel32 ----------------------------------------------------------------- */

static int WINAPI loc_MultiByteToWideChar(UINT cp, DWORD flags, LPCCH s, int n, LPWSTR w, int wn)
{
    return MultiByteToWideChar(fix_cp(cp), flags, s, n, w, wn);
}

static int WINAPI loc_WideCharToMultiByte(UINT cp, DWORD flags, LPCWCH w, int wn, LPSTR s, int n, LPCCH def, LPBOOL used)
{
    return WideCharToMultiByte(fix_cp(cp), flags, w, wn, s, n, def, used);
}

static BOOL WINAPI loc_IsDBCSLeadByte(BYTE b)
{
    return IsDBCSLeadByteEx(GBK, b);
}

static UINT WINAPI loc_GetACP(void)
{
    return GBK;
}

static BOOL WINAPI loc_GetCPInfo(UINT cp, LPCPINFO info)
{
    return GetCPInfo(fix_cp(cp), info);
}

/* --- CRT: the multibyte code page (_mbsinc and friends) ------------------------- */

typedef int(__cdecl* SETMBCPPROC)(int);
static SETMBCPPROC g_setmbcp;

#define MB_CP_SBCS 0
#define MB_CP_OEM (-2)
#define MB_CP_ANSI (-3)
#define MB_CP_LOCALE (-4)

static int __cdecl loc_setmbcp(int cp)
{
    return g_setmbcp ? g_setmbcp(cp == MB_CP_ANSI || cp == MB_CP_LOCALE ? GBK : cp) : -1;
}

/* --- user32 / gdi32: ANSI text goes out as Unicode ------------------------------ */

static BOOL WINAPI loc_SetWindowTextA(HWND hwnd, LPCSTR s)
{
    WCHAR buf[256];
    int len;
    WCHAR* w = to_wide(s, -1, buf, 256, &len);
    BOOL ok = SetWindowTextW(hwnd, w);
    free_wide(w, buf);
    return ok;
}

static BOOL WINAPI loc_SetDlgItemTextA(HWND dlg, int id, LPCSTR s)
{
    WCHAR buf[256];
    int len;
    WCHAR* w = to_wide(s, -1, buf, 256, &len);
    BOOL ok = SetDlgItemTextW(dlg, id, w);
    free_wide(w, buf);
    return ok;
}

static int WINAPI loc_GetWindowTextA(HWND hwnd, LPSTR s, int n)
{
    if (!s || n <= 0)
        return 0;

    WCHAR buf[512];

    return to_gbk(buf, GetWindowTextW(hwnd, buf, 512), s, n);
}

static HWND WINAPI loc_CreateWindowExA(DWORD ex, LPCSTR cls, LPCSTR name, DWORD style, int x, int y, int w, int h,
    HWND parent, HMENU menu, HINSTANCE inst, LPVOID param)
{
    HWND hwnd = CreateWindowExA(ex, cls, name, style, x, y, w, h, parent, menu, inst, param);

    /* the title through GBK (the window itself stays as created) */
    if (hwnd && name && !IS_INTRESOURCE(name))
    {
        BOOL ascii = TRUE;

        for (const BYTE* p = (const BYTE*)name; *p; p++)
            ascii &= *p < 0x80;

        if (!ascii)
            loc_SetWindowTextA(hwnd, name);
    }

    return hwnd;
}

static int WINAPI loc_MessageBoxA(HWND hwnd, LPCSTR text, LPCSTR caption, UINT type)
{
    WCHAR b1[512], b2[128];
    int l1, l2;
    WCHAR* wt = to_wide(text, -1, b1, 512, &l1);
    WCHAR* wc = to_wide(caption, -1, b2, 128, &l2);
    int r = MessageBoxW(hwnd, wt, wc, type);
    free_wide(wt, b1);
    free_wide(wc, b2);
    return r;
}

static int WINAPI loc_LoadStringA(HINSTANCE inst, UINT id, LPSTR s, int n)
{
    if (!s || n <= 0)
        return LoadStringA(inst, id, s, n);

    WCHAR buf[1024];

    return to_gbk(buf, LoadStringW(inst, id, buf, 1024), s, n);
}

static int WINAPI loc_DrawTextA(HDC dc, LPCSTR s, int n, LPRECT rc, UINT fmt)
{
    /* the string is written back with DT_MODIFYSTRING: leave that to the original */
    if (fmt & DT_MODIFYSTRING)
        return DrawTextA(dc, s, n, rc, fmt);

    WCHAR buf[512];
    int len;
    WCHAR* w = to_wide(s, n, buf, 512, &len);
    int r = DrawTextW(dc, w, len, rc, fmt);
    free_wide(w, buf);
    return r;
}

static BOOL WINAPI loc_TextOutA(HDC dc, int x, int y, LPCSTR s, int n)
{
    WCHAR buf[512];
    int len;
    WCHAR* w = to_wide(s, n, buf, 512, &len);
    BOOL ok = TextOutW(dc, x, y, w, len);
    free_wide(w, buf);
    return ok;
}

static BOOL WINAPI loc_ExtTextOutA(HDC dc, int x, int y, UINT opt, const RECT* rc, LPCSTR s, UINT n, const INT* dx)
{
    /* per byte advances do not map onto characters: leave those to the original */
    if (dx || (opt & ETO_GLYPH_INDEX))
        return ExtTextOutA(dc, x, y, opt, rc, s, n, dx);

    WCHAR buf[512];
    int len;
    WCHAR* w = to_wide(s, (int)n, buf, 512, &len);
    BOOL ok = ExtTextOutW(dc, x, y, opt, rc, w, len, NULL);
    free_wide(w, buf);
    return ok;
}

static BOOL WINAPI loc_GetTextExtentPoint32A(HDC dc, LPCSTR s, int n, LPSIZE size)
{
    WCHAR buf[512];
    int len;
    WCHAR* w = to_wide(s, n, buf, 512, &len);
    BOOL ok = GetTextExtentPoint32W(dc, w, len, size);
    free_wide(w, buf);
    return ok;
}

static void face_name(const char* a, WCHAR* w)
{
    MultiByteToWideChar(GBK, 0, a, -1, w, LF_FACESIZE);
    w[LF_FACESIZE - 1] = 0;
}

static HFONT WINAPI loc_CreateFontIndirectA(const LOGFONTA* lf)
{
    if (!lf)
        return CreateFontIndirectA(lf);

    LOGFONTW w;
    memcpy(&w, lf, offsetof(LOGFONTA, lfFaceName));
    face_name(lf->lfFaceName, w.lfFaceName);
    return CreateFontIndirectW(&w);
}

static HFONT WINAPI loc_CreateFontA(int h, int w, int esc, int orient, int weight, DWORD italic, DWORD underline,
    DWORD strike, DWORD charset, DWORD out_prec, DWORD clip_prec, DWORD quality, DWORD pitch, LPCSTR face)
{
    WCHAR wface[LF_FACESIZE] = { 0 };

    if (face)
        face_name(face, wface);

    return CreateFontW(h, w, esc, orient, weight, italic, underline, strike, charset, out_prec, clip_prec, quality,
        pitch, face ? wface : NULL);
}

/* --- setup ----------------------------------------------------------------------- */

static int g_active = -1;

/* whether the replacements are used: the ANSI code page is not GBK (or gbk_text=2) */
BOOL poqhd_locale_active()
{
    if (g_active < 0)
    {
        int mode = GetPrivateProfileIntA("PoqHD", "gbk_text", 1, g_config.ini_path);
        g_active = mode == 2 || (mode == 1 && GetACP() != GBK);

        if (g_active)
        {
            /* the CRT already picked its multibyte code page from the system */
            HMODULE ucrt = GetModuleHandleA("ucrtbase.dll");
            g_setmbcp = ucrt ? (SETMBCPPROC)GetProcAddress(ucrt, "_setmbcp") : NULL;

            if (g_setmbcp)
                g_setmbcp(GBK);
        }
    }

    return g_active;
}

const POQHD_LOCALE_HOOK g_locale_hooks[] =
{
    { "kernel32.dll", "MultiByteToWideChar", (void*)loc_MultiByteToWideChar },
    { "kernel32.dll", "WideCharToMultiByte", (void*)loc_WideCharToMultiByte },
    { "kernel32.dll", "IsDBCSLeadByte", (void*)loc_IsDBCSLeadByte },
    { "kernel32.dll", "GetACP", (void*)loc_GetACP },
    { "kernel32.dll", "GetCPInfo", (void*)loc_GetCPInfo },
    { "ucrtbase.dll", "_setmbcp", (void*)loc_setmbcp },
    { "user32.dll", "SetWindowTextA", (void*)loc_SetWindowTextA },
    { "user32.dll", "SetDlgItemTextA", (void*)loc_SetDlgItemTextA },
    { "user32.dll", "GetWindowTextA", (void*)loc_GetWindowTextA },
    { "user32.dll", "CreateWindowExA", (void*)loc_CreateWindowExA },
    { "user32.dll", "MessageBoxA", (void*)loc_MessageBoxA },
    { "user32.dll", "LoadStringA", (void*)loc_LoadStringA },
    { "user32.dll", "DrawTextA", (void*)loc_DrawTextA },
    { "gdi32.dll", "TextOutA", (void*)loc_TextOutA },
    { "gdi32.dll", "ExtTextOutA", (void*)loc_ExtTextOutA },
    { "gdi32.dll", "GetTextExtentPoint32A", (void*)loc_GetTextExtentPoint32A },
    { "gdi32.dll", "CreateFontIndirectA", (void*)loc_CreateFontIndirectA },
    { "gdi32.dll", "CreateFontA", (void*)loc_CreateFontA },
    { NULL }
};
