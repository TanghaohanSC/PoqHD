/*
 * PoqHD sound: POQ.exe's own sound functions (docs/audio.md): the sounds with
 * a place on the map and its music player.
 */
#include "effects.hpp"
#include "mfx.hpp"
#include "streaming.hpp"
#include "poqhd.h"
#include "sound.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace sound
{

namespace
{

/* ---- sounds with a place ---- */

struct Point
{
    int x, y;
};

/*
 * In the original's 800 pixel wide view: a sound is at its full level up to
 * near, falls evenly from there and is not heard beyond far. Further views
 * hear as much further.
 */
constexpr float view_width = 800.0f;
constexpr float near_distance = 320.0f;
constexpr float far_distance = 1400.0f;

/* POQ.exe (build 8087562): the middle of the view, where the player listens */
constexpr DWORD rva_listener = 0x252C30;

/* how much wider than the original's the view around the listener is */
float view_scale(Point listener)
{
    return std::max(1.0f, static_cast<float>(listener.x) * 2.0f / view_width);
}

/* a sound's level at a distance, below 0: too far to be heard */
float level_at(float distance, float scale)
{
    const float d = std::max(distance / scale, near_distance);

    return d > far_distance ? -1.0f : effects::full_level * (far_distance - d) / (far_distance - near_distance);
}

struct Heard
{
    float level;
    std::optional<Direction> from;
};

/*
 * The view is a picture in front of the listener, as far as the original took
 * to pan a sound all the way to one side. Around no listener (0, 0: the
 * weather, a network game) there are distances only.
 */
Heard hear(Point listener, Point source)
{
    const float scale = view_scale(listener);
    const auto dx = static_cast<float>(source.x - listener.x), dy = static_cast<float>(source.y - listener.y);
    Heard h{ level_at(std::hypot(dx, dy), scale), std::nullopt };

    if (listener.x || listener.y)
        h.from = Direction{ dx / scale, -dy / scale, -(far_distance - near_distance) };

    return h;
}

BOOL __cdecl play_at(DWORD id, int mode, Point listener, Point source)
{
    const Heard h = hear(listener, source);
    Guard guard(g_lock);

    return h.level >= 0.0f && effects::play(id, false, mode == 1, h.level, h.from);
}

/* (the original left a sound that had gone too far at its last level) */
BOOL __cdecl adjust_at(DWORD id, Point listener, Point source)
{
    const Heard h = hear(listener, source);
    Guard guard(g_lock);

    return effects::adjust(id, h.level, h.from);
}

/* the looping sound of a kind of unit (a fire, a waterfall): the nearest one's level, -1 for one too far */
int __cdecl unit_level(int distance)
{
    const auto* listener = reinterpret_cast<const Point*>(reinterpret_cast<const BYTE*>(GetModuleHandleA(nullptr)) + rva_listener);

    return static_cast<int>(level_at(static_cast<float>(distance), view_scale(*listener)));
}

/*
 * 00069E91, in the loop over the units of a kind: esi this one's distance, edi
 * (and [ebp-14h]) how many are heard, [ebp-10h] the highest level so far. Its
 * level (which had the volume in it twice) asked of unit_level.
 */
bool patch_unit_level(BYTE* game)
{
    BYTE* at = game + 0x69E91;
    const BYTE was[] = { 0x81, 0xFE, 0x78, 0x05, 0x00, 0x00, 0x0F, 0x8F };     /* cmp esi, 1400; jg the next unit */
    BYTE code[] = {
        0x56,                               /* push esi */
        0xE8, 0, 0, 0, 0,                   /* call unit_level */
        0x83, 0xC4, 0x04,                   /* add esp, 4 */
        0x85, 0xC0,                         /* test eax, eax */
        0x0F, 0x88, 0, 0, 0, 0,             /* js 00069F66: the next unit */
        0x47,                               /* inc edi */
        0x89, 0x7D, 0xEC,                   /* mov [ebp-14h], edi */
        0x8B, 0x55, 0xF0,                   /* mov edx, [ebp-10h] */
        0xE9, 0, 0, 0, 0,                   /* jmp 00069F5C: edx = max(edx, eax) */
    };
    const auto branch = [&](size_t operand, const BYTE* to)
    {
        const auto rel = static_cast<int>(to - (at + operand + 4));
        std::memcpy(code + operand, &rel, sizeof(rel));
    };

    branch(2, reinterpret_cast<const BYTE*>(unit_level));
    branch(13, game + 0x69F66);
    branch(25, game + 0x69F5C);
    return std::memcmp(at, was, sizeof(was)) == 0 && poqhd_patch(at, code, sizeof(code));
}

/* ---- the music player: one object, only ever passed on to its functions ---- */

void* __cdecl player()
{
    return &g_tracks.music;
}

/* std::string (Visual C++): short texts in place, else a pointer */
struct GameString
{
    union
    {
        char in_place[16];
        const char* at;
    };
    DWORD size, capacity;

    const char* c_str() const { return capacity < sizeof(in_place) ? in_place : at; }
};

void __fastcall player_play(Track* track, void*, const GameString* path)
{
    Guard guard(g_lock);
    track->play(path->c_str());
}

void __fastcall player_stop(Track* track)
{
    Guard guard(g_lock);
    track->stop();
}

bool __fastcall player_playing(Track* track)
{
    Guard guard(g_lock);
    return track->playing();
}

void __fastcall player_gain(Track* track, void*, float gain)
{
    Guard guard(g_lock);
    track->gain(gain);
}

/* the functions' thunks and where they jump */
const struct
{
    DWORD thunk, target;
    void* fn;
} functions[] = {
    { 0x5C8B, 0x17B9C0, (void*)play_at },
    { 0x88E6, 0x17B830, (void*)adjust_at },
    { 0x7793, 0x17D0B0, (void*)player },
    { 0x7694, 0x17D260, (void*)player_play },
    { 0x43E5, 0x17D440, (void*)player_stop },
    { 0x2AAE, 0x17D1B0, (void*)player_playing },
    { 0x86ED, 0x17D400, (void*)player_gain },
};

}

}

extern "C" void sound_init()
{
    const HMODULE exe = GetModuleHandleA(nullptr);
    auto* game = reinterpret_cast<BYTE*>(exe);

    sound::take_mfx(exe);

    for (const auto& f : sound::functions)
    {
        if (!poqhd_patch_thunk(game, f.thunk, f.target, f.fn))
            poqhd_log("sound: unexpected code at %08lX\n", f.thunk);
    }

    if (!sound::patch_unit_level(game))
        poqhd_log("sound: unexpected code at 00069E91\n");

    sound::open();
}
