#include "game/gbk.hpp"

#include "base/config.hpp"
#include "base/text.hpp"

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <string>

namespace gbk
{

namespace
{

UINT page(UINT code_page)
{
    return code_page == CP_ACP || code_page == CP_THREAD_ACP ? code_page_gbk : code_page;
}

/* n < 0: up to its end */
std::wstring wide(const char* text, int n = -1)
{
    if (!text)
        return {};

    return decode(n < 0 ? std::string_view(text) : std::string_view(text, n), code_page_gbk);
}

/* text given back in a buffer of n bytes, cut after the last character that fits; its length */
int give(std::wstring_view text, char* buffer, int n)
{
    if (!buffer || n <= 0)
        return 0;

    std::string s = encode(text, code_page_gbk);

    while (static_cast<int>(s.size()) >= n)
    {
        text.remove_suffix(text.size() > 1 && IS_LOW_SURROGATE(text.back()) ? 2 : 1);
        s = encode(text, code_page_gbk);
    }

    std::memcpy(buffer, s.c_str(), s.size() + 1);
    return static_cast<int>(s.size());
}

/* ---- the code page ---- */

int WINAPI multi_byte_to_wide_char(UINT cp, DWORD flags, LPCSTR s, int n, LPWSTR w, int wn)
{
    return MultiByteToWideChar(page(cp), flags, s, n, w, wn);
}

int WINAPI wide_char_to_multi_byte(UINT cp, DWORD flags, LPCWSTR w, int wn, LPSTR s, int n, LPCSTR other, BOOL* used)
{
    return WideCharToMultiByte(page(cp), flags, w, wn, s, n, other, used);
}

BOOL WINAPI is_dbcs_lead_byte(BYTE b)
{
    return IsDBCSLeadByteEx(code_page_gbk, b);
}

UINT WINAPI get_acp()
{
    return code_page_gbk;
}

BOOL WINAPI get_cp_info(UINT cp, CPINFO* info)
{
    return GetCPInfo(page(cp), info);
}

/* the C runtime's multibyte functions (_mbsinc and the like): the game's modules' runtime, not the one in this DLL */
using SetMultiByteCodePage = int __cdecl(int);

SetMultiByteCodePage* game_setmbcp()
{
    static auto* const function = reinterpret_cast<SetMultiByteCodePage*>(GetProcAddress(GetModuleHandleA("ucrtbase.dll"), "_setmbcp"));
    return function;
}

int __cdecl setmbcp(int cp)
{
    constexpr int ansi = -3, of_locale = -4;        /* _MB_CP_ANSI, _MB_CP_LOCALE */

    return game_setmbcp()(cp == ansi || cp == of_locale ? code_page_gbk : cp);
}

/* ---- windows and GDI ---- */

BOOL WINAPI set_window_text(HWND hwnd, LPCSTR text)
{
    return SetWindowTextW(hwnd, wide(text).c_str());
}

BOOL WINAPI set_dlg_item_text(HWND dialog, int id, LPCSTR text)
{
    return SetDlgItemTextW(dialog, id, wide(text).c_str());
}

int WINAPI get_window_text(HWND hwnd, LPSTR buffer, int n)
{
    std::wstring text(GetWindowTextLengthW(hwnd) + 1, 0);

    text.resize(GetWindowTextW(hwnd, text.data(), static_cast<int>(text.size())));
    return give(text, buffer, n);
}

HWND WINAPI create_window(DWORD extended, LPCSTR cls, LPCSTR title, DWORD style, int x, int y, int w, int h, HWND parent,
    HMENU menu, HINSTANCE instance, void* param)
{
    HWND hwnd = CreateWindowExA(extended, cls, title, style, x, y, w, h, parent, menu, instance, param);

    if (hwnd && title && !IS_INTRESOURCE(title) && std::ranges::any_of(std::string_view(title), [](unsigned char c) { return c >= 0x80; }))
        set_window_text(hwnd, title);

    return hwnd;
}

int WINAPI message_box(HWND hwnd, LPCSTR text, LPCSTR caption, UINT type)
{
    return MessageBoxW(hwnd, wide(text).c_str(), caption ? wide(caption).c_str() : nullptr, type);
}

int WINAPI load_string(HINSTANCE instance, UINT id, LPSTR buffer, int n)
{
    /* (size 0: a pointer to the string itself) */
    const wchar_t* text;
    const int length = LoadStringW(instance, id, reinterpret_cast<LPWSTR>(&text), 0);

    return length > 0 ? give({ text, static_cast<size_t>(length) }, buffer, n) : 0;
}

int WINAPI draw_text(HDC dc, LPCSTR text, int n, RECT* r, UINT format)
{
    /* the text is written back: by the original */
    if (format & DT_MODIFYSTRING)
        return DrawTextA(dc, text, n, r, format);

    const std::wstring w = wide(text, n);

    return DrawTextW(dc, w.data(), static_cast<int>(w.size()), r, format);
}

BOOL WINAPI text_out(HDC dc, int x, int y, LPCSTR text, int n)
{
    const std::wstring w = wide(text, n);

    return TextOutW(dc, x, y, w.data(), static_cast<int>(w.size()));
}

BOOL WINAPI ext_text_out(HDC dc, int x, int y, UINT options, const RECT* r, LPCSTR text, UINT n, const INT* advances)
{
    /* advances are per byte, not per character: to the original */
    if (advances || options & ETO_GLYPH_INDEX)
        return ExtTextOutA(dc, x, y, options, r, text, n, advances);

    const std::wstring w = wide(text, static_cast<int>(n));

    return ExtTextOutW(dc, x, y, options, r, w.data(), static_cast<UINT>(w.size()), nullptr);
}

BOOL WINAPI get_text_extent_point(HDC dc, LPCSTR text, int n, SIZE* size)
{
    const std::wstring w = wide(text, n);

    return GetTextExtentPoint32W(dc, w.data(), static_cast<int>(w.size()), size);
}

HFONT WINAPI create_font_indirect(const LOGFONTA* font)
{
    if (!font)
        return nullptr;

    LOGFONTW w = {};

    std::memcpy(&w, font, offsetof(LOGFONTA, lfFaceName));
    wide(font->lfFaceName).copy(w.lfFaceName, LF_FACESIZE - 1);
    return CreateFontIndirectW(&w);
}

HFONT WINAPI create_font(int h, int w, int escapement, int orientation, int weight, DWORD italic, DWORD underline, DWORD strike,
    DWORD charset, DWORD out_precision, DWORD clip_precision, DWORD quality, DWORD pitch, LPCSTR face)
{
    return CreateFontW(h, w, escapement, orientation, weight, italic, underline, strike, charset, out_precision, clip_precision,
        quality, pitch, face ? wide(face).c_str() : nullptr);
}

template <class F> void* address(F* function)
{
    return reinterpret_cast<void*>(function);
}

const hooks::Replacement all[] = {
    { "kernel32.dll", "MultiByteToWideChar", address(multi_byte_to_wide_char) },
    { "kernel32.dll", "WideCharToMultiByte", address(wide_char_to_multi_byte) },
    { "kernel32.dll", "IsDBCSLeadByte", address(is_dbcs_lead_byte) },
    { "kernel32.dll", "GetACP", address(get_acp) },
    { "kernel32.dll", "GetCPInfo", address(get_cp_info) },
    { "ucrtbase.dll", "_setmbcp", address(setmbcp) },
    { "user32.dll", "SetWindowTextA", address(set_window_text) },
    { "user32.dll", "SetDlgItemTextA", address(set_dlg_item_text) },
    { "user32.dll", "GetWindowTextA", address(get_window_text) },
    { "user32.dll", "CreateWindowExA", address(create_window) },
    { "user32.dll", "MessageBoxA", address(message_box) },
    { "user32.dll", "LoadStringA", address(load_string) },
    { "user32.dll", "DrawTextA", address(draw_text) },
    { "gdi32.dll", "TextOutA", address(text_out) },
    { "gdi32.dll", "ExtTextOutA", address(ext_text_out) },
    { "gdi32.dll", "GetTextExtentPoint32A", address(get_text_extent_point) },
    { "gdi32.dll", "CreateFontIndirectA", address(create_font_indirect) },
    { "gdi32.dll", "CreateFontA", address(create_font) },
};

}

std::span<const hooks::Replacement> replacements()
{
    const int mode = ini_int(L"gbk_text", 1);

    if (mode != 2 && (mode != 1 || GetACP() == code_page_gbk))
        return {};

    /* the runtime took the system's code page when it started */
    if (game_setmbcp())
        game_setmbcp()(code_page_gbk);

    return all;
}

}
