/*
 * DirectDraw for the game, as far as it uses it: Gfx3D's CDD, over
 * DirectDrawCreate and IDirectDraw7 (found in its code, and measured over the
 * menus, loading and play). What it never calls is not made up: it answers
 * DDERR_UNSUPPORTED, and is logged.
 *
 * Surfaces are in system memory. Each copy and fill between them is followed
 * on the GPU (src/draw); it is carried out in the surfaces too, as DirectDraw
 * does it, only where the game draws (game_draws), the reference the
 * development build's check compares with. The primary only presents: a copy
 * to it is the game's frame, shown from its source's GPU buffer.
 */
#include <initguid.h>

#include "ddraw/surface.hpp"

#include "base/com.hpp"
#include "base/log.hpp"
#include "draw/draw.hpp"
#include "game/game.hpp"
#include "game/resolution.hpp"
#include "window/window.hpp"

#include <ddraw.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <new>
#include <set>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace ddraw
{

namespace
{

/* logged once for each */
HRESULT unsupported(std::string_view what)
{
    static std::set<std::string_view> told;

    if (told.insert(what).second)
        log_line("ddraw: {} is not supported", what);

    return DDERR_UNSUPPORTED;
}

/* the COM object's part: an interface with its identifiers, and its references */
template <class Interface, const GUID&... Ids> class Object : public Interface
{
public:
    STDMETHODIMP QueryInterface(REFIID id, void** out) override
    {
        if (!out)
            return E_POINTER;

        if (id != IID_IUnknown && ((id != Ids) && ...))
        {
            *out = nullptr;
            return E_NOINTERFACE;
        }

        AddRef();
        *out = static_cast<Interface*>(this);
        return S_OK;
    }

    STDMETHODIMP_(ULONG) AddRef() override { return ++m_references; }

    STDMETHODIMP_(ULONG) Release() override
    {
        const ULONG left = --m_references;

        if (!left)
            delete this;

        return left;
    }

protected:
    virtual ~Object() = default;

private:
    std::atomic<ULONG> m_references = 1;
};

/* ---- the clipper: only its window is kept ---- */

class Clipper final : public Object<IDirectDrawClipper, IID_IDirectDrawClipper>
{
public:
    STDMETHODIMP GetClipList(RECT*, RGNDATA*, DWORD*) override { return unsupported("Clipper::GetClipList"); }

    STDMETHODIMP GetHWnd(HWND* out) override
    {
        *out = m_hwnd;
        return DD_OK;
    }

    STDMETHODIMP Initialize(IDirectDraw*, DWORD) override { return DDERR_ALREADYINITIALIZED; }
    STDMETHODIMP IsClipListChanged(BOOL*) override { return unsupported("Clipper::IsClipListChanged"); }
    STDMETHODIMP SetClipList(RGNDATA*, DWORD) override { return unsupported("Clipper::SetClipList"); }

    STDMETHODIMP SetHWnd(DWORD, HWND hwnd) override
    {
        m_hwnd = hwnd;
        return DD_OK;
    }

private:
    HWND m_hwnd = nullptr;
};

/* ---- surfaces ---- */

DDPIXELFORMAT pixel_format(int depth)
{
    DDPIXELFORMAT f = { .dwSize = sizeof(f), .dwFlags = DDPF_RGB };

    f.dwRGBBitCount = depth;
    f.dwRBitMask = depth == 16 ? 0xF800 : 0xFF0000;
    f.dwGBitMask = depth == 16 ? 0x07E0 : 0x00FF00;
    f.dwBBitMask = depth == 16 ? 0x001F : 0x0000FF;
    return f;
}

class SurfaceObject;

/* the surfaces there are, by the interface pointer the game has (game thread) */
std::unordered_map<const void*, SurfaceObject*> g_surfaces;

class SurfaceObject final : public Object<IDirectDrawSurface7, IID_IDirectDrawSurface7>, public Surface
{
public:
    SurfaceObject(Size size, int bits, DWORD caps, wil::unique_virtualalloc_ptr<BYTE> memory, int row)
        : Surface{ memory.get(), row, size.w, size.h, bits, 0 }, m_memory(std::move(memory)), m_caps(caps)
    {
        g_surfaces[static_cast<IDirectDrawSurface7*>(this)] = this;

        if (!primary())
            draw::surface_made(*this);
    }

    ~SurfaceObject() override
    {
        draw::surface_gone(*this);
        g_surfaces.erase(static_cast<IDirectDrawSurface7*>(this));
    }

    bool primary() const { return m_caps & DDSCAPS_PRIMARYSURFACE; }

    /* ---- what the game calls ---- */

    STDMETHODIMP Blt(RECT* to, IDirectDrawSurface7* source, RECT* from, DWORD flags, DDBLTFX* effects) override;
    STDMETHODIMP BltFast(DWORD x, DWORD y, IDirectDrawSurface7* source, RECT* from, DWORD flags) override;

    STDMETHODIMP Lock(RECT* r, DDSURFACEDESC2* desc, DWORD flags, HANDLE) override
    {

        const HRESULT hr = GetSurfaceDesc(desc);

        if (hr == DD_OK && r)
            desc->lpSurface = pixels + r->top * pitch + r->left * (depth / 8);

        return hr;
    }

    STDMETHODIMP Unlock(RECT*) override { return DD_OK; }

    STDMETHODIMP GetSurfaceDesc(DDSURFACEDESC2* desc) override
    {
        if (!desc)
            return DDERR_INVALIDPARAMS;

        *desc = { .dwSize = sizeof(*desc), .dwFlags = DDSD_CAPS | DDSD_WIDTH | DDSD_HEIGHT | DDSD_PITCH | DDSD_PIXELFORMAT | DDSD_LPSURFACE };
        desc->dwWidth = w;
        desc->dwHeight = h;
        desc->lPitch = pitch;
        desc->lpSurface = pixels;
        desc->ddsCaps.dwCaps = m_caps;
        desc->ddpfPixelFormat = pixel_format(depth);

        if (m_keyed)
        {
            desc->dwFlags |= DDSD_CKSRCBLT;
            desc->ddckCKSrcBlt = { m_key, m_key };
        }

        return DD_OK;
    }

    STDMETHODIMP GetPixelFormat(DDPIXELFORMAT* format) override
    {
        *format = pixel_format(depth);
        return DD_OK;
    }

    STDMETHODIMP SetColorKey(DWORD flags, DDCOLORKEY* key) override
    {
        if (flags & DDCKEY_SRCBLT)
        {
            m_keyed = key != nullptr;
            m_key = key ? key->dwColorSpaceLowValue : 0;
        }

        return DD_OK;
    }

    STDMETHODIMP SetClipper(IDirectDrawClipper* clipper) override
    {
        m_clipper = clipper;
        return DD_OK;
    }

    STDMETHODIMP GetCaps(DDSCAPS2* caps) override
    {
        *caps = { m_caps };
        return DD_OK;
    }

    STDMETHODIMP IsLost() override { return DD_OK; }
    STDMETHODIMP Restore() override { return DD_OK; }
    STDMETHODIMP GetBltStatus(DWORD) override { return DD_OK; }
    STDMETHODIMP GetFlipStatus(DWORD) override { return DD_OK; }

    /* GDI on a surface: the game's own screenshot (ours takes its place) and a debug overlay, neither reached */
    STDMETHODIMP GetDC(HDC*) override { return unsupported("Surface::GetDC"); }
    STDMETHODIMP ReleaseDC(HDC) override { return unsupported("Surface::ReleaseDC"); }

    /* ---- what it does not ---- */

    STDMETHODIMP AddAttachedSurface(IDirectDrawSurface7*) override { return unsupported("Surface::AddAttachedSurface"); }
    STDMETHODIMP AddOverlayDirtyRect(RECT*) override { return unsupported("Surface::AddOverlayDirtyRect"); }
    STDMETHODIMP BltBatch(DDBLTBATCH*, DWORD, DWORD) override { return unsupported("Surface::BltBatch"); }
    STDMETHODIMP DeleteAttachedSurface(DWORD, IDirectDrawSurface7*) override { return unsupported("Surface::DeleteAttachedSurface"); }
    STDMETHODIMP EnumAttachedSurfaces(void*, LPDDENUMSURFACESCALLBACK7) override { return unsupported("Surface::EnumAttachedSurfaces"); }
    STDMETHODIMP EnumOverlayZOrders(DWORD, void*, LPDDENUMSURFACESCALLBACK7) override { return unsupported("Surface::EnumOverlayZOrders"); }
    STDMETHODIMP Flip(IDirectDrawSurface7*, DWORD) override { return unsupported("Surface::Flip"); }
    STDMETHODIMP GetAttachedSurface(DDSCAPS2*, IDirectDrawSurface7**) override { return unsupported("Surface::GetAttachedSurface"); }
    STDMETHODIMP GetClipper(IDirectDrawClipper**) override { return unsupported("Surface::GetClipper"); }
    STDMETHODIMP GetColorKey(DWORD, DDCOLORKEY*) override { return unsupported("Surface::GetColorKey"); }
    STDMETHODIMP GetOverlayPosition(LONG*, LONG*) override { return unsupported("Surface::GetOverlayPosition"); }
    STDMETHODIMP GetPalette(IDirectDrawPalette**) override { return unsupported("Surface::GetPalette"); }
    STDMETHODIMP Initialize(IDirectDraw*, DDSURFACEDESC2*) override { return DDERR_ALREADYINITIALIZED; }
    STDMETHODIMP SetOverlayPosition(LONG, LONG) override { return unsupported("Surface::SetOverlayPosition"); }
    STDMETHODIMP SetPalette(IDirectDrawPalette*) override { return unsupported("Surface::SetPalette"); }
    STDMETHODIMP UpdateOverlay(RECT*, IDirectDrawSurface7*, RECT*, DWORD, DDOVERLAYFX*) override { return unsupported("Surface::UpdateOverlay"); }
    STDMETHODIMP UpdateOverlayDisplay(DWORD) override { return unsupported("Surface::UpdateOverlayDisplay"); }
    STDMETHODIMP UpdateOverlayZOrder(DWORD, IDirectDrawSurface7*) override { return unsupported("Surface::UpdateOverlayZOrder"); }
    STDMETHODIMP GetDDInterface(void**) override { return unsupported("Surface::GetDDInterface"); }
    STDMETHODIMP PageLock(DWORD) override { return unsupported("Surface::PageLock"); }
    STDMETHODIMP PageUnlock(DWORD) override { return unsupported("Surface::PageUnlock"); }
    STDMETHODIMP SetSurfaceDesc(DDSURFACEDESC2*, DWORD) override { return unsupported("Surface::SetSurfaceDesc"); }
    STDMETHODIMP SetPrivateData(REFGUID, void*, DWORD, DWORD) override { return unsupported("Surface::SetPrivateData"); }
    STDMETHODIMP GetPrivateData(REFGUID, void*, DWORD*) override { return unsupported("Surface::GetPrivateData"); }
    STDMETHODIMP FreePrivateData(REFGUID) override { return unsupported("Surface::FreePrivateData"); }
    STDMETHODIMP GetUniquenessValue(DWORD*) override { return unsupported("Surface::GetUniquenessValue"); }
    STDMETHODIMP ChangeUniquenessValue() override { return unsupported("Surface::ChangeUniquenessValue"); }
    STDMETHODIMP SetPriority(DWORD) override { return unsupported("Surface::SetPriority"); }
    STDMETHODIMP GetPriority(DWORD*) override { return unsupported("Surface::GetPriority"); }
    STDMETHODIMP SetLOD(DWORD) override { return unsupported("Surface::SetLOD"); }
    STDMETHODIMP GetLOD(DWORD*) override { return unsupported("Surface::GetLOD"); }

private:
    RECT all() const { return { 0, 0, w, h }; }

    /* source's from copied to to, keyed: but its pixels of the colour key */
    void copy(const RECT& to, SurfaceObject& source, const RECT& from, bool keyed, DWORD key);

    wil::unique_virtualalloc_ptr<BYTE> m_memory;
    DWORD m_caps;
    bool m_keyed = false;
    DWORD m_key = 0;
    com_ptr<IDirectDrawClipper> m_clipper;
};

SurfaceObject* object_of(const void* com)
{
    const auto it = g_surfaces.find(com);

    return it == g_surfaces.end() ? nullptr : it->second;
}

/* ---- copies and fills ---- */

Size size_of(const RECT& r)
{
    return { r.right - r.left, r.bottom - r.top };
}

/*
 * from of a surface, to of another: both cut to their surfaces (of one size:
 * one along with the other; a stretched copy is cut as it is drawn). false:
 * nothing is left.
 */
bool clip(const Surface& target, RECT& to, const Surface& source, RECT& from)
{
    const Size size = size_of(to);

    if (size.w <= 0 || size.h <= 0 || from.right <= from.left || from.bottom <= from.top)
        return false;

    if (size != size_of(from))
        return to.left < target.w && to.top < target.h && to.right > 0 && to.bottom > 0;

    const LONG left = std::max({ 0l, -from.left, -to.left }), top = std::max({ 0l, -from.top, -to.top });
    const LONG right = std::min({ source.w - from.left, target.w - to.left, LONG(size.w) });
    const LONG bottom = std::min({ source.h - from.top, target.h - to.top, LONG(size.h) });

    if (right <= left || bottom <= top)
        return false;

    from = { from.left + left, from.top + top, from.left + right, from.top + bottom };
    to = { to.left + left, to.top + top, to.left + right, to.top + bottom };
    return true;
}

#ifdef POQHD_DEV
WORD* pixel(const Surface& s, int x, int y)
{
    return reinterpret_cast<WORD*>(s.pixels + y * s.pitch) + x;
}

void game_fill(const Surface& target, const RECT& r, WORD colour)
{
    for (int y = r.top; y < r.bottom; y++)
        std::fill_n(pixel(target, r.left, y), r.right - r.left, colour);
}

/* stretched by nearest pixels, as DirectDraw's emulation; from a copy of the source: the game zooms its back buffer onto itself */
void game_copy(const Surface& target, const RECT& to, const Surface& source, const RECT& from, bool keyed, WORD key)
{
    const std::vector<BYTE> before(source.pixels, source.pixels + source.pitch * source.h);
    const Size t = size_of(to), f = size_of(from);

    for (int y = std::max(to.top, 0l); y < std::min<int>(to.bottom, target.h); y++)
    {
        const int sy = from.top + static_cast<int>(static_cast<LONGLONG>(y - to.top) * f.h / t.h);

        if (sy < 0 || sy >= source.h)
            continue;

        const auto* row = reinterpret_cast<const WORD*>(before.data() + sy * source.pitch);

        for (int x = std::max(to.left, 0l); x < std::min<int>(to.right, target.w); x++)
        {
            const int sx = from.left + static_cast<int>(static_cast<LONGLONG>(x - to.left) * f.w / t.w);

            if (sx >= 0 && sx < source.w && (!keyed || row[sx] != key))
                *pixel(target, x, y) = row[sx];
        }
    }
}
#endif

void SurfaceObject::copy(const RECT& target_rect, SurfaceObject& source, const RECT& source_rect, bool keyed, DWORD key)
{
    RECT to = target_rect, from = source_rect;

    if (primary())
    {
        static bool told;

        if (const RECT screen = all(); !told && (keyed || !EqualRect(&to, &screen)))
        {
            told = true;
            log_line("ddraw: a copy to the primary that is not the whole frame ({},{} {}x{}{}), shown as the frame", to.left, to.top,
                size_of(to).w, size_of(to).h, keyed ? ", keyed" : "");
        }

        draw::frame(source, from);
        return;
    }

    if (!clip(*this, to, source, from))
        return;

#ifdef POQHD_DEV
    game_copy(*this, to, source, from, keyed, static_cast<WORD>(key));
#endif
    draw::copy(*this, to, source, from, keyed);
}

STDMETHODIMP SurfaceObject::Blt(RECT* to, IDirectDrawSurface7* com, RECT* from, DWORD flags, DDBLTFX* effects)
{
    const RECT target = to ? *to : all();

    if (flags & (DDBLT_COLORFILL | DDBLT_KEYSRCOVERRIDE) && !effects)
        return DDERR_INVALIDPARAMS;

    if (flags & DDBLT_COLORFILL)
    {
        const RECT screen = all();

        if (RECT r; !primary() && IntersectRect(&r, &screen, &target))
        {
#ifdef POQHD_DEV
            game_fill(*this, r, static_cast<WORD>(effects->dwFillColor));
#endif
            draw::fill(*this, r, static_cast<WORD>(effects->dwFillColor));
        }

        return DD_OK;
    }

    SurfaceObject* source = object_of(com);

    if (!source)
        return DDERR_INVALIDPARAMS;

    const RECT r = from ? *from : source->all();

    if (flags & DDBLT_KEYSRCOVERRIDE)
        copy(target, *source, r, true, effects->ddckSrcColorkey.dwColorSpaceLowValue);
    else
        copy(target, *source, r, flags & DDBLT_KEYSRC && source->m_keyed, source->m_key);

    return DD_OK;
}

STDMETHODIMP SurfaceObject::BltFast(DWORD x, DWORD y, IDirectDrawSurface7* com, RECT* from, DWORD flags)
{
    SurfaceObject* source = object_of(com);

    if (!source)
        return DDERR_INVALIDPARAMS;

    const RECT r = from ? *from : source->all();
    const Size size = size_of(r);
    const Place place = { static_cast<int>(x), static_cast<int>(y), size.w, size.h };
    copy({ place.x, place.y, place.x + size.w, place.y + size.h }, *source, r, flags & DDBLTFAST_SRCCOLORKEY && source->m_keyed, source->m_key);
    return DD_OK;
}

/* ---- DirectDraw itself ---- */

class DirectDraw7 final : public Object<IDirectDraw7, IID_IDirectDraw7>
{
public:
    /* ---- what the game calls ---- */

    STDMETHODIMP SetCooperativeLevel(HWND hwnd, DWORD flags) override
    {
        log_line("ddraw: SetCooperativeLevel({}, {:08X})", static_cast<void*>(hwnd), flags);
        window::attach(hwnd, flags & DDSCL_EXCLUSIVE);
        return DD_OK;
    }

    STDMETHODIMP SetDisplayMode(DWORD w, DWORD h, DWORD depth, DWORD, DWORD) override
    {
        const Size size = { static_cast<int>(w), static_cast<int>(h) };

        log_line("ddraw: SetDisplayMode({}, {}, {})", w, h, depth);

        if (depth != 16 && depth != 32)
            return DDERR_INVALIDMODE;

        resolution::mode_set(size);
        window::set_mode(size, static_cast<int>(depth));
        return DD_OK;
    }

    STDMETHODIMP RestoreDisplayMode() override { return DD_OK; }

    STDMETHODIMP CreateSurface(DDSURFACEDESC2* desc, IDirectDrawSurface7** out, IUnknown*) override
    {
        if (!desc || !out)
            return DDERR_INVALIDPARAMS;

        *out = nullptr;

        DWORD caps = desc->dwFlags & DDSD_CAPS ? desc->ddsCaps.dwCaps : DDSCAPS_OFFSCREENPLAIN;
        const bool primary = caps & DDSCAPS_PRIMARYSURFACE;
        const Size size = primary ? screen() : Size{ static_cast<int>(desc->dwWidth), static_cast<int>(desc->dwHeight) };
        const int depth = !primary && desc->dwFlags & DDSD_PIXELFORMAT ? static_cast<int>(desc->ddpfPixelFormat.dwRGBBitCount) : screen_depth();

        if (primary)
            caps |= DDSCAPS_VISIBLE | DDSCAPS_FRONTBUFFER;

        if (!(caps & DDSCAPS_SYSTEMMEMORY))
            caps |= DDSCAPS_VIDEOMEMORY | DDSCAPS_LOCALVIDMEM;

        /* the game draws in 16 bits; the primary only presents */
        if (size.w <= 0 || size.h <= 0 || (!primary && depth != 16))
        {
            log_line("ddraw: a surface of {}x{}, {} bit, caps {:08X} is not supported", size.w, size.h, depth, caps);
            return DDERR_INVALIDPIXELFORMAT;
        }

        const int pitch = (size.w * depth / 8 + 15) & ~15;
        wil::unique_virtualalloc_ptr<BYTE> memory(
            static_cast<BYTE*>(VirtualAlloc(nullptr, static_cast<SIZE_T>(pitch) * size.h, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE)));

        if (!memory)
            return DDERR_OUTOFMEMORY;

        auto* surface = new SurfaceObject(size, depth, caps, std::move(memory), pitch);

        if (desc->dwFlags & DDSD_CKSRCBLT)
            surface->SetColorKey(DDCKEY_SRCBLT, &desc->ddckCKSrcBlt);

        dev_log("ddraw: surface {}x{}, {} bit, caps {:08X}", size.w, size.h, depth, caps);
        *out = surface;
        return DD_OK;
    }

    STDMETHODIMP CreateClipper(DWORD, IDirectDrawClipper** out, IUnknown*) override
    {
        if (!out)
            return DDERR_INVALIDPARAMS;

        *out = new Clipper();
        return DD_OK;
    }

    /* (the values the game was tested with, cnc-ddraw's) */
    STDMETHODIMP GetCaps(DDCAPS* driver, DDCAPS* emulation) override
    {
        if (driver)
        {
            *driver = { .dwSize = sizeof(*driver) };
            driver->dwCaps = DDCAPS_BLT | DDCAPS_PALETTE | DDCAPS_BLTCOLORFILL | DDCAPS_BLTSTRETCH | DDCAPS_CANCLIP | DDCAPS_CANBLTSYSMEM |
                DDCAPS_CANCLIPSTRETCHED | DDCAPS_COLORKEY;
            driver->dwCaps2 = DDCAPS2_NOPAGELOCKREQUIRED | DDCAPS2_WIDESURFACES;
            driver->dwCKeyCaps = DDCKEYCAPS_SRCBLT | DDCKEYCAPS_SRCBLTCLRSPACE;
            driver->dwFXCaps = DDFXCAPS_BLTMIRRORLEFTRIGHT | DDFXCAPS_BLTMIRRORUPDOWN;
            driver->dwPalCaps = DDPCAPS_8BIT | DDPCAPS_PRIMARYSURFACE;
            driver->dwVidMemTotal = 16 << 20;
            driver->dwVidMemFree = 16 << 20;
            driver->ddsCaps.dwCaps = DDSCAPS_BACKBUFFER | DDSCAPS_COMPLEX | DDSCAPS_FLIP | DDSCAPS_FRONTBUFFER | DDSCAPS_OFFSCREENPLAIN |
                DDSCAPS_PRIMARYSURFACE | DDSCAPS_VIDEOMEMORY | DDSCAPS_OWNDC | DDSCAPS_LOCALVIDMEM | DDSCAPS_NONLOCALVIDMEM;
        }

        if (emulation)
            *emulation = { .dwSize = sizeof(*emulation) };

        return DD_OK;
    }

    STDMETHODIMP TestCooperativeLevel() override { return DD_OK; }
    STDMETHODIMP RestoreAllSurfaces() override { return DD_OK; }
    STDMETHODIMP WaitForVerticalBlank(DWORD, HANDLE) override { return DD_OK; }
    STDMETHODIMP FlipToGDISurface() override { return DD_OK; }

    /* ---- what it does not ---- */

    STDMETHODIMP Compact() override { return unsupported("Compact"); }
    STDMETHODIMP CreatePalette(DWORD, PALETTEENTRY*, IDirectDrawPalette**, IUnknown*) override { return unsupported("CreatePalette"); }
    STDMETHODIMP DuplicateSurface(IDirectDrawSurface7*, IDirectDrawSurface7**) override { return unsupported("DuplicateSurface"); }
    STDMETHODIMP EnumDisplayModes(DWORD, DDSURFACEDESC2*, void*, LPDDENUMMODESCALLBACK2) override { return unsupported("EnumDisplayModes"); }
    STDMETHODIMP EnumSurfaces(DWORD, DDSURFACEDESC2*, void*, LPDDENUMSURFACESCALLBACK7) override { return unsupported("EnumSurfaces"); }
    STDMETHODIMP GetDisplayMode(DDSURFACEDESC2*) override { return unsupported("GetDisplayMode"); }
    STDMETHODIMP GetFourCCCodes(DWORD*, DWORD*) override { return unsupported("GetFourCCCodes"); }
    STDMETHODIMP GetGDISurface(IDirectDrawSurface7**) override { return unsupported("GetGDISurface"); }
    STDMETHODIMP GetMonitorFrequency(DWORD*) override { return unsupported("GetMonitorFrequency"); }
    STDMETHODIMP GetScanLine(DWORD*) override { return unsupported("GetScanLine"); }
    STDMETHODIMP GetVerticalBlankStatus(BOOL*) override { return unsupported("GetVerticalBlankStatus"); }
    STDMETHODIMP Initialize(GUID*) override { return DDERR_ALREADYINITIALIZED; }
    STDMETHODIMP GetAvailableVidMem(DDSCAPS2*, DWORD*, DWORD*) override { return unsupported("GetAvailableVidMem"); }
    STDMETHODIMP GetSurfaceFromDC(HDC, IDirectDrawSurface7**) override { return unsupported("GetSurfaceFromDC"); }
    STDMETHODIMP GetDeviceIdentifier(DDDEVICEIDENTIFIER2*, DWORD) override { return unsupported("GetDeviceIdentifier"); }
    STDMETHODIMP StartModeTest(SIZE*, DWORD, DWORD) override { return unsupported("StartModeTest"); }
    STDMETHODIMP EvaluateMode(DWORD, DWORD*) override { return unsupported("EvaluateMode"); }

private:
    static Size screen()
    {
        const Size mode = window::mode();

        return mode.w ? mode : Size{ GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN) };
    }

    static int screen_depth() { return window::depth() ? window::depth() : 32; }
};

/* what DirectDrawCreate gives: the game asks it for an IDirectDraw7, and for nothing else */
class DirectDraw1 final : public Object<IDirectDraw, IID_IDirectDraw>
{
public:
    STDMETHODIMP QueryInterface(REFIID id, void** out) override
    {
        if (!out || id != IID_IDirectDraw7)
            return Object::QueryInterface(id, out);

        *out = static_cast<IDirectDraw7*>(new DirectDraw7());
        return S_OK;
    }

    STDMETHODIMP Compact() override { return unsupported("IDirectDraw::Compact"); }
    STDMETHODIMP CreateClipper(DWORD, IDirectDrawClipper**, IUnknown*) override { return unsupported("IDirectDraw::CreateClipper"); }
    STDMETHODIMP CreatePalette(DWORD, PALETTEENTRY*, IDirectDrawPalette**, IUnknown*) override { return unsupported("IDirectDraw::CreatePalette"); }
    STDMETHODIMP CreateSurface(DDSURFACEDESC*, IDirectDrawSurface**, IUnknown*) override { return unsupported("IDirectDraw::CreateSurface"); }
    STDMETHODIMP DuplicateSurface(IDirectDrawSurface*, IDirectDrawSurface**) override { return unsupported("IDirectDraw::DuplicateSurface"); }
    STDMETHODIMP EnumDisplayModes(DWORD, DDSURFACEDESC*, void*, LPDDENUMMODESCALLBACK) override { return unsupported("IDirectDraw::EnumDisplayModes"); }
    STDMETHODIMP EnumSurfaces(DWORD, DDSURFACEDESC*, void*, LPDDENUMSURFACESCALLBACK) override { return unsupported("IDirectDraw::EnumSurfaces"); }
    STDMETHODIMP FlipToGDISurface() override { return unsupported("IDirectDraw::FlipToGDISurface"); }
    STDMETHODIMP GetCaps(DDCAPS*, DDCAPS*) override { return unsupported("IDirectDraw::GetCaps"); }
    STDMETHODIMP GetDisplayMode(DDSURFACEDESC*) override { return unsupported("IDirectDraw::GetDisplayMode"); }
    STDMETHODIMP GetFourCCCodes(DWORD*, DWORD*) override { return unsupported("IDirectDraw::GetFourCCCodes"); }
    STDMETHODIMP GetGDISurface(IDirectDrawSurface**) override { return unsupported("IDirectDraw::GetGDISurface"); }
    STDMETHODIMP GetMonitorFrequency(DWORD*) override { return unsupported("IDirectDraw::GetMonitorFrequency"); }
    STDMETHODIMP GetScanLine(DWORD*) override { return unsupported("IDirectDraw::GetScanLine"); }
    STDMETHODIMP GetVerticalBlankStatus(BOOL*) override { return unsupported("IDirectDraw::GetVerticalBlankStatus"); }
    STDMETHODIMP Initialize(GUID*) override { return DDERR_ALREADYINITIALIZED; }
    STDMETHODIMP RestoreDisplayMode() override { return unsupported("IDirectDraw::RestoreDisplayMode"); }
    STDMETHODIMP SetCooperativeLevel(HWND, DWORD) override { return unsupported("IDirectDraw::SetCooperativeLevel"); }
    STDMETHODIMP SetDisplayMode(DWORD, DWORD, DWORD) override { return unsupported("IDirectDraw::SetDisplayMode"); }
    STDMETHODIMP WaitForVerticalBlank(DWORD, HANDLE) override { return unsupported("IDirectDraw::WaitForVerticalBlank"); }
};

}

Surface* surface_of(const void* com)
{
    return object_of(com);
}

}

/* the DLL's one export in use: Gfx3D's import. Every module of the game is loaded by now, its code decrypted */
HRESULT WINAPI DirectDrawCreate(GUID*, IDirectDraw** out, IUnknown*)
{
    if (!out)
        return DDERR_INVALIDPARAMS;

    game::start();
    *out = new ddraw::DirectDraw1();
    return DD_OK;
}
