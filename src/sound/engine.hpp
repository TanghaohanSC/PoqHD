/*
 * PoqHD sound: the OpenAL Soft device and context everything plays on
 * (docs/audio.md). OpenAL Soft is PoqHD\soft_oal.dll, loaded when the engine
 * starts: its functions (al.h, alc.h, alext.h) are called only while on() is
 * true.
 *
 * Every sound is kept as two channels of 16 bit samples, so that one wave can
 * be heard both ways (place): as it is, or from a direction.
 */
#pragma once

#include <AL/alext.h>

#include <cstdint>
#include <mutex>
#include <optional>
#include <span>
#include <vector>

namespace sound
{

/* held around every use of the engine: the game's thread, a video's and the engine's own */
extern constinit std::mutex g_lock;
using Guard = std::lock_guard<std::mutex>;

void open();
void close();               /* for good: nothing is heard after it */

/* with the lock held */
bool on();                  /* sounds can be made and played */
bool heard();               /* ... on an output device: false while the system has none */

/* the functions of OpenAL Soft's extensions */
struct Extensions
{
    LPALCRESETDEVICESOFT alcResetDeviceSOFT;
    LPALCREOPENDEVICESOFT alcReopenDeviceSOFT;
    LPALCEVENTCALLBACKSOFT alcEventCallbackSOFT;
    LPALCEVENTCONTROLSOFT alcEventControlSOFT;
    LPALGETSOURCEI64VSOFT alGetSourcei64vSOFT;
};

extern Extensions g_ext;

/* the engine's thread woken: there is a track to read (streaming.hpp) */
void wake();

/* where a sound comes from: x to the right, y up, z towards the listener */
struct Direction
{
    float x, y, z;
};

/*
 * source at gain (1: the samples as they are), from a direction (its channels
 * together, through the HRTF when that is on) or, without one, its channels
 * straight to the left and right outputs
 */
void place(ALuint source, const std::optional<Direction>& from, float gain);

/* samples of any number of channels as left, right, left, right... */
std::vector<int16_t> to_stereo(std::span<const int16_t> samples, unsigned channels);

}
