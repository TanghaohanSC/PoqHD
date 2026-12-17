/*
 * Pictures (pictures.hpp): the table, the redrawn versions shipped (PoqHD\hdart:
 * <hash>.png, <hash>_page.png, the packs) and those in files of their own (a
 * save's thumbnail).
 */
#include "pictures.hpp"
#include "gfx3d.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

extern "C" {
#include "core.h"
unsigned lodepng_decode32_file(unsigned char** out, unsigned* w, unsigned* h, const char* filename);
unsigned lodepng_decode32(unsigned char** out, unsigned* w, unsigned* h, const unsigned char* in, size_t insize);
}

namespace draw::pictures
{

namespace
{

using CreateSbmp = BYTE*(__cdecl*)(int w, int h);
using CreateXBmp = int(__cdecl*)(void* data, BYTE** paper);
using PaintShort = int(__attribute__((thiscall))*)(BYTE* self, BYTE* dst, int x, int y, DWORD flags, void* clip);
using Dtor = void*(__attribute__((thiscall))*)(BYTE* self, int flags);

CreateSbmp g_create_sbmp;
CreateXBmp g_create_xbmp;
char g_dir[MAX_PATH];
CRITICAL_SECTION g_cs;              /* the table */
int g_scale = 2;
int g_max_tex = 16384;

void destroy(BYTE* o)
{
    reinterpret_cast<Dtor>((*reinterpret_cast<void***>(o))[0])(o, 1);
}

/* ---- the redrawn pictures shipped: <hash>.png, <hash>_page.png ---- */

struct Avail
{
    u32 hash;
    bool page;          /* <hash>_page.png: a dialog's background laid out again */
};

Avail* g_avail;
int g_avail_n;

int avail_find(u32 hash)
{
    int lo = 0, hi = g_avail_n - 1;

    while (lo <= hi)
    {
        int m = (lo + hi) / 2;

        if (g_avail[m].hash == hash)
            return m;

        if (g_avail[m].hash < hash)
            lo = m + 1;
        else
            hi = m - 1;
    }

    return -1;
}

void avail_scan()
{
    char pattern[MAX_PATH];
    WIN32_FIND_DATAA fd;
    int cap = 0;

    std::snprintf(pattern, sizeof(pattern), "%s\\*.png", g_dir);
    HANDLE h = FindFirstFileA(pattern, &fd);

    if (h == INVALID_HANDLE_VALUE)
        return;

    do
    {
        unsigned hash;
        char rest[16] = {};

        if (std::sscanf(fd.cFileName, "%8X%15s", &hash, rest) < 1)
            continue;

        bool page = _stricmp(rest, "_page.png") == 0;

        if (!page && _stricmp(rest, ".png") != 0)
            continue;

        int i = 0;

        while (i < g_avail_n && g_avail[i].hash != hash)
            i++;

        if (i == g_avail_n)
        {
            if (g_avail_n == cap)
            {
                cap = cap ? cap * 2 : 256;
                auto* more = static_cast<Avail*>(std::realloc(g_avail, cap * sizeof(Avail)));

                if (!more)
                    break;

                g_avail = more;
            }

            g_avail[g_avail_n++] = { hash, false };
        }

        if (page)
            g_avail[i].page = true;
    } while (FindNextFileA(h, &fd));

    FindClose(h);
    std::qsort(g_avail, g_avail_n, sizeof(Avail), [](const void* a, const void* b) {
        u32 x = static_cast<const Avail*>(a)->hash, y = static_cast<const Avail*>(b)->hash;
        return x < y ? -1 : x > y ? 1 : 0;
    });
}

/* ---- redrawn versions in files of their own (a save's thumbnail), by hash; under g_cs ---- */

constexpr int max_files = 64;

struct OwnFile
{
    u32 hash;
    char path[MAX_PATH];
};

OwnFile g_files[max_files];
int g_files_n;

const OwnFile* file_find(u32 hash)
{
    for (int i = 0; i < g_files_n && i < max_files; i++)
        if (g_files[i].hash == hash)
            return &g_files[i];

    return nullptr;
}

/* ---- the table ---- */

constexpr size_t max_bytes = size_t(384) << 20;
constexpr int hash_slots = 32768;
constexpr int age = 1800;               /* frames not drawn before an entry may go (about 30 s) */

Picture g_pic[max_pictures];
volatile LONG g_n;                      /* slots ever used */
int g_free[max_pictures];
int g_free_n;
size_t g_bytes;
int g_by_hash[hash_slots];              /* Pic + 1 */
int g_holders[max_pictures];            /* game objects whose picture it is */
LONG g_tick;                            /* frames (collect) */

DWORD WINAPI load_file(LPVOID param);

/* the entry of this hash and size (with_alpha: one with alpha), -1: none; *slot: where a new one goes; under g_cs */
int by_hash(u32 hash, int w, int h, bool with_alpha, int** slot)
{
    u32 s = hash * 2654435761u >> 17;

    *slot = nullptr;

    for (int i = 0; i < hash_slots; i++)
    {
        int* e = &g_by_hash[(s + i) & (hash_slots - 1)];

        if (!*e)
        {
            *slot = e;
            return -1;
        }

        Picture& p = g_pic[*e - 1];

        if (p.hash == hash && p.w == w && p.h == h && (!with_alpha || p.alpha))
        {
            p.used = g_tick;
            return *e - 1;
        }
    }

    return -1;
}

/* a slot to fill (under g_cs), -1: the table is full */
int slot_new(size_t bytes)
{
    if (g_bytes + bytes > max_bytes)
        return -1;

    int i = g_free_n ? g_free[--g_free_n] : g_n < max_pictures ? static_cast<int>(g_n) : -1;

    if (i < 0)
        return -1;

    Picture& p = g_pic[i];
    u16 gen = static_cast<u16>(p.gen + 1);

    p = Picture{};
    p.gen = gen;
    p.used = g_tick;
    p.bytes = static_cast<u32>(bytes);
    g_holders[i] = 0;
    g_bytes += bytes;
    return i;
}

/* filled: counted from now on (other threads read g_n) */
void slot_taken(int i)
{
    if (i == g_n)
        InterlockedIncrement(&g_n);
}

/* ---- the packs: PoqHD\hdart\world.pak, ui.pak, sprite.pak ---- */

/*
 * "PQHD", version, count, then per picture: hash, original width and height,
 * offset in 16 byte units and size of its PNG, sorted by hash. Read when the
 * render thread wants a picture, by a few threads, let go once on the GPU.
 * The world's and the UI's are drawn within their original's outline
 * (fit_outline), the sprites with their own.
 */
struct PakEntry
{
    u32 hash;
    u16 w, h;
    u32 offset, size;
};

struct Pak
{
    const char* name;
    bool outline;
    HANDLE file;
    int first, n;
};

Pak g_paks[] = { { "world.pak", false }, { "ui.pak", false }, { "sprite.pak", true } };
constexpr int paks = sizeof(g_paks) / sizeof(g_paks[0]);

PakEntry* g_pak;
u8* g_pak_of;
int g_pak_n;

constexpr int load_queue = 16384;
constexpr int loaders = 3;

int g_load_q[load_queue];
LONG g_load_head, g_load_tail;
CRITICAL_SECTION g_load_cs;
HANDLE g_load_sem;

int pak_find(u32 hash, int w, int h)
{
    for (int p = 0; p < paks; p++)
    {
        int lo = g_paks[p].first, hi = g_paks[p].first + g_paks[p].n - 1;

        while (lo <= hi)
        {
            int m = (lo + hi) / 2;

            if (g_pak[m].hash == hash)
                return g_pak[m].w == w && g_pak[m].h == h ? m : -1;

            if (g_pak[m].hash < hash)
                lo = m + 1;
            else
                hi = m - 1;
        }
    }

    return -1;
}

bool pak_read(HANDLE file, void* buf, DWORD size, ULONGLONG offset)
{
    OVERLAPPED o = {};
    DWORD got = 0;

    o.Offset = static_cast<DWORD>(offset);
    o.OffsetHigh = static_cast<DWORD>(offset >> 32);
    return ReadFile(file, buf, size, &got, &o) && got == size;
}

/*
 * A redrawn picture drawn within its original's outline (all but the
 * sprites): it covers where the original does, so its alpha is that; its
 * colour is carried into the texels of the outline it left (nearly)
 * see-through from those near it, the original's where none is.
 */
void fit_outline(u8* hd, int hw, int hh, const u16* orig, int w, int h)
{
    constexpr u8 own = 128;     /* a texel this opaque keeps its colour */
    constexpr int reach = 8;    /* texels a colour is carried */
    int n = hw * hh;
    auto* state = static_cast<u8*>(std::malloc(n));     /* 0 outside, 1 to be coloured, 2 coloured */
    auto* todo = static_cast<int*>(std::malloc(n * sizeof(int)));
    int todo_n = 0;

    for (int i = 0; i < n && state && todo; i++)
    {
        int x = i % hw, y = i / hw;
        u8* t = hd + i * 4;

        if (orig[(y * h / hh) * w + x * w / hw] == key565)
            state[i] = 0, t[3] = 0;
        else if (t[3] >= own)
            state[i] = 2, t[3] = 255;
        else
            state[i] = 1, todo[todo_n++] = i;
    }

    for (int pass = 0; pass < reach && todo_n && state && todo; pass++)
    {
        for (int k = 0; k < todo_n; k++)
        {
            int i = todo[k], x = i % hw, y = i / hw, sum[3] = {}, got = 0;

            for (int dy = -1; dy <= 1; dy++)
                for (int dx = -1; dx <= 1; dx++)
                {
                    int nx = x + dx, ny = y + dy, j = ny * hw + nx;

                    if (nx < 0 || ny < 0 || nx >= hw || ny >= hh || state[j] != 2)
                        continue;

                    for (int c = 0; c < 3; c++)
                        sum[c] += hd[j * 4 + c];

                    got++;
                }

            if (!got)
                continue;

            for (int c = 0; c < 3; c++)
                hd[i * 4 + c] = static_cast<u8>(sum[c] / got);

            hd[i * 4 + 3] = 255;
            todo[k] = ~i;           /* coloured this pass: of use to the others from the next */
        }

        for (int k = 0; k < todo_n; k++)
            if (todo[k] < 0)
                state[~todo[k]] = 2;

        int kept = 0;

        for (int k = 0; k < todo_n; k++)
            if (todo[k] >= 0 && state[todo[k]] == 1)
                todo[kept++] = todo[k];

        todo_n = kept;
    }

    for (int k = 0; k < todo_n && state && todo; k++)
    {
        int i = todo[k];
        Rgb8 c = rgb8(orig[((i / hw) * h / hh) * w + (i % hw) * w / hw]);
        u8* t = hd + i * 4;

        t[0] = c.r;
        t[1] = c.g;
        t[2] = c.b;
        t[3] = 255;
    }

    std::free(state);
    std::free(todo);
}

void pak_load(Picture& a)
{
    const PakEntry& e = g_pak[a.pak - 1];
    auto* png = static_cast<u8*>(std::malloc(e.size));
    u8* px = nullptr;
    unsigned w = 0, h = 0;

    if (png && pak_read(g_paks[g_pak_of[a.pak - 1]].file, png, e.size, ULONGLONG(e.offset) << 4) &&
        lodepng_decode32(&px, &w, &h, png, e.size) == 0 && px && w % a.w == 0 && h % a.h == 0 && w / a.w == h / a.h)
    {
        a.pak_native = static_cast<u8>(std::min<unsigned>(w / a.w, 255));

        int s = pak_scale(a);

        if (static_cast<int>(w / a.w) > s)
        {
            u8* small = poqhd_rgba_reduce(px, static_cast<int>(w), static_cast<int>(h), a.w * s, a.h * s);

            if (small)
            {
                std::free(px);
                px = small;
                w = a.w * s;
                h = a.h * s;
            }
        }

        if (!a.pak_outline)
            fit_outline(px, static_cast<int>(w), static_cast<int>(h), a.orig, a.w, a.h);

        a.hd = px;
        a.hd_w = static_cast<int>(w);
        a.hd_h = static_cast<int>(h);
        InterlockedExchange(&a.state, decoded);
    }
    else
    {
        std::free(px);
        poqhd_log("draw: picture %08X in the pack can not be read\n", static_cast<unsigned>(a.hash));
        InterlockedExchange(&a.state, failed);
    }

    WakeByAddressAll(const_cast<LONG*>(&a.state));
    std::free(png);
}

/* a pack's redrawn version asked for: a loader reads it (any thread) */
void ask(Pic p)
{
    Picture& a = g_pic[p];

    if (!a.pak || InterlockedCompareExchange(&a.state, queued, stream) != stream)
        return;

    EnterCriticalSection(&g_load_cs);

    if (g_load_tail - g_load_head < load_queue)
    {
        g_load_q[g_load_tail++ % load_queue] = p;
        LeaveCriticalSection(&g_load_cs);
        ReleaseSemaphore(g_load_sem, 1, nullptr);
        return;
    }

    LeaveCriticalSection(&g_load_cs);
    InterlockedCompareExchange(&a.state, stream, queued);
}

DWORD WINAPI pak_loader(LPVOID)
{
    for (;;)
    {
        WaitForSingleObject(g_load_sem, INFINITE);
        EnterCriticalSection(&g_load_cs);
        int i = g_load_q[g_load_head++ % load_queue];
        LeaveCriticalSection(&g_load_cs);

        /* not taken by the render thread meanwhile, nor let go */
        if (InterlockedCompareExchange(&g_pic[i].state, loading, queued) == queued)
            pak_load(g_pic[i]);
    }

    return 0;
}

void paks_open()
{
    char path[MAX_PATH];
    u32 head[3];
    PakEntry* entries[paks] = {};

    for (int p = 0; p < paks; p++)
    {
        Pak& k = g_paks[p];

        std::snprintf(path, sizeof(path), "%s\\%s", g_dir, k.name);
        k.file = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_RANDOM_ACCESS, nullptr);

        if (k.file == INVALID_HANDLE_VALUE)
            continue;

        if (!pak_read(k.file, head, sizeof(head), 0) || std::memcmp(head, "PQHD", 4) || head[1] != 1 || !head[2] ||
            !(entries[p] = static_cast<PakEntry*>(std::malloc(head[2] * sizeof(PakEntry)))) ||
            !pak_read(k.file, entries[p], head[2] * sizeof(PakEntry), sizeof(head)))
        {
            poqhd_log("draw: %s is not a picture pack\n", path);
            std::free(entries[p]);
            entries[p] = nullptr;
            CloseHandle(k.file);
            k.file = INVALID_HANDLE_VALUE;
            continue;
        }

        k.n = static_cast<int>(head[2]);
    }

    int n = 0;

    for (const Pak& k : g_paks)
        n += k.n;

    if (n && (g_pak = static_cast<PakEntry*>(std::malloc(n * sizeof(PakEntry)))) && (g_pak_of = static_cast<u8*>(std::malloc(n))))
    {
        for (int p = 0; p < paks; p++)
        {
            g_paks[p].first = g_pak_n;

            if (g_paks[p].n)
                std::memcpy(g_pak + g_pak_n, entries[p], g_paks[p].n * sizeof(PakEntry));

            std::memset(g_pak_of + g_pak_n, p, g_paks[p].n);
            g_pak_n += g_paks[p].n;
        }
    }
    else
    {
        for (Pak& k : g_paks)
            k.n = 0;
    }

    for (PakEntry* e : entries)
        std::free(e);

    if (!g_pak_n)
        return;

    InitializeCriticalSection(&g_load_cs);
    g_load_sem = CreateSemaphoreA(nullptr, 0, load_queue, nullptr);

    for (int i = 0; i < loaders; i++)
    {
        HANDLE t = CreateThread(nullptr, 0, pak_loader, nullptr, 0, nullptr);

        if (t)
        {
            SetThreadPriority(t, THREAD_PRIORITY_BELOW_NORMAL);
            CloseHandle(t);
        }
    }
}

/* background decode of a redrawn picture in a file (shipped, or of its own) */
DWORD WINAPI load_file(LPVOID param)
{
    Picture& a = *static_cast<Picture*>(param);
    char path[MAX_PATH];
    unsigned w, h;
    u8* px = nullptr;

    EnterCriticalSection(&g_cs);

    if (const OwnFile* f = file_find(a.hash))
        std::strcpy(path, f->path);
    else
        std::snprintf(path, sizeof(path), "%s\\%08X.png", g_dir, static_cast<unsigned>(a.hash));

    LeaveCriticalSection(&g_cs);

    if (lodepng_decode32_file(&px, &w, &h, path) == 0 && px && w > 0 && h > 0)
    {
        EnterCriticalSection(&g_cs);
        a.bytes += w * h * 4;
        g_bytes += size_t(w) * h * 4;
        LeaveCriticalSection(&g_cs);
        fit_outline(px, static_cast<int>(w), static_cast<int>(h), a.orig, a.w, a.h);
        a.hd = px;
        a.hd_w = static_cast<int>(w);
        a.hd_h = static_cast<int>(h);
        InterlockedExchange(&a.state, decoded);
    }
    else
    {
        std::free(px);
        poqhd_log("draw: %s can not be read\n", path);
        InterlockedExchange(&a.state, failed);
    }

    WakeByAddressAll(const_cast<LONG*>(&a.state));
    return 0;
}

void load_start(Picture& a)
{
    HANDLE t = CreateThread(nullptr, 0, load_file, &a, 0, nullptr);

    if (t)
        CloseHandle(t);
    else
        a.state = failed;
}

/* ---- the game's picture objects that have an entry ---- */

constexpr int paper_slots = 16384;
BYTE* const tomb = reinterpret_cast<BYTE*>(1);

struct Paper
{
    BYTE* paper;
    Pic pic;
};

Paper g_paper[paper_slots];
int g_paper_tombs;

u32 paper_slot(BYTE* p)
{
    return (reinterpret_cast<u32>(p) >> 4) * 2654435761u >> 18;
}

Paper* paper_find(BYTE* p)
{
    if (!p)
        return nullptr;

    u32 h = paper_slot(p);

    for (int i = 0; i < paper_slots; i++)
    {
        Paper& s = g_paper[(h + i) & (paper_slots - 1)];

        if (s.paper == p)
            return &s;

        if (!s.paper)
            return nullptr;
    }

    return nullptr;
}

/* under g_cs */
void paper_set(BYTE* p, Pic pic)
{
    Paper* s = paper_find(p);
    u32 h = paper_slot(p);

    for (int i = 0; i < paper_slots && !s; i++)
    {
        Paper& c = g_paper[(h + i) & (paper_slots - 1)];

        if (c.paper == nullptr || c.paper == tomb)
        {
            g_paper_tombs -= c.paper == tomb;
            s = &c;
        }
    }

    if (!s)
        return;

    if (s->paper == p && s->pic != no_pic)
        g_holders[s->pic]--;

    s->paper = p;
    s->pic = pic;
    g_holders[pic]++;
}

/* under g_cs */
void paper_remove(BYTE* p)
{
    Paper* s = paper_find(p);

    if (!s)
        return;

    g_holders[s->pic]--;
    s->paper = tomb;
    g_paper_tombs++;

    /* many let go: the table put up again (a search stops only at an empty slot) */
    if (g_paper_tombs > paper_slots / 4)
    {
        static Paper live[paper_slots];
        int n = 0;

        for (const Paper& c : g_paper)
            if (c.paper > tomb)
                live[n++] = c;

        std::memset(g_paper, 0, sizeof(g_paper));
        g_paper_tombs = 0;

        for (int i = 0; i < n; i++)
        {
            u32 k = paper_slot(live[i].paper);

            while (g_paper[k & (paper_slots - 1)].paper)
                k++;

            g_paper[k & (paper_slots - 1)] = live[i];
        }
    }
}

/* the entry for these pixels (taken over), made if there is none; under g_cs */
Pic make(u16* px, int w, int h)
{
    u32 hs = hash(px, w, h);
    int* slot;
    int found = by_hash(hs, w, h, false, &slot);

    if (found >= 0)
    {
        std::free(px);
        return static_cast<Pic>(found);
    }

    int avail = g_poqhd.hdart ? avail_find(hs) : -1;
    bool own_file = avail < 0 && file_find(hs);
    int pak = avail < 0 && !own_file && g_poqhd.hdart ? pak_find(hs, w, h) : -1;
    int i = slot ? slot_new(size_t(w) * h * 2) : -1;

    if (i < 0)
    {
        std::free(px);
        return no_pic;
    }

    Picture& a = g_pic[i];

    a.hash = hs;
    a.w = w;
    a.h = h;
    a.orig = px;
    a.pak = pak + 1;
    a.pak_outline = pak >= 0 && g_paks[g_pak_of[pak]].outline;
    a.state = avail >= 0 || own_file ? loading : pak >= 0 ? stream : orig;
    *slot = i + 1;
    slot_taken(i);

    if (a.state == loading)
        load_start(a);

    return static_cast<Pic>(i);
}

/* ---- a dialog's background laid out again: <hash>_page.png (poqhd_menus.c) ---- */

bool png_size(const char* path, unsigned* w, unsigned* h)
{
    u8 head[24];
    FILE* f = std::fopen(path, "rb");
    bool ok = f && std::fread(head, 1, sizeof(head), f) == sizeof(head) && std::memcmp(head + 12, "IHDR", 4) == 0;

    if (f)
        std::fclose(f);

    if (ok)
    {
        *w = unsigned(head[16]) << 24 | head[17] << 16 | head[18] << 8 | head[19];
        *h = unsigned(head[20]) << 24 | head[21] << 16 | head[22] << 8 | head[23];
    }

    return ok;
}

/*
 * Three times the size the dialog gets (a menu page: 1280x720). The game sizes
 * the dialog from its background: it gets this, scaled down, whose redrawn
 * version is the file. nullptr: not one, or the layout is not in use.
 */
BYTE* page_background(const u16* px, int w, int h)
{
    u32 hs = hash(px, w, h);
    int avail = avail_find(hs);
    char path[MAX_PATH];
    unsigned hw = 0, hh = 0;

    if (avail < 0 || !g_avail[avail].page || !poqhd_menus_laid_out())
        return nullptr;

    std::snprintf(path, sizeof(path), "%s\\%08X_page.png", g_dir, static_cast<unsigned>(hs));

    if (!png_size(path, &hw, &hh) || hw < 3 || hh < 3)
    {
        poqhd_log("draw: %s can not be read\n", path);
        return nullptr;
    }

    int pw = static_cast<int>(hw) / 3, ph = static_cast<int>(hh) / 3;
    int* slot;

    EnterCriticalSection(&g_cs);
    int found = by_hash(hs, pw, ph, false, &slot);
    LeaveCriticalSection(&g_cs);

    u16* page = nullptr;
    u8* hd = nullptr;

    if (found < 0)
    {
        if (lodepng_decode32_file(&hd, &hw, &hh, path) != 0 || !hd || !hw || !hh)
        {
            std::free(hd);
            poqhd_log("draw: %s can not be read\n", path);
            return nullptr;
        }

        /* scaled down: each pixel the average of the redrawn pixels it covers, see-through where those mostly are */
        u8* small = poqhd_rgba_reduce(hd, static_cast<int>(hw), static_cast<int>(hh), pw, ph);

        page = small ? static_cast<u16*>(std::malloc(size_t(pw) * ph * 2)) : nullptr;

        for (int i = 0; page && i < pw * ph; i++)
        {
            const u8* q = small + i * 4;
            u16 c = static_cast<u16>(((q[0] >> 3) << 11) | ((q[1] >> 2) << 5) | (q[2] >> 3));

            page[i] = q[3] < 128 ? key565 : c == key565 ? key565 ^ 0x20 : c;
        }

        std::free(small);

        if (!page)
        {
            std::free(hd);
            return nullptr;
        }
    }

    BYTE* canvas = g_create_sbmp(pw, ph);
    u16* dst = canvas ? *reinterpret_cast<u16**>(canvas + gfx3d::pixels) : nullptr;

    if (!dst)
    {
        std::free(page);
        std::free(hd);
        return nullptr;
    }

    EnterCriticalSection(&g_cs);
    found = by_hash(hs, pw, ph, false, &slot);

    if (found < 0 && page && slot && (found = slot_new(size_t(pw) * ph * 2 + size_t(hw) * hh * 4)) >= 0)
    {
        fit_outline(hd, static_cast<int>(hw), static_cast<int>(hh), page, pw, ph);
        Picture& a = g_pic[found];

        a.hash = hs;
        a.w = pw;
        a.h = ph;
        a.orig = page;
        a.hd = hd;
        a.hd_w = static_cast<int>(hw);
        a.hd_h = static_cast<int>(hh);
        a.state = decoded;
        *slot = found + 1;
        slot_taken(found);
        page = nullptr;
        hd = nullptr;
    }

    if (found >= 0)
    {
        std::memcpy(dst, g_pic[found].orig, size_t(pw) * ph * 2);
        paper_set(canvas, static_cast<Pic>(found));
    }

    LeaveCriticalSection(&g_cs);
    std::free(page);
    std::free(hd);

    if (found < 0)
    {
        destroy(canvas);
        return nullptr;
    }

    return canvas;
}

/* CreateXBmp: a dialog's background laid out again replaced (the menus, a dialog being made) */
int __cdecl create_xbmp(void* data, BYTE** paper)
{
    int r = g_create_xbmp(data, paper);

    if (!r || !paper || !*paper || !(g_poqhd.menu || poqhd_menus_creating_dialog()))
        return r;

    BYTE* p = *paper;
    int w = gfx3d::width(p), h = gfx3d::height(p);

    if (w <= 0 || h <= 0 || w > 2048 || h > 2048 || p[gfx3d::bpp] != 16)
        return r;

    u16* px = pixels_of(p, w, h);

    if (!px)
        return r;

    if (BYTE* page = page_background(px, w, h))
    {
        destroy(p);
        *paper = page;
        std::free(px);
        return r;
    }

    EnterCriticalSection(&g_cs);
    Pic pic = make(px, w, h);

    if (pic != no_pic)
        paper_set(p, pic);

    LeaveCriticalSection(&g_cs);
    return r;
}

}

/* ---- the interface ---- */

void init()
{
    InitializeCriticalSection(&g_cs);
    std::snprintf(g_dir, sizeof(g_dir), "%sPoqHD\\hdart", g_config.game_path);

    if (g_poqhd.hdart)
    {
        avail_scan();
        paks_open();
    }

    /* its own canvases (a picture's pixels, a page's background) are not the game's: not followed */
    g_create_sbmp = reinterpret_cast<CreateSbmp>(gfx3d::original("?CreateSbmp@@YAPAVSBMP@@HH@Z"));
    gfx3d::take("?CreateXBmp@@YAHPAXAAPAVVPaper@@@Z", create_xbmp, &g_create_xbmp);
    poqhd_log("draw: %d redrawn pictures in files, %d in packs\n", g_avail_n, g_pak_n);
}

Picture* get(Pic p)
{
    return p < g_n ? &g_pic[p] : nullptr;
}

int count()
{
    return g_n - g_free_n;
}

DWORD hash(const u16* px, int w, int h)
{
    u32 hs = 2166136261u;
    auto* p = reinterpret_cast<const u8*>(px);

    for (int i = 0; i < w * h * 2; i++)
        hs = (hs ^ p[i]) * 16777619u;

    hs = (hs ^ static_cast<u32>(w)) * 16777619u;
    return (hs ^ static_cast<u32>(h)) * 16777619u;
}

u16* pixels_of(BYTE* paper, int w, int h)
{
    BYTE* canvas = g_create_sbmp ? g_create_sbmp(w, h) : nullptr;

    if (!canvas)
        return nullptr;

    auto* px = *reinterpret_cast<u16**>(canvas + gfx3d::pixels);
    auto* copy = static_cast<u16*>(std::malloc(size_t(w) * h * 2));

    if (px && copy)
    {
        for (int i = 0; i < w * h; i++)
            px[i] = key565;

        gfx3d::Own own;
        reinterpret_cast<PaintShort>((*reinterpret_cast<void***>(paper))[0x10 / 4])(paper, canvas, 0, 0, 0, nullptr);
        std::memcpy(copy, px, size_t(w) * h * 2);
    }
    else
    {
        std::free(copy);
        copy = nullptr;
    }

    destroy(canvas);
    return copy;
}

Pic known(BYTE* paper)
{
    EnterCriticalSection(&g_cs);
    Paper* s = paper_find(paper);
    Pic p = s ? s->pic : no_pic;
    LeaveCriticalSection(&g_cs);
    return p;
}

Pic of_paper(BYTE* paper)
{
    Pic p = known(paper);

    if (p != no_pic || IsBadReadPtr(paper, 0x44))
        return p;

    int w = gfx3d::width(paper), h = gfx3d::height(paper);

    if (w <= 0 || h <= 0 || w > 4096 || h > 4096 || paper[gfx3d::bpp] != 16)
        return no_pic;

    u16* px = pixels_of(paper, w, h);

    if (!px)
        return no_pic;

    EnterCriticalSection(&g_cs);
    p = make(px, w, h);

    if (p != no_pic)
        paper_set(paper, p);

    LeaveCriticalSection(&g_cs);
    return p;
}

/*
 * Painted with its alpha channel (RTBMP 0x100), as this paint shows it: the
 * game rewrites the alpha of some pictures (the fog of war is one black strip
 * whose alpha changes), so it is taken at every such paint: the part shown
 * painted on black and on white. Gfx3D blends 4 pixels at a time with the 8
 * bit alpha (MMX) and the rest of a run with its upper 4 bits: known to about
 * a 565 step, from green: 63 * (256 - alpha) / 256.
 */
Pic of_alpha(Pic base, BYTE* paper, int cx, int cy, int vw, int vh)
{
    Picture* a = get(base);

    if (!a || vw <= 0 || vh <= 0 || cx < 0 || cy < 0 || cx + vw > a->w || cy + vh > a->h || !g_create_sbmp)
        return no_pic;

    int w = a->w, h = a->h;
    BYTE* black = g_create_sbmp(vw, vh);
    BYTE* white = g_create_sbmp(vw, vh);
    auto* levels = static_cast<u8*>(std::calloc(size_t(w) * h, 1));
    bool ok = black && white && levels && *reinterpret_cast<u16**>(black + gfx3d::pixels) &&
        *reinterpret_cast<u16**>(white + gfx3d::pixels);

    if (ok)
    {
        auto* pb = *reinterpret_cast<u16**>(black + gfx3d::pixels);
        auto* pw = *reinterpret_cast<u16**>(white + gfx3d::pixels);
        auto paint = reinterpret_cast<PaintShort>((*reinterpret_cast<void***>(paper))[0x10 / 4]);

        std::memset(pb, 0, size_t(vw) * vh * 2);
        std::memset(pw, 0xFF, size_t(vw) * vh * 2);
        {
            gfx3d::Own own;
            paint(paper, black, -cx, -cy, 0x100, nullptr);
            paint(paper, white, -cx, -cy, 0x100, nullptr);
        }

        for (int j = 0; j < vh && ok; j++)
        {
            for (int i = 0; i < vw && ok; i++)
            {
                u16 b = pb[j * vw + i], wh = pw[j * vw + i];
                u16 s = a->orig[(j + cy) * w + i + cx];
                int n;

                if (s == key565)
                    n = b == 0 && wh == 0xFFFF ? 0 : -1;
                else
                {
                    int dg = static_cast<int>((wh >> 5) & 63) - static_cast<int>((b >> 5) & 63);
                    n = dg < 0 ? -1 : 256 - (dg * 256 + 31) / 63;
                    n = n > 255 ? 255 : n < 0 ? 0 : n;
                }

                ok = n >= 0;
                levels[(j + cy) * w + i + cx] = static_cast<u8>(n);
            }
        }
    }

    if (black)
        destroy(black);

    if (white)
        destroy(white);

    if (!ok)
    {
        std::free(levels);
        return no_pic;
    }

    u32 hs = a->hash;

    for (int i = 0; i < w * h; i++)
        hs = (hs ^ levels[i]) * 16777619u;

    hs ^= 0xA1FA;

    EnterCriticalSection(&g_cs);
    int* slot;
    int found = by_hash(hs, w, h, true, &slot);
    u16* copy = found < 0 && slot ? static_cast<u16*>(std::malloc(size_t(w) * h * 2)) : nullptr;

    if (copy && (found = slot_new(size_t(w) * h * 3)) >= 0)
    {
        Picture& b = g_pic[found];

        std::memcpy(copy, a->orig, size_t(w) * h * 2);
        b.hash = hs;
        b.w = w;
        b.h = h;
        b.orig = copy;
        b.alpha = levels;
        b.state = orig;
        *slot = found + 1;
        slot_taken(found);
        copy = nullptr;
        levels = nullptr;
    }

    LeaveCriticalSection(&g_cs);
    std::free(copy);
    std::free(levels);
    return found >= 0 ? static_cast<Pic>(found) : no_pic;
}

void forget(BYTE* paper)
{
    EnterCriticalSection(&g_cs);
    paper_remove(paper);
    LeaveCriticalSection(&g_cs);
}

void drawn(Pic p)
{
    if (p >= g_n)
        return;

    g_pic[p].used = g_tick;
    InterlockedExchange(&g_pic[p].last, static_cast<LONG>(seq_now()));

    if (g_pic[p].state == stream)
        ask(p);
}

void hd_ready_wait(Picture* a, LONG s)
{
    WaitOnAddress(&a->state, &s, sizeof(s), INFINITE);
}

bool hd_ready(Pic p)
{
    Picture* a = get(p);

    for (;;)
    {
        LONG s = a ? a->state : static_cast<LONG>(orig);

        switch (s)
        {
        case decoded:
            return a->hd != nullptr;

        case stream:
        case queued:
        case uploaded:
            if (!a->pak)
                return false;

            if (InterlockedCompareExchange(&a->state, loading, s) == s)
                pak_load(*a);

            break;

        case loading:
            hd_ready_wait(a, s);
            break;

        default:
            return false;
        }
    }
}

void hd_uploaded(Pic p)
{
    Picture* a = get(p);

    if (a && a->pak && a->state == decoded)
    {
        std::free(a->hd);
        a->hd = nullptr;
        InterlockedExchange(&a->state, uploaded);
    }
}

void hd_unusable(Pic p)
{
    Picture* a = get(p);

    if (a && a->state == decoded && InterlockedCompareExchange(&a->state, failed, decoded) == decoded)
    {
        std::free(a->hd);
        a->hd = nullptr;
    }
}

void hd_gone(Pic p, u16 gen)
{
    Picture* a = get(p);

    if (a && a->gen == gen)
        InterlockedCompareExchange(&a->state, stream, uploaded);
}
void collect()
{
    LONG tick = ++g_tick;

    if (tick % 64)
        return;

    EnterCriticalSection(&g_cs);

    bool full = (g_n - g_free_n >= max_pictures * 3 / 4 && g_free_n < max_pictures / 8) || g_bytes > max_bytes / 4 * 3;

    if (!full)
    {
        LeaveCriticalSection(&g_cs);
        return;
    }

    u32 done = seq_done();
    int n = 0;

    for (int i = 0; i < g_n; i++)
    {
        Picture& a = g_pic[i];

        LONG s = a.state;

        /*
         * One being read is let go another time; the loaders let go of one let
         * go while asked for. One drawn by an operation done after its chunk (a
         * routed one, at the frame's end) was drawn this frame: never as old as
         * age.
         */
        if (!a.orig || g_holders[i] || s == loading || tick - a.used < age || static_cast<u32>(a.last) > done ||
            InterlockedCompareExchange(&a.state, failed, s) != s)
            continue;

        std::free(a.orig);
        std::free(a.alpha);
        std::free(a.hd);
        g_bytes -= a.bytes;
        a.orig = nullptr;
        a.alpha = nullptr;
        a.hd = nullptr;
        g_free[g_free_n++] = i;
        n++;
    }

    /* the pictures by their pixels: those let go out */
    static int old[hash_slots];

    std::memcpy(old, g_by_hash, sizeof(old));
    std::memset(g_by_hash, 0, sizeof(g_by_hash));

    for (int e : old)
    {
        if (!e || !g_pic[e - 1].orig)
            continue;

        u32 s = g_pic[e - 1].hash * 2654435761u >> 17;
        int k = 0;

        while (g_by_hash[(s + k) & (hash_slots - 1)])
            k++;

        g_by_hash[(s + k) & (hash_slots - 1)] = e;
    }

    LeaveCriticalSection(&g_cs);
    poqhd_log("draw: %d pictures let go, %d kept (%d MB)\n", n, count(), static_cast<int>(g_bytes >> 20));
}

void set_scale(int k)
{
    g_scale = k;
}

void set_max_texture(int n)
{
    g_max_tex = n;
}

int pak_scale(const Picture& a)
{
    int s = std::min<int>(g_scale, std::max<int>(a.pak_native, 1));

    return std::clamp(g_max_tex / std::max({ a.w, a.h, 1 }), 1, s);
}

}

using namespace draw;
using namespace draw::pictures;

/* a picture's pixels as Gfx3D paints it on the key colour (malloc), NULL: none; and their hash: the redrawn pictures' names */
extern "C" WORD* poqhd_picture_pixels(BYTE* paper, int w, int h)
{
    return draw::pictures::pixels_of(paper, w, h);
}

extern "C" DWORD poqhd_picture_hash(const WORD* px, int w, int h)
{
    return draw::pictures::hash(px, w, h);
}

extern "C" void poqhd_hdart_redrawn_file(DWORD hs, const char* png)
{
    if (!png || std::strlen(png) >= MAX_PATH)
        return;

    EnterCriticalSection(&g_cs);
    OwnFile* f = const_cast<OwnFile*>(file_find(hs));

    if (!f)
        f = &g_files[g_files_n++ % max_files];

    f->hash = hs;
    std::strcpy(f->path, png);

    /* the picture there is already gets it too */
    u32 s = hs * 2654435761u >> 17;

    for (int i = 0; i < hash_slots; i++)
    {
        int e = g_by_hash[(s + i) & (hash_slots - 1)];

        if (!e)
            break;

        Picture& a = g_pic[e - 1];

        if (a.hash == hs && a.state == orig && !a.pak)
        {
            a.state = loading;
            load_start(a);
        }
    }

    LeaveCriticalSection(&g_cs);
}

extern "C" DWORD poqhd_hdart_xbm_hash(void* data)
{
    BYTE* p = nullptr;

    if (!g_create_xbmp || !data || !g_create_xbmp(data, &p) || !p)
        return 0;

    int w = gfx3d::width(p), h = gfx3d::height(p);
    u16* px = w > 0 && h > 0 && w <= 2048 && h <= 2048 && p[gfx3d::bpp] == 16 ? pixels_of(p, w, h) : nullptr;
    DWORD hs = px ? draw::pictures::hash(px, w, h) : 0;

    std::free(px);
    destroy(p);
    return hs;
}

/*
 * RGBA (straight) reduced from sw x sh to dw x dh, each pixel the average of
 * the area it covers, its colour weighted by alpha (a see-through pixel's
 * colour does not show at the edges). Row by row.
 */
extern "C" BYTE* poqhd_rgba_reduce(const BYTE* src, int sw, int sh, int dw, int dh)
{
    auto* acc = static_cast<float*>(std::malloc(size_t(dw) * 8 * sizeof(float)));
    auto* out = static_cast<BYTE*>(std::malloc(size_t(dw) * dh * 4));

    if (!acc || !out)
    {
        std::free(acc);
        std::free(out);
        return nullptr;
    }

    float fx = static_cast<float>(sw) / dw, fy = static_cast<float>(sh) / dh;

    for (int y = 0; y < dh; y++)
    {
        float ya = y * fy, yb = ya + fy;

        std::memset(acc, 0, size_t(dw) * 8 * sizeof(float));

        for (int j = static_cast<int>(ya); j < sh && j < yb; j++)
        {
            float wy = std::fmin(yb, j + 1.0f) - std::fmax(ya, static_cast<float>(j));
            const BYTE* row = src + size_t(j) * sw * 4;

            for (int x = 0; x < dw; x++)
            {
                float xa = x * fx, xb = xa + fx;
                float* q = acc + x * 8;

                for (int i = static_cast<int>(xa); i < sw && i < xb; i++)
                {
                    const BYTE* p = row + i * 4;
                    float w = (std::fmin(xb, i + 1.0f) - std::fmax(xa, static_cast<float>(i))) * wy, wa = w * p[3];

                    for (int c = 0; c < 3; c++)
                    {
                        q[c] += p[c] * wa;
                        q[4 + c] += p[c] * w;
                    }

                    q[3] += wa;
                }
            }
        }

        for (int x = 0; x < dw; x++)
        {
            const float* q = acc + x * 8;
            BYTE* o = out + (size_t(y) * dw + x) * 4;

            for (int c = 0; c < 3; c++)
                o[c] = static_cast<BYTE>(std::fmin(255.0f, (q[3] > 0.0f ? q[c] / q[3] : q[4 + c] / (fx * fy)) + 0.5f));

            o[3] = static_cast<BYTE>(std::fmin(255.0f, q[3] / (fx * fy) + 0.5f));
        }
    }

    std::free(acc);
    return out;
}
