/*
 * PoqHD sound: the effects of snd.lib (effects.hpp).
 */
#include "effects.hpp"
#include "poqhd.h"
#include "poqhd_com.h"

#include <dr_wav.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <memory>
#include <string_view>
#include <unordered_map>

namespace sound::effects
{

namespace
{

/* snd.lib: a header, the boxes, the waves' headers, the waves (whole WAV files, one after another) */
struct FileHeader
{
    uint32_t version;       /* 2 */
    char copyright[0x100];
    uint32_t boxes, waves;
    char reserved[0x100];
};

struct FileBox
{
    uint32_t voices;        /* 0: one */
    char name[0x80];        /* GBK */
    char waves[5][0x104];   /* names of waves; empty: none */
};

struct FileWave
{
    char name[0x104];
    uint32_t size, offset;  /* offset: after the headers */
};

static_assert(sizeof(FileHeader) == 0x20C && sizeof(FileBox) == 0x598 && sizeof(FileWave) == 0x10C);

struct Wave
{
    uint32_t offset, size;  /* in the file */
    ALuint buffer = 0;      /* read when first played */
};

struct Voice
{
    ALuint source = 0;      /* made when first played */
    float level = 0.0f;
    std::optional<Direction> from;
};

struct Box
{
    std::vector<Voice> voices;
    std::vector<Wave*> waves;
    size_t next = 0;        /* the voice */
};

struct Closer
{
    void operator()(FILE* f) const { fclose(f); }
};

struct Library
{
    std::unique_ptr<FILE, Closer> file;
    std::vector<Wave> waves;
    std::vector<Box> boxes;
    int volume = 100;
};

Library& g = poqhd_static<Library>();

template <class T> bool read(T* to, size_t n)
{
    return fread(to, sizeof(T), n, g.file.get()) == n;
}

/* a fixed field of the file, up to its zero */
template <size_t N> std::string_view text(const char (&field)[N])
{
    return { field, strnlen(field, N) };
}

Box* find(uint32_t box)
{
    return on() && box < g.boxes.size() ? &g.boxes[box] : nullptr;
}

bool playing(const Voice& v)
{
    ALint state = AL_STOPPED;

    if (v.source)
        alGetSourcei(v.source, AL_SOURCE_STATE, &state);

    return state == AL_PLAYING;
}

/* a level of 100 at volume 100 is 0 dB, 0 is -40 dB: the game's volume counted once */
void apply(const Voice& v)
{
    const float gain = v.level < 0.0f || g.volume == 0 ? 0.0f
        : std::pow(10.0f, (v.level * static_cast<float>(g.volume) / 100.0f - 100.0f) * 0.4f / 20.0f);

    place(v.source, v.from, gain);
}

bool read_wave(Wave& w)
{
    std::vector<std::byte> data(w.size);
    unsigned channels = 0, rate = 0;
    drwav_uint64 frames = 0;

    if (_fseeki64(g.file.get(), w.offset, SEEK_SET) != 0 || !read(data.data(), data.size()))
        return false;

    drwav_int16* samples = drwav_open_memory_and_read_pcm_frames_s16(data.data(), data.size(), &channels, &rate, &frames, nullptr);

    if (!samples)
        return false;

    const auto stereo = to_stereo({ samples, static_cast<size_t>(frames * channels) }, channels);

    drwav_free(samples, nullptr);
    alGenBuffers(1, &w.buffer);
    alBufferData(w.buffer, AL_FORMAT_STEREO16, stereo.data(), static_cast<ALsizei>(stereo.size() * sizeof(int16_t)), static_cast<ALsizei>(rate));
    return true;
}

}

bool load(const char* path)
{
    FileHeader header{};

    g.file.reset(fopen(path, "rb"));

    if (!g.file || !read(&header, 1) || header.version != 2)
    {
        poqhd_log("sound: %s %s\n", path, g.file ? "is not a sound library" : "not found");
        return false;
    }

    std::vector<FileBox> boxes(header.boxes);
    std::vector<FileWave> waves(header.waves);

    if (!read(boxes.data(), boxes.size()) || !read(waves.data(), waves.size()))
    {
        poqhd_log("sound: %s is cut short\n", path);
        return false;
    }

    const auto data = static_cast<uint32_t>(_ftelli64(g.file.get()));
    std::unordered_map<std::string_view, Wave*> by_name;

    g.waves.reserve(waves.size());

    for (const FileWave& w : waves)
    {
        g.waves.push_back({ .offset = data + w.offset, .size = w.size });
        by_name.try_emplace(text(w.name), &g.waves.back());
    }

    g.boxes.resize(boxes.size());

    for (size_t i = 0; i < boxes.size(); i++)
    {
        g.boxes[i].voices.resize(std::max(boxes[i].voices, 1u));

        for (const auto& name : boxes[i].waves)
        {
            if (const auto w = by_name.find(text(name)); name[0] && w != by_name.end())
                g.boxes[i].waves.push_back(w->second);
        }
    }

    poqhd_log("sound: %s, %zu sounds\n", path, static_cast<size_t>(std::ranges::count_if(g.boxes, [](const Box& b) { return !b.waves.empty(); })));
    return true;
}

bool play(uint32_t box, bool force, bool loop, float level, const std::optional<Direction>& from)
{
    Box* b = find(box);

    if (!b || b->waves.empty())
        return false;

    Voice& v = b->voices[b->next];
    Wave& w = *b->waves[b->next % b->waves.size()];

    if ((!force && playing(v)) || (!w.buffer && !read_wave(w)))
        return false;

    if (v.source)
        alSourceStop(v.source);
    else
        alGenSources(1, &v.source);

    v.level = level;
    v.from = from;
    apply(v);
    alSourcei(v.source, AL_BUFFER, static_cast<ALint>(w.buffer));
    alSourcei(v.source, AL_LOOPING, loop);
    alSourcePlay(v.source);
    b->next = (b->next + 1) % b->voices.size();
    return true;
}

bool adjust(uint32_t box, float level, const std::optional<Direction>& from)
{
    Box* b = find(box);

    if (!b)
        return false;

    for (Voice& v : b->voices)
    {
        if (playing(v))
        {
            v.level = level;
            v.from = from;
            apply(v);
        }
    }

    return true;
}

void stop(uint32_t box)
{
    if (Box* b = find(box))
    {
        for (const Voice& v : b->voices)
        {
            if (v.source)
                alSourceStop(v.source);
        }
    }
}

void stop_all()
{
    for (uint32_t i = 0; i < g.boxes.size(); i++)
        stop(i);
}

void set_volume(int volume)
{
    g.volume = std::clamp(volume, 0, 100);

    if (!on())
        return;

    for (const Box& b : g.boxes)
    {
        for (const Voice& v : b.voices)
        {
            if (v.source)
                apply(v);
        }
    }
}

int volume()
{
    return g.volume;
}

}
