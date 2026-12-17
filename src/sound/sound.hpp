/*
 * PoqHD's sound (docs/audio.md): everything the game plays, on one OpenAL
 * Soft device.
 */
#pragma once

#include <cstdint>
#include <memory>
#include <span>

namespace sound
{

/* the game's sound library (Mfx.dll) and its own sound functions taken over, the device opened */
void init();

/* headphone 3D sound (g_config.hrtf) changed: heard at once */
void hrtf_apply();

/* a video's sound: 16 bit samples written as they are decoded (any thread) */
class VideoSound
{
public:
    VideoSound(int rate, unsigned channels);
    ~VideoSound();

    explicit operator bool() const;                     /* it can be heard */
    bool room();                                        /* another part can be written */
    void write(std::span<const std::int16_t> samples);
    std::int64_t played();                              /* the frames heard so far */
    bool busy();                                        /* what was written is still being heard */

private:
    std::unique_ptr<class Stream> out;
    unsigned channels;
};

}
