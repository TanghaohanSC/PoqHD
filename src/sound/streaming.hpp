/*
 * What is too long to keep whole, played while it is read or
 * decoded. With the engine's lock held (engine.hpp).
 */
#pragma once

#include "sound/engine.hpp"

#include <dr_wav.h>

#include <array>
#include <filesystem>

namespace sound
{

/* stereo samples written part by part and played one after another */
class Stream
{
public:
    static constexpr int parts = 16;

    bool open(int rate);
    void close();
    void gain(float g);

    bool room();                                        /* another part can be written */
    void write(std::span<const int16_t> samples);       /* one part (there is room); playing starts with the first */
    int64_t played();                                   /* frames heard since open */
    bool playing() const;                               /* what was written is not at its end */

private:
    void collect();

    ALuint source_ = 0;
    std::array<ALuint, parts> buffers_{};
    std::array<ALuint, parts> free_{};
    int free_count_ = 0;
    int rate_ = 0;
    float gain_ = 1.0f;
    int64_t written_ = 0;   /* frames */
    int64_t done_ = 0;      /* the frames of the parts played and taken back */
};

/* a WAV file played by the engine's thread */
class Track
{
public:
    bool play(const std::filesystem::path& file);
    void stop();
    bool playing() const;
    void gain(float g) { out_.gain(g); }
    int seconds() const { return seconds_; }            /* the whole seconds of the last file played, -1: none */

    /* the engine's thread: reads on, from the start again at the end if loop; false: nothing to read */
    bool feed(bool loop);

private:
    bool read_part(bool loop);

    Stream out_;
    drwav wav_{};
    bool open_ = false;     /* from play to the end heard */
    bool at_end_ = false;   /* all of it read */
    int seconds_ = -1;
};

struct Tracks
{
    Track music;
    Track voice;        /* the dialogues and the chapters' narration */
};

extern Tracks g_tracks;

bool feed_tracks();
void stop_tracks();

}
