/*
 * PoqHD sound: what POQ.exe imports of Mfx.dll, the game's sound library
 * (docs/audio.md). The game calls PoqHD's functions instead.
 *
 * Left to Mfx is only the constructor of its configuration, which POQ.exe
 * fills itself.
 */
#include "mfx.hpp"
#include "effects.hpp"
#include "streaming.hpp"
#include "poqhd.h"

namespace sound
{

namespace
{

/* the configuration POQ.exe builds the library with, as far as it is used */
struct MfxConfig
{
    BYTE other[0x134];
    int volume;
    int silence;            /* dB */
    char library[MAX_PATH];
};

constexpr int mode_loop = 1;

HRESULT __cdecl build(const MfxConfig* config)
{
    Guard guard(g_lock);

    effects::set_volume(config->volume);
    return effects::load(config->library) ? S_OK : E_FAIL;
}

void __cdecl release()
{
    close();
}

/* a button's click */
HRESULT __cdecl snd_play(DWORD id, int force, int mode)
{
    Guard guard(g_lock);
    return effects::play(id, force, mode == mode_loop, effects::full_level, std::nullopt) ? S_OK : E_FAIL;
}

/* the sounds with a place have their own functions (game.cpp): here it is always in the middle (pan 0) */
HRESULT __cdecl snd_play_ex(DWORD id, int force, DWORD level, int /* pan */, int mode, int /* volume_absolute */, int /* pan_absolute */)
{
    Guard guard(g_lock);
    return effects::play(id, force, mode == mode_loop, static_cast<float>(level), std::nullopt) ? S_OK : E_FAIL;
}

HRESULT __cdecl snd_adjust(DWORD id, DWORD level, int /* pan */, DWORD /* what: both */, int /* volume_absolute */, int /* pan_absolute */)
{
    Guard guard(g_lock);
    return effects::adjust(id, static_cast<float>(level), std::nullopt) ? S_OK : E_FAIL;
}

void __cdecl snd_stop(DWORD id)
{
    Guard guard(g_lock);

    if (id == ~0u)
        effects::stop_all();
    else
        effects::stop(id);
}

void __cdecl snd_set_volume(DWORD volume)
{
    Guard guard(g_lock);
    effects::set_volume(static_cast<int>(volume));
}

DWORD __cdecl snd_get_volume()
{
    Guard guard(g_lock);
    return static_cast<DWORD>(effects::volume());
}

/* POQ.exe neither fades nor loops a voice */
HRESULT __cdecl lwave_play(const char* path, int /* fade */, int /* loop */)
{
    Guard guard(g_lock);
    return g_tracks.voice.play(path) ? S_OK : E_FAIL;
}

HRESULT __cdecl lwave_stop(int /* fade */)
{
    Guard guard(g_lock);

    g_tracks.voice.stop();
    return S_OK;
}

/* (with no output device left a voice never ends: the dialogue goes on without it) */
BOOL __cdecl lwave_playing()
{
    Guard guard(g_lock);
    return heard() && g_tracks.voice.playing();
}

/* the whole seconds of the voice just played: the narration's text scrolls by it */
DWORD __cdecl lwave_seconds(const char*)
{
    Guard guard(g_lock);
    return static_cast<DWORD>(g_tracks.voice.seconds());
}

/* Mfx's players of videos and audio files: POQ.exe never plays anything with them */
BOOL __cdecl nothing_playing() { return FALSE; }
void __cdecl nothing_to_stop() {}
BOOL __cdecl not_handled(UINT, long) { return FALSE; }

struct Import
{
    const char* name;
    void* fn;
};

const Import imports[] = {
    { "?Mfx_Build@@YAJPAU__MFX_CONFIG@@@Z", (void*)build },
    { "?Mfx_Release@@YAXXZ", (void*)release },
    { "?Mfx_SND_Play@@YAJKHW4ENUM_MFX_PLAYMODE@@@Z", (void*)snd_play },
    { "?Mfx_SND_PlayEx@@YAJKHKHW4ENUM_MFX_PLAYMODE@@HH@Z", (void*)snd_play_ex },
    { "?Mfx_SND_Adjust@@YAJKKHKHH@Z", (void*)snd_adjust },
    { "?Mfx_SND_Stop@@YAXK@Z", (void*)snd_stop },
    { "?Mfx_SND_SetVolume@@YAXK@Z", (void*)snd_set_volume },
    { "?Mfx_SND_GetVolume@@YAKXZ", (void*)snd_get_volume },
    { "?Mfx_LWave_Play@@YAJPBDHH@Z", (void*)lwave_play },
    { "?Mfx_LWave_Stop@@YAJH@Z", (void*)lwave_stop },
    { "?Mfx_LWave_IsPlaying@@YAHXZ", (void*)lwave_playing },
    { "?Mfx_LWave_GetPlayTime@@YAKPBD@Z", (void*)lwave_seconds },
    { "?Mfx_VIDEO_IsPlaying@@YAHXZ", (void*)nothing_playing },
    { "?Mfx_VIDEO_Stop@@YAXXZ", (void*)nothing_to_stop },
    { "?Mfx_AF_IsPlaying@@YAHXZ", (void*)nothing_playing },
    { "?Mfx_AF_Stop@@YAXXZ", (void*)nothing_to_stop },
    { "?Mfx_HandelPlaybackEvent@@YAHIJ@Z", (void*)not_handled },
};

}

void take_mfx(HMODULE game)
{
    for (const auto& [name, fn] : imports)
    {
        if (!poqhd_patch_import(game, "Mfx.dll", name, fn))
            poqhd_log("sound: the game does not import %s\n", name);
    }
}

}
