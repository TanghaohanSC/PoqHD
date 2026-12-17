#include "sound/engine.hpp"

#include "base/config.hpp"
#include "base/log.hpp"
#include "base/text.hpp"
#include "sound/sound.hpp"
#include "sound/streaming.hpp"

#include <wil/resource.h>

#include <array>
#include <atomic>
#include <thread>
#include <type_traits>

namespace sound
{

constinit std::mutex g_lock;
Extensions g_ext;

namespace
{

/* a source per voice of the game's library (2184), and the streams' */
constexpr ALCint max_sources = 2400;

/* AL_SOFTX_hold_on_disconnect: in OpenAL Soft 1.25.2, not yet in its headers */
constexpr ALenum AL_STOP_SOURCES_ON_DISCONNECT_SOFT = 0x19AB;

/*
 * OpenAL Soft puts 0.596 of a sound in front on each of two speakers. At this
 * gain its two channels are there as loud as without a direction: the game's
 * sounds in the middle of the view keep their level.
 */
constexpr float placed_gain = 0.84f;

struct Engine
{
    ALCdevice* device = nullptr;
    ALCcontext* context = nullptr;
    bool heard = false;
    bool quit = false;
    std::atomic<bool> device_changed = false;
    wil::unique_event_nothrow woken;
    std::thread thread;
};

Engine g;

using Attributes = std::array<ALCint, 5>;

Attributes attributes()
{
    return { ALC_MONO_SOURCES, max_sources, ALC_HRTF_SOFT, g_config.hrtf ? ALC_TRUE : ALC_FALSE, 0 };
}

void log_device()
{
    ALCint hrtf = 0, rate = 0;

    alcGetIntegerv(g.device, ALC_HRTF_SOFT, 1, &hrtf);
    alcGetIntegerv(g.device, ALC_FREQUENCY, 1, &rate);
    log_line("sound: {}, {} Hz, HRTF {}", alcGetString(g.device, ALC_ALL_DEVICES_SPECIFIER), rate, hrtf ? "on" : "off");
}

/* from a thread of OpenAL Soft's */
void ALC_APIENTRY system_event(ALCenum, ALCenum, ALCdevice*, ALCsizei, const ALCchar*, void*) noexcept
{
    g.device_changed = true;
    wake();
}

/* the system's default output is another one (headphones plugged in, a device gone): everything goes on there */
void follow_device()
{
    g.heard = g_ext.alcReopenDeviceSOFT(g.device, nullptr, attributes().data());

    if (g.heard)
        log_device();
    else
        log_line("sound: no output device");
}

/* false: an OpenAL Soft older than 1.25's */
bool load_extensions()
{
    const auto get = [](auto& fn, const char* name)
    {
        fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(alcGetProcAddress(nullptr, name));
        return fn != nullptr;
    };

    return get(g_ext.alcResetDeviceSOFT, "alcResetDeviceSOFT") && get(g_ext.alcReopenDeviceSOFT, "alcReopenDeviceSOFT")
        && get(g_ext.alcEventCallbackSOFT, "alcEventCallbackSOFT") && get(g_ext.alcEventControlSOFT, "alcEventControlSOFT")
        && get(g_ext.alGetSourcei64vSOFT, "alGetSourcei64vSOFT");
}

void run()
{
    for (;;)
    {
        bool reading = false;

        {
            Guard guard(g_lock);

            if (g.quit)
                return;

            if (g.device_changed.exchange(false))
                follow_device();

            reading = feed_tracks();
        }

        g.woken.wait(reading ? 50 : INFINITE);
    }
}

}

void open()
{
    Guard guard(g_lock);
    const std::filesystem::path dll = g_config.game / L"PoqHD\\soft_oal.dll";

    /* the import of soft_oal.dll is bound to it on the first call (a delayed import) */
    if (!LoadLibraryExW(dll.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32))
    {
        log_line("sound: {} not loaded ({}), no sound", utf8(dll.native()), GetLastError());
        return;
    }

    if (!load_extensions())
    {
        log_line("sound: {} is too old, no sound", utf8(dll.native()));
        return;
    }

    g.device = alcOpenDevice(nullptr);
    g.context = g.device ? alcCreateContext(g.device, attributes().data()) : nullptr;

    if (!g.context)
    {
        log_line("sound: no output device, no sound");

        if (g.device)
            alcCloseDevice(g.device);

        g.device = nullptr;
        return;
    }

    alcMakeContextCurrent(g.context);
    alDisable(AL_STOP_SOURCES_ON_DISCONNECT_SOFT);      /* what plays goes on on the next device */
    g.heard = true;
    log_device();

    g.woken.create();
    g.thread = std::thread(run);

    const ALCenum event = ALC_EVENT_TYPE_DEFAULT_DEVICE_CHANGED_SOFT;

    g_ext.alcEventCallbackSOFT(system_event, nullptr);
    g_ext.alcEventControlSOFT(1, &event, ALC_TRUE);
}

void close()
{
    {
        Guard guard(g_lock);

        if (!g.context)
            return;

        g_ext.alcEventCallbackSOFT(nullptr, nullptr);
        g.quit = true;
    }

    wake();
    g.thread.join();

    Guard guard(g_lock);

    stop_tracks();
    alcMakeContextCurrent(nullptr);
    alcDestroyContext(g.context);
    alcCloseDevice(g.device);
    g.context = nullptr;
    g.device = nullptr;
    log_line("sound: closed");
}

bool on()
{
    return g.context != nullptr;
}

bool heard()
{
    return g.heard;
}

void wake()
{
    g.woken.SetEvent();
}

void place(ALuint source, const std::optional<Direction>& from, float gain)
{
    const Direction d = from.value_or(Direction{});

    alSourcei(source, AL_SOURCE_RELATIVE, AL_TRUE);
    alSourcef(source, AL_ROLLOFF_FACTOR, 0.0f);         /* the level is the game's */
    alSourcei(source, AL_DIRECT_CHANNELS_SOFT, !from);
    alSourcei(source, AL_SOURCE_SPATIALIZE_SOFT, from.has_value());
    alSource3f(source, AL_POSITION, d.x, d.y, d.z);
    alSourcef(source, AL_GAIN, from ? gain * placed_gain : gain);
}

std::vector<int16_t> to_stereo(std::span<const int16_t> samples, unsigned channels)
{
    std::vector<int16_t> out;

    out.reserve(samples.size() / channels * 2);

    for (size_t i = 0; i + channels <= samples.size(); i += channels)
    {
        out.push_back(samples[i]);
        out.push_back(samples[i + (channels > 1)]);
    }

    return out;
}

void hrtf_apply()
{
    Guard guard(g_lock);

    if (!on())
        return;

    g_ext.alcResetDeviceSOFT(g.device, attributes().data());
    log_device();
}

}
