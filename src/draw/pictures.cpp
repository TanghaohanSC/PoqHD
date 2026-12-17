/*
 * Pictures (pictures.hpp): the table, the redrawn versions shipped (PoqHD\hdart:
 * the packs, <hash>.png, <hash>_page.png) and those in files of their own (a
 * save's thumbnail).
 */
#include "draw/pictures.hpp"

#include "base/com.hpp"
#include "base/config.hpp"
#include "base/log.hpp"
#include "base/text.hpp"
#include "draw/gfx3d.hpp"
#include "game/menus.hpp"

#include <algorithm>
#include <array>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <unordered_map>

namespace draw::pictures
{

struct PackEntry
{
    u32 hash;
    u16 w, h;               /* the original's */
    u32 offset, size;       /* its PNG, in 16 byte units, in bytes */
};

/*
 * "PQHD", version, count, then the entries, sorted by hash. The world's and
 * the UI's are drawn within their original's outline (fit_outline), the
 * sprites with their own.
 */
struct Pack
{
    const wchar_t* name;
    bool own_outline;
    wil::unique_hfile file;
    std::vector<PackEntry> entries;
};

namespace
{

using CreateSbmp = BYTE* __cdecl(int w, int h);
using CreateXBmp = int __cdecl(void* data, BYTE** paper);

CreateSbmp* g_create_sbmp;
CreateXBmp* g_create_xbmp;

std::atomic<int> g_scale = 2;
std::atomic<int> g_max_texture = 16384;

/* a canvas's pixels */
u16* canvas_px(BYTE* canvas)
{
    return canvas ? at<u16*>(canvas, gfx3d::pixels) : nullptr;
}

/* a canvas of PoqHD's own */
struct Canvas
{
    BYTE* sbmp;

    Canvas(int w, int h) : sbmp(g_create_sbmp(w, h)) {}
    Canvas(const Canvas&) = delete;
    Canvas& operator=(const Canvas&) = delete;

    ~Canvas()
    {
        if (sbmp)
            gfx3d::destroy(sbmp);
    }

    u16* px() const { return canvas_px(sbmp); }
};

/* the picture painted as Gfx3D does, its top left at x, y */
void paint(BYTE* paper, const Canvas& canvas, int x, int y, DWORD flags)
{
    constexpr int slot = 0x10 / 4;      /* Paint(dst, x, y, flags, clip) */
    gfx3d::Own own;

    call_virtual<int>(paper, slot, canvas.sbmp, x, y, flags, static_cast<void*>(nullptr));
}

/* ---- the table ---- */

constexpr size_t max_bytes = size_t(384) << 20;
constexpr u32 age = 1800;               /* frames not drawn before an entry may go (about 30 s) */

struct Key
{
    u32 hash;
    int w, h;

    bool operator==(const Key&) const = default;
};

struct KeyHash
{
    size_t operator()(const Key& k) const { return k.hash; }
};

std::mutex g_lock;                      /* the table: all here but the entries themselves */
std::array<Picture, max_pictures> g_pic;
std::atomic<int> g_n;                   /* slots ever used */
std::vector<Pic> g_free;
std::unordered_map<Key, Pic, KeyHash> g_by_key;
std::unordered_map<BYTE*, Pic> g_papers;        /* the game's picture objects that have an entry */
std::array<int, max_pictures> g_holders;        /* how many of them an entry has */
size_t g_bytes;                         /* the pixels' */
u32 g_tick;                             /* frames (collect) */

/* the redrawn versions in files, by the original's hash */
std::unordered_map<u32, std::filesystem::path> g_files;

/* dialogs' backgrounds laid out again, the file three times the size the dialog gets */
struct Page
{
    std::filesystem::path file;
    Size size = {};                     /* the dialog's, once read */
};

std::unordered_map<u32, Page> g_pages;

Pack g_packs[] = { { L"world.pak", false, {}, {} }, { L"ui.pak", false, {}, {} }, { L"sprite.pak", true, {}, {} } };

/* the entry of these pixels, no_pic: none; under g_lock */
Pic find(const Key& key)
{
    auto found = g_by_key.find(key);

    if (found == g_by_key.end())
        return no_pic;

    g_pic[found->second].used = g_tick;
    return found->second;
}

size_t bytes_of(const Picture& p)
{
    return p.px.size() * sizeof(u16) + p.alpha.size();
}

/* an entry for these pixels, seen by the other threads once its operations are; no_pic: the table is full; under g_lock */
Pic add(const Key& key, std::vector<u16> px, std::vector<u8> alpha)
{
    if (g_bytes > max_bytes || (g_free.empty() && g_n == max_pictures))
        return no_pic;

    Pic i = g_free.empty() ? static_cast<Pic>(g_n.load()) : g_free.back();
    Picture& p = g_pic[i];

    if (g_free.empty())
        g_n++;
    else
        g_free.pop_back();

    p.hash = key.hash;
    p.w = key.w;
    p.h = key.h;
    p.px = std::move(px);
    p.alpha = std::move(alpha);
    p.state = State::none;
    p.pack = nullptr;
    p.entry = nullptr;
    p.file.clear();
    p.native = 1;
    p.used = g_tick;
    g_bytes += bytes_of(p);
    g_by_key[key] = i;
    return i;
}

/* under g_lock */
void let_go(BYTE* paper)
{
    auto held = g_papers.find(paper);

    if (held == g_papers.end())
        return;

    g_holders[held->second]--;
    g_papers.erase(held);
}

/* under g_lock */
void hold(BYTE* paper, Pic p)
{
    let_go(paper);
    g_papers[paper] = p;
    g_holders[p]++;
}

/* ---- the redrawn versions read ---- */

constexpr int loaders = 3;

std::mutex g_load_lock;
std::condition_variable g_load_ready;
std::deque<Pic> g_load;

bool read_at(HANDLE file, u64 offset, std::span<std::byte> to)
{
    OVERLAPPED o = {};
    DWORD got = 0;

    o.Offset = static_cast<DWORD>(offset);
    o.OffsetHigh = static_cast<DWORD>(offset >> 32);
    return ReadFile(file, to.data(), static_cast<DWORD>(to.size()), &got, &o) && got == to.size();
}

/*
 * A redrawn picture drawn within its original's outline (all but the
 * sprites): it covers where the original does, so its alpha is that; its
 * colour is carried into the texels of the outline it left (nearly)
 * see-through from those near it, the original's where none is.
 */
void fit_outline(Image& hd, const Picture& p)
{
    constexpr u8 own = 128;     /* a texel this opaque keeps its colour */
    constexpr int reach = 8;    /* texels a colour is carried */

    auto original = [&](int x, int y) { return p.px[static_cast<size_t>(y * p.h / hd.h) * p.w + x * p.w / hd.w]; };
    std::vector<bool> coloured(static_cast<size_t>(hd.w) * hd.h);
    std::vector<POINT> todo, now;

    for (int y = 0; y < hd.h; y++)
        for (int x = 0; x < hd.w; x++)
        {
            u8* t = hd.at(x, y);

            if (original(x, y) == key565)
                t[3] = 0;
            else if (t[3] >= own)
                coloured[static_cast<size_t>(y) * hd.w + x] = true, t[3] = 255;
            else
                todo.push_back({ x, y });
        }

    for (int pass = 0; pass < reach && !todo.empty(); pass++)
    {
        now.clear();
        std::erase_if(todo, [&](POINT q) {
            int sum[3] = {}, n = 0;

            for (int y = std::max<int>(q.y - 1, 0); y <= std::min<int>(q.y + 1, hd.h - 1); y++)
                for (int x = std::max<int>(q.x - 1, 0); x <= std::min<int>(q.x + 1, hd.w - 1); x++)
                    if (coloured[static_cast<size_t>(y) * hd.w + x])
                    {
                        for (int c = 0; c < 3; c++)
                            sum[c] += hd.at(x, y)[c];

                        n++;
                    }

            if (!n)
                return false;

            u8* t = hd.at(q.x, q.y);

            for (int c = 0; c < 3; c++)
                t[c] = static_cast<u8>(sum[c] / n);

            t[3] = 255;
            now.push_back(q);
            return true;
        });

        /* of use to the others from the next pass on */
        for (POINT q : now)
            coloured[static_cast<size_t>(q.y) * hd.w + q.x] = true;
    }

    for (POINT q : todo)
    {
        Rgb8 c = rgb8(original(q.x, q.y));
        u8* t = hd.at(q.x, q.y);

        t[0] = c.r;
        t[1] = c.g;
        t[2] = c.b;
        t[3] = 255;
    }
}

/* a pack's picture at the scale it is kept at; empty: not as the pack says */
Image read_packed(Picture& p)
{
    std::vector<u8> png(p.entry->size);

    if (!read_at(p.pack->file.get(), u64(p.entry->offset) << 4, std::as_writable_bytes(std::span(png))))
        return {};

    Image hd = png_decode(png);

    if (!hd || hd.w % p.w || hd.h % p.h || hd.w / p.w != hd.h / p.h)
        return {};

    p.native = hd.w / p.w;

    int s = pack_scale(p);

    if (p.native > s)
        return reduced(hd, { p.w * s, p.h * s });

    return hd;
}

/* what waits for the redrawn version goes on */
void set_state(Picture& p, State s)
{
    p.state = s;
    p.state.notify_all();
}

/* p's, its state loading since the caller took it */
void load(Picture& p)
{
    Image hd = p.pack ? read_packed(p) : png_read(p.file);

    if (!hd)
    {
        log_line("draw: the redrawn picture {:08X} can not be read", p.hash);
        set_state(p, State::none);
        return;
    }

    if (!own_outline(p))
        fit_outline(hd, p);

    p.hd = std::move(hd);
    set_state(p, State::ready);
}

/* p's state from one to another, if it is that (one thread only gets it) */
bool take_state(Picture& p, State from, State to)
{
    return p.state.compare_exchange_strong(from, to);
}

/* a redrawn version asked for: a loader reads it (any thread) */
void ask(Pic i)
{
    if (!take_state(g_pic[i], State::unread, State::queued))
        return;

    {
        std::scoped_lock lock(g_load_lock);

        g_load.push_back(i);
    }

    g_load_ready.notify_one();
}

void loader()
{
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);

    for (;;)
    {
        std::unique_lock lock(g_load_lock);

        g_load_ready.wait(lock, [] { return !g_load.empty(); });

        Picture& p = g_pic[g_load.front()];

        g_load.pop_front();
        lock.unlock();

        /* not taken by the render thread meanwhile, nor let go */
        if (take_state(p, State::queued, State::loading))
            load(p);
    }
}

/* the pack's entries; none: it is not one */
std::vector<PackEntry> pack_entries(HANDLE file)
{
    u32 head[3];
    std::vector<PackEntry> entries;

    if (!read_at(file, 0, std::as_writable_bytes(std::span(head))) || std::memcmp(head, "PQHD", 4) != 0 || head[1] != 1)
        return {};

    entries.resize(head[2]);

    if (!read_at(file, sizeof(head), std::as_writable_bytes(std::span(entries))))
        return {};

    return entries;
}

void open_packs(const std::filesystem::path& dir)
{
    for (Pack& pack : g_packs)
    {
        pack.file.reset(CreateFileW((dir / pack.name).c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
            FILE_FLAG_RANDOM_ACCESS, nullptr));

        if (!pack.file)
            continue;

        pack.entries = pack_entries(pack.file.get());
        log_line("draw: {} redrawn pictures in {}", pack.entries.size(), utf8(pack.name));
    }
}

/* <hash>.png, <hash>_page.png */
void find_files(const std::filesystem::path& dir)
{
    std::error_code error;

    for (const auto& f : std::filesystem::directory_iterator(dir, error))
    {
        if (f.path().extension() != L".png")
            continue;

        std::wstring name = f.path().stem();
        wchar_t* rest;
        u32 hash = std::wcstoul(name.c_str(), &rest, 16);

        if (rest != name.c_str() + 8)
            continue;

        if (*rest == 0)
            g_files[hash] = f.path();
        else if (std::wstring_view(rest) == L"_page")
            g_pages[hash].file = f.path();
    }
}

/* p's redrawn version, if there is one; under g_lock */
void find_redrawn(Picture& p)
{
    if (auto file = g_files.find(p.hash); file != g_files.end())
    {
        p.file = file->second;
        p.state = State::unread;
        return;
    }

    for (const Pack& pack : g_packs)
    {
        auto e = std::ranges::lower_bound(pack.entries, p.hash, {}, &PackEntry::hash);

        if (e == pack.entries.end() || e->hash != p.hash || e->w != p.w || e->h != p.h)
            continue;

        p.pack = &pack;
        p.entry = &*e;
        p.state = State::unread;
        return;
    }
}

/* paper's entry: that of its pixels, made if there is none; no_pic: the table is full */
Pic make(BYTE* paper, std::vector<u16> px, int w, int h)
{
    Key key = { hash_of(px, w, h), w, h };
    std::scoped_lock lock(g_lock);
    Pic p = find(key);

    if (p == no_pic && (p = add(key, std::move(px), {})) != no_pic)
    {
        find_redrawn(g_pic[p]);

        /* the few in files are the menus' and the thumbnails: shown at once */
        if (!g_pic[p].file.empty())
            ask(p);
    }

    if (p != no_pic)
        hold(paper, p);

    return p;
}

/* a picture object's size; w 0: none the GPU draws */
Size paper_size(const BYTE* paper, int most)
{
    int w = gfx3d::width(paper), h = gfx3d::height(paper);

    return w > 0 && h > 0 && w <= most && h <= most && paper[gfx3d::bpp] == 16 ? Size{ w, h } : Size{};
}

/* ---- a dialog's background laid out again: <hash>_page.png (src/game/menus.cpp) ---- */

/* the dialog's background from the page: each pixel the mean of those it covers, see-through where those mostly are */
std::vector<u16> page_px(const Image& hd, Size size)
{
    Image small = reduced(hd, size);
    std::vector<u16> px(small.px.size() / 4);

    for (size_t i = 0; i < px.size(); i++)
    {
        const u8* q = &small.px[i * 4];
        auto c = static_cast<u16>((q[0] >> 3) << 11 | (q[1] >> 2) << 5 | q[2] >> 3);

        px[i] = q[3] < 128 ? key565 : c == key565 ? key565 ^ 0x20 : c;
    }

    return px;
}

/*
 * The game sizes a dialog from its background: it gets one of the page's
 * layout, whose redrawn version is the file. nullptr: there is none, or the
 * layout is not in use.
 */
BYTE* page_background(u32 hash)
{
    auto found = g_pages.find(hash);

    if (found == g_pages.end() || !menus::laid_out())
        return nullptr;

    Page& page = found->second;
    Image hd;
    std::vector<u16> px;
    auto entry = [&] { return page.size.w ? find({ hash, page.size.w, page.size.h }) : no_pic; };

    if (std::scoped_lock lock(g_lock); entry() == no_pic)
    {
        hd = png_read(page.file);

        if (hd.w < 3 || hd.h < 3)
        {
            log_line("draw: {} can not be read", utf8(page.file.native()));
            return nullptr;
        }

        page.size = { hd.w / 3, hd.h / 3 };
        px = page_px(hd, page.size);
    }

    BYTE* canvas = g_create_sbmp(page.size.w, page.size.h);

    if (!canvas_px(canvas))
        return nullptr;

    if (std::scoped_lock lock(g_lock); true)
    {
        Pic p = entry();

        if (p == no_pic && (p = add({ hash, page.size.w, page.size.h }, std::move(px), {})) != no_pic)
        {
            Picture& a = g_pic[p];

            a.file = page.file;
            fit_outline(hd, a);
            a.hd = std::move(hd);
            a.state = State::ready;
        }

        if (p != no_pic)
        {
            std::ranges::copy(g_pic[p].px, canvas_px(canvas));
            hold(canvas, p);
            return canvas;
        }
    }

    /* the table is full (not under the lock: a picture destroyed is forgotten here) */
    gfx3d::destroy(canvas);
    return nullptr;
}

/* CreateXBmp: a dialog's background laid out again replaced (the menus, a dialog being made) */
int __cdecl create_xbmp(void* data, BYTE** paper)
{
    int r = g_create_xbmp(data, paper);

    if (!r || !paper || !*paper || !(menus::shown() || menus::creating_dialog()))
        return r;

    Size size = paper_size(*paper, 2048);
    std::vector<u16> px = size.w ? pixels_of(*paper, size.w, size.h) : std::vector<u16>();

    if (px.empty())
        return r;

    if (BYTE* page = page_background(hash_of(px, size.w, size.h)))
    {
        gfx3d::destroy(*paper);
        *paper = page;
        return r;
    }

    make(*paper, std::move(px), size.w, size.h);
    return r;
}

}

/* ---- the interface ---- */

void init()
{
    if (g_config.hdart)
    {
        auto dir = g_config.game / L"PoqHD" / L"hdart";

        find_files(dir);
        open_packs(dir);
        log_line("draw: {} redrawn pictures and {} dialogs in files", g_files.size(), g_pages.size());
    }

    for (int i = 0; i < loaders; i++)
        std::thread(loader).detach();

    /* its own canvases (a picture's pixels, a page's background) are not the game's: not followed */
    g_create_sbmp = gfx3d::original<CreateSbmp>("?CreateSbmp@@YAPAVSBMP@@HH@Z");
    g_create_xbmp = gfx3d::take("?CreateXBmp@@YAHPAXAAPAVVPaper@@@Z", create_xbmp);
}

Picture* get(Pic p)
{
    return p < g_n ? &g_pic[p] : nullptr;
}

bool own_outline(const Picture& p)
{
    return p.pack && p.pack->own_outline;
}

/* FNV-1a: the packs are made with it (hdart/) */
constexpr u32 fnv_offset = 2166136261, fnv_prime = 16777619;

u32 hash_of(std::span<const u16> px, int w, int h)
{
    u32 hash = fnv_offset;

    for (std::byte b : std::as_bytes(px))
        hash = (hash ^ std::to_integer<u32>(b)) * fnv_prime;

    hash = (hash ^ static_cast<u32>(w)) * fnv_prime;
    return (hash ^ static_cast<u32>(h)) * fnv_prime;
}

std::vector<u16> pixels_of(BYTE* paper, int w, int h)
{
    Canvas canvas(w, h);
    u16* px = canvas.px();

    if (!px)
        return {};

    size_t n = static_cast<size_t>(w) * h;

    std::fill_n(px, n, key565);
    paint(paper, canvas, 0, 0, 0);
    return { px, px + n };
}

Pic of_paper(BYTE* paper)
{
    {
        std::scoped_lock lock(g_lock);

        if (auto held = g_papers.find(paper); held != g_papers.end())
            return held->second;
    }

    Size size = paper_size(paper, 4096);
    std::vector<u16> px = size.w ? pixels_of(paper, size.w, size.h) : std::vector<u16>();

    return px.empty() ? no_pic : make(paper, std::move(px), size.w, size.h);
}

/*
 * Painted with its alpha channel (RTBMP 0x100), as this paint shows it: the
 * game rewrites the alpha of some pictures (the fog of war is one black strip
 * whose alpha changes), so it is taken at every such paint: the part shown
 * painted on black and on white. Gfx3D blends 4 pixels at a time with the 8
 * bit alpha (MMX) and the rest of a run with its upper 4 bits: known to about
 * a 565 step, from green: 63 * (256 - alpha) / 256.
 *
 * The part is a picture of its own: it may be one of many side by side (the
 * strip's cells), and drawn larger its edge is not to be mixed with the next.
 */
Pic of_alpha(Pic base, BYTE* paper, int cx, int cy, int vw, int vh)
{
    const Picture* a = get(base);

    if (!a || vw <= 0 || vh <= 0 || cx < 0 || cy < 0 || cx + vw > a->w || cy + vh > a->h)
        return no_pic;

    Canvas black(vw, vh), white(vw, vh);

    if (!black.px() || !white.px())
        return no_pic;

    size_t n = static_cast<size_t>(vw) * vh;

    std::fill_n(black.px(), n, 0);
    std::fill_n(white.px(), n, 0xFFFF);
    paint(paper, black, -cx, -cy, 0x100);
    paint(paper, white, -cx, -cy, 0x100);

    std::vector<u16> px(n);
    std::vector<u8> alpha(n);

    for (int y = 0; y < vh; y++)
        for (int x = 0; x < vw; x++)
        {
            size_t i = static_cast<size_t>(y) * vw + x;
            u16 b = black.px()[i], w = white.px()[i];

            px[i] = a->px[static_cast<size_t>(y + cy) * a->w + x + cx];

            if (px[i] == key565)
            {
                if (b != 0 || w != 0xFFFF)
                    return no_pic;

                continue;
            }

            int through = (w >> 5 & 63) - (b >> 5 & 63);

            if (through < 0)
                return no_pic;

            alpha[i] = static_cast<u8>(std::clamp(256 - (through * 256 + 31) / 63, 0, 255));
        }

    Key key = { hash_of(px, vw, vh), vw, vh };

    for (u8 v : alpha)
        key.hash = (key.hash ^ v) * fnv_prime;

    key.hash ^= 0xA1FA;     /* not the hash of a picture without alpha */

    std::scoped_lock lock(g_lock);
    Pic p = find(key);

    return p != no_pic ? p : add(key, std::move(px), std::move(alpha));
}

void forget(BYTE* paper)
{
    std::scoped_lock lock(g_lock);

    let_go(paper);
}

void drawn(Pic i)
{
    Picture* p = get(i);

    if (!p)
        return;

    p->used = g_tick;
    p->last = seq_now();
    ask(i);
}

bool hd_ready(Pic i)
{
    Picture* p = get(i);

    for (;;)
    {
        State s = p ? p->state.load() : State::none;

        switch (s)
        {
        case State::none:
            return false;

        case State::ready:
            return true;

        case State::loading:
            p->state.wait(s);
            break;

        case State::unread:
        case State::queued:
        case State::uploaded:
            if (take_state(*p, s, State::loading))
                load(*p);

            break;
        }
    }
}

void hd_uploaded(Pic i)
{
    g_pic[i].hd = {};
    g_pic[i].state = State::uploaded;
}

void hd_unusable(Pic i)
{
    g_pic[i].hd = {};
    g_pic[i].state = State::none;
}

void hd_gone(Pic i, u16 gen)
{
    if (g_pic[i].gen == gen)
        take_state(g_pic[i], State::uploaded, State::unread);
}

void collect()
{
    g_tick++;

    if (g_tick % 64)
        return;

    std::scoped_lock lock(g_lock);

    if (g_by_key.size() < max_pictures * 3 / 4 && g_bytes < max_bytes / 4 * 3)
        return;

    u32 done = seq_done();

    /*
     * One being read is let go another time; the loaders let go of one let go
     * while asked for. One drawn by an operation done after its chunk (a
     * routed one, at the frame's end) was drawn this frame: never as old as
     * age.
     */
    size_t gone = std::erase_if(g_by_key, [&](const auto& item) {
        Pic i = item.second;
        Picture& p = g_pic[i];
        State s = p.state;

        if (g_holders[i] || s == State::loading || g_tick - p.used < age || p.last > done || !take_state(p, s, State::none))
            return false;

        g_bytes -= bytes_of(p);
        p.px = {};
        p.alpha = {};
        p.hd = {};
        p.gen++;
        g_free.push_back(i);
        return true;
    });

    log_line("draw: {} pictures let go, {} kept ({} MB)", gone, g_by_key.size(), g_bytes >> 20);
}

void set_scale(int k)
{
    g_scale = k;
}

void set_max_texture(int n)
{
    g_max_texture = n;
}

int pack_scale(const Picture& p)
{
    return p.pack ? std::clamp(g_max_texture / std::max(p.w, p.h), 1, std::min<int>(g_scale, p.native)) : 0;
}

void redrawn_file(u32 hash, std::filesystem::path png)
{
    std::scoped_lock lock(g_lock);

    /* the picture there is already gets it too */
    for (auto& [key, i] : g_by_key)
        if (key.hash == hash && g_pic[i].state == State::none)
        {
            g_pic[i].file = png;
            g_pic[i].state = State::unread;
            ask(i);
        }

    g_files[hash] = std::move(png);
}

u32 hash_of_xbm(void* data)
{
    BYTE* paper = nullptr;

    if (!data || !g_create_xbmp(data, &paper) || !paper)
        return 0;

    Size size = paper_size(paper, 2048);
    std::vector<u16> px = size.w ? pixels_of(paper, size.w, size.h) : std::vector<u16>();

    gfx3d::destroy(paper);
    return px.empty() ? 0 : hash_of(px, size.w, size.h);
}

}
