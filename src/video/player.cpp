#include "video/player.hpp"

#include "base/com.hpp"
#include "base/log.hpp"
#include "base/text.hpp"
#include "draw/ops.hpp"
#include "sound/sound.hpp"
#include "video/video.hpp"

#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <wil/resource.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <mutex>
#include <optional>
#include <span>
#include <thread>

namespace video
{

namespace
{

using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
using Time = std::chrono::duration<std::int64_t, std::ratio<1, 10'000'000>>;       /* Media Foundation's */

constexpr DWORD video_stream = static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM);
constexpr DWORD audio_stream = static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM);
constexpr DWORD patience = 5000;        /* ms, for the thread to open a file or to stop */

/* its two DLLs are imported on the first call: they are there first (not on Windows N) */
bool available()
{
    static const bool there = [] {
        const bool loaded = LoadLibraryExW(L"mfplat.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32) &&
            LoadLibraryExW(L"mfreadwrite.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32) && SUCCEEDED(MFStartup(MF_VERSION));

        log_line("video: Media Foundation {}", loaded ? "available" : "not available, the original videos are played");
        return loaded;
    }();

    return there;
}

/* a piece of a stream decoded, its data there as long as it is held */
struct Sample
{
    Sample() = default;
    Sample(const Sample&) = delete;

    ~Sample()
    {
        if (!data.empty())
            buffer->Unlock();
    }

    com_ptr<IMFMediaBuffer> buffer;
    std::span<const BYTE> data;
    Time time;
};

struct Picture : Frame
{
    Picture(const Frame& frame, std::unique_ptr<const Sample> sample) : Frame(frame), sample(std::move(sample)) {}

    std::unique_ptr<const Sample> sample;       /* whose its pixels are */
};

/* the decoders' output in a format; null: the stream can not be given in it */
com_ptr<IMFMediaType> output_of(IMFSourceReader* reader, DWORD stream, const GUID& major, const GUID& format)
{
    com_ptr<IMFMediaType> type, full;

    if (FAILED(MFCreateMediaType(type.put())) || FAILED(type->SetGUID(MF_MT_MAJOR_TYPE, major)) || FAILED(type->SetGUID(MF_MT_SUBTYPE, format)) ||
        (major == MFMediaType_Audio && FAILED(type->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16))) ||
        FAILED(reader->SetCurrentMediaType(stream, nullptr, type.get())) || FAILED(reader->GetCurrentMediaType(stream, full.put())))
        return nullptr;

    return full;
}

/* what is shown, and whose it is */
std::mutex g_lock;
std::shared_ptr<const Frame> g_frame;
const void* g_showing;

}

struct Playback::State
{
    explicit State(std::filesystem::path file) : file(std::move(file)) {}

    const std::filesystem::path file;
    wil::unique_event_nothrow opened, ended;
    bool playable = false;              /* known once it is opened */
    std::atomic<bool> stopped = false;

    void run();

private:
    bool open();
    void loop();
    void show(std::unique_ptr<const Sample> sample);
    void queue_sound();
    Time now();
    std::unique_ptr<const Sample> read(DWORD stream);

    com_ptr<IMFSourceReader> reader;
    Frame picture = {};                 /* of its pictures all but the pixels */
    int rate = 0;
    std::optional<sound::VideoSound> sound;
    bool sound_read = false;            /* all of it */
    Time heard = {};                    /* the sound's position, and since when it is that */
    Clock::time_point since;
};

bool Playback::State::open()
{
    com_ptr<IMFAttributes> attributes;

    if (FAILED(MFCreateAttributes(attributes.put(), 1)))
        return false;

    /* the decoder's NV12 is given as RGB32 */
    attributes->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);

    if (HRESULT hr = MFCreateSourceReaderFromURL(file.c_str(), attributes.get(), reader.put()); FAILED(hr))
    {
        log_line("video: {} can not be opened ({:08X})", utf8(file.native()), static_cast<unsigned>(hr));
        return false;
    }

    reader->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_ALL_STREAMS), FALSE);
    reader->SetStreamSelection(video_stream, TRUE);
    reader->SetStreamSelection(audio_stream, TRUE);

    if (auto type = output_of(reader.get(), video_stream, MFMediaType_Video, MFVideoFormat_RGB32))
    {
        UINT32 w = 0, h = 0;

        MFGetAttributeSize(type.get(), MF_MT_FRAME_SIZE, &w, &h);

        const int stride = static_cast<int>(MFGetAttributeUINT32(type.get(), MF_MT_DEFAULT_STRIDE, w * 4));

        picture = { nullptr, std::abs(stride), stride < 0, static_cast<int>(w), static_cast<int>(h) };
    }

    unsigned channels = 0;

    if (auto type = output_of(reader.get(), audio_stream, MFMediaType_Audio, MFAudioFormat_PCM))
    {
        rate = static_cast<int>(MFGetAttributeUINT32(type.get(), MF_MT_AUDIO_SAMPLES_PER_SECOND, 0));
        channels = MFGetAttributeUINT32(type.get(), MF_MT_AUDIO_NUM_CHANNELS, 0);
    }

    const bool shown = picture.w > 0 && picture.h > 0;

    if (shown && rate > 0 && channels > 0 && !sound.emplace(rate, channels))
        sound.reset();

    log_line("video: {} {}x{}{}, audio {} Hz x{}", utf8(file.native()), picture.w, picture.h, shown ? "" : " (no pictures: the original is played)",
        rate, channels);
    return shown;
}

/* null: the stream is at its end */
std::unique_ptr<const Sample> Playback::State::read(DWORD stream)
{
    for (;;)
    {
        auto result = std::make_unique<Sample>();
        com_ptr<IMFSample> sample;
        DWORD index, flags = 0, size = 0;
        LONGLONG time = 0;
        BYTE* data;

        if (FAILED(reader->ReadSample(stream, 0, &index, &flags, &time, sample.put())) || flags & MF_SOURCE_READERF_ENDOFSTREAM)
            return nullptr;

        /* (a gap in the stream, or its format changes) */
        if (!sample)
            continue;

        if (FAILED(sample->ConvertToContiguousBuffer(result->buffer.put())) || FAILED(result->buffer->Lock(&data, nullptr, &size)))
            return nullptr;

        result->data = { data, size };
        result->time = Time(time);
        return result;
    }
}

void Playback::State::show(std::unique_ptr<const Sample> sample)
{
    if (sample->data.size() < static_cast<size_t>(picture.pitch) * picture.h)
        return;

    Frame frame = picture;

    frame.pixels = sample->data.data();

    auto now = std::make_shared<const Picture>(frame, std::move(sample));

    {
        std::lock_guard lock(g_lock);

        /* one closed that has not ended yet shows nothing more */
        if (g_showing != this)
            return;

        g_frame = std::move(now);
    }

    /* the game shows nothing while a video plays */
    draw::wake();
}

void Playback::State::queue_sound()
{
    while (!sound_read && sound->room())
    {
        if (auto sample = read(audio_stream))
            sound->write({ reinterpret_cast<const std::int16_t*>(sample->data.data()), sample->data.size() / sizeof(std::int16_t) });
        else
            sound_read = true;
    }
}

/* the sound's position; where it stands still (no sound, or it ended before the pictures) the time goes on from there */
Time Playback::State::now()
{
    const auto time = Clock::now();

    if (sound)
        if (const Time position(sound->played() * Time::period::den / rate); position != heard)
        {
            heard = position;
            since = time;
        }

    const auto still = std::chrono::duration_cast<Time>(time - since);

    return !sound || still > 200ms ? heard + still : heard;
}

void Playback::State::loop()
{
    std::unique_ptr<const Sample> next;
    bool pictures_read = false;

    since = Clock::now();

    while (!stopped)
    {
        if (sound)
            queue_sound();

        if (!next && !pictures_read)
        {
            next = read(video_stream);
            pictures_read = !next;
        }

        if (next && now() >= next->time)
        {
            show(std::move(next));
            continue;
        }

        if (pictures_read && !(sound && sound->busy()))
            break;

        std::this_thread::sleep_for(2ms);
    }
}

void Playback::State::run()
{
    const auto com = wil::CoInitializeEx_failfast(COINIT_MULTITHREADED);

    playable = open();
    opened.SetEvent();

    if (playable)
        loop();

    sound.reset();
    reader.reset();

    {
        std::lock_guard lock(g_lock);

        if (g_showing == this)
            g_frame.reset();
    }

    draw::wake();
    ended.SetEvent();
}

std::shared_ptr<const Frame> frame()
{
    std::lock_guard lock(g_lock);
    return g_frame;
}

/* ---- Playback ---- */

Playback::Playback(std::shared_ptr<State> state) : state(std::move(state))
{
}

std::unique_ptr<Playback> Playback::start(const std::filesystem::path& file)
{
    if (!available())
        return nullptr;

    auto state = std::make_shared<State>(file);

    if (FAILED(state->opened.create(wil::EventOptions::ManualReset)) || FAILED(state->ended.create(wil::EventOptions::ManualReset)))
        return nullptr;

    {
        std::lock_guard lock(g_lock);
        g_showing = state.get();
    }

    std::thread([state] { state->run(); }).detach();

    std::unique_ptr<Playback> playback(new Playback(state));

    return state->opened.wait(patience) && state->playable ? std::move(playback) : nullptr;
}

Playback::~Playback()
{
    stop();

    std::lock_guard lock(g_lock);

    if (g_showing == state.get())
    {
        g_showing = nullptr;
        g_frame.reset();
    }
}

bool Playback::playing() const
{
    return !state->ended.is_signaled();
}

void Playback::stop()
{
    state->stopped = true;

    if (!state->ended.wait(patience))
        log_line("video: {} does not stop, left to end by itself", utf8(state->file.native()));
}

}
