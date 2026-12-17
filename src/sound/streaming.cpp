/*
 * PoqHD sound: streams and tracks (streaming.hpp), and the videos' sound.
 */
#include "streaming.hpp"
#include "poqhd.h"
#include "poqhd_com.h"
#include "sound.h"

#include <algorithm>

namespace sound
{

Tracks& g_tracks = poqhd_static<Tracks>();

/* ---- Stream ---- */

bool Stream::open(int rate)
{
    close();

    if (!on())
        return false;

    alGetError();
    alGenSources(1, &source_);
    alGenBuffers(parts, buffers_.data());

    if (alGetError() != AL_NO_ERROR)
    {
        close();
        return false;
    }

    free_ = buffers_;
    free_count_ = parts;
    rate_ = rate;
    written_ = done_ = 0;
    place(source_, std::nullopt, gain_);
    return true;
}

void Stream::close()
{
    if (source_ && on())
    {
        alDeleteSources(1, &source_);
        alDeleteBuffers(parts, buffers_.data());
    }

    source_ = 0;
    buffers_ = {};
}

void Stream::gain(float g)
{
    gain_ = g;

    if (source_ && on())
        place(source_, std::nullopt, gain_);
}

/* the parts played taken back */
void Stream::collect()
{
    ALint played = 0;

    alGetSourcei(source_, AL_BUFFERS_PROCESSED, &played);

    for (; played > 0; played--)
    {
        ALuint buffer = 0;
        ALint bytes = 0;

        alSourceUnqueueBuffers(source_, 1, &buffer);
        alGetBufferi(buffer, AL_SIZE, &bytes);
        done_ += bytes / 4;
        free_[free_count_++] = buffer;
    }
}

bool Stream::room()
{
    if (!source_ || !on())
        return false;

    collect();
    return free_count_ > 0;
}

bool Stream::playing() const
{
    ALint state = AL_STOPPED;

    if (source_ && on())
        alGetSourcei(source_, AL_SOURCE_STATE, &state);

    return state == AL_PLAYING;
}

void Stream::write(std::span<const int16_t> samples)
{
    if (!room())
        return;

    /* run dry: started again with this part alone (a stopped source would play its queue from the start) */
    if (!playing())
        collect();

    const ALuint buffer = free_[--free_count_];

    alBufferData(buffer, AL_FORMAT_STEREO16, samples.data(), static_cast<ALsizei>(samples.size_bytes()), rate_);
    alSourceQueueBuffers(source_, 1, &buffer);
    written_ += static_cast<int64_t>(samples.size() / 2);

    if (!playing())
        alSourcePlay(source_);
}

int64_t Stream::played()
{
    if (!playing())
        return written_;

    /* the frame being mixed in the queue (32.32 fixed point), and how long until it is heard (ns) */
    ALint64SOFT at[2]{};

    g_ext.alGetSourcei64vSOFT(source_, AL_SAMPLE_OFFSET_LATENCY_SOFT, at);
    return std::max<int64_t>(done_ + (at[0] >> 32) - at[1] * rate_ / 1'000'000'000, 0);
}

/* ---- Track ---- */

bool Track::play(const char* path)
{
    stop();

    if (!on())
        return false;

    if (!drwav_init_file(&wav_, path, nullptr))
    {
        poqhd_log("sound: %s not played\n", path);
        return false;
    }

    open_ = out_.open(static_cast<int>(wav_.sampleRate));

    if (!open_)
    {
        drwav_uninit(&wav_);
        return false;
    }

    at_end_ = false;
    seconds_ = static_cast<int>(wav_.totalPCMFrameCount / wav_.sampleRate);
    poqhd_log("sound: playing %s (%d s)\n", path, seconds_);
    wake();
    return true;
}

void Track::stop()
{
    if (!open_)
        return;

    out_.close();
    drwav_uninit(&wav_);
    open_ = false;
}

bool Track::playing() const
{
    return open_ && (!at_end_ || out_.playing());
}

bool Track::read_part(bool loop)
{
    /* the queue holds one second */
    std::vector<int16_t> samples(wav_.sampleRate / Stream::parts * wav_.channels);
    const drwav_uint64 want = samples.size() / wav_.channels;
    drwav_uint64 got = drwav_read_pcm_frames_s16(&wav_, want, samples.data());

    if (got < want && loop && drwav_seek_to_pcm_frame(&wav_, 0))
        got += drwav_read_pcm_frames_s16(&wav_, want - got, samples.data() + got * wav_.channels);

    if (got == 0)
        return false;

    out_.write(to_stereo({ samples.data(), static_cast<size_t>(got * wav_.channels) }, wav_.channels));
    return true;
}

bool Track::feed(bool loop)
{
    if (!open_)
        return false;

    while (!at_end_ && out_.room())
        at_end_ = !read_part(loop);

    if (!playing())
        stop();

    return open_;
}

bool feed_tracks()
{
    const bool music = g_tracks.music.feed(g_poqhd.music_loop);
    const bool voice = g_tracks.voice.feed(false);

    return music || voice;
}

void stop_tracks()
{
    g_tracks.music.stop();
    g_tracks.voice.stop();
}

}

/* ---- the videos' sound (sound.h) ---- */

struct SoundStream
{
    sound::Stream out;
    unsigned channels;
};

extern "C"
{

SoundStream* sound_stream_open(int rate, int channels)
{
    sound::Guard guard(sound::g_lock);
    auto* s = new SoundStream{ .channels = static_cast<unsigned>(channels) };

    if (s->out.open(rate))
        return s;

    delete s;
    return nullptr;
}

BOOL sound_stream_room(SoundStream* s)
{
    sound::Guard guard(sound::g_lock);
    return s->out.room();
}

void sound_stream_write(SoundStream* s, const void* pcm, int bytes)
{
    const auto samples = sound::to_stereo({ static_cast<const int16_t*>(pcm), bytes / sizeof(int16_t) }, s->channels);
    sound::Guard guard(sound::g_lock);

    s->out.write(samples);
}

LONGLONG sound_stream_played(SoundStream* s)
{
    sound::Guard guard(sound::g_lock);
    return s->out.played();
}

BOOL sound_stream_busy(SoundStream* s)
{
    sound::Guard guard(sound::g_lock);
    return sound::heard() && s->out.playing();
}

void sound_stream_close(SoundStream* s)
{
    if (!s)
        return;

    sound::Guard guard(sound::g_lock);

    s->out.close();
    delete s;
}

}
