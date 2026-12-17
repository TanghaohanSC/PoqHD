/*
 * PoqHD video player: Windows Media Foundation (built in on Windows 10/11)
 * decodes H.264 + AAC MP4 files, frames go to the Direct3D 11 renderer and
 * sound to waveOut, whose position is the playback clock.
 *
 * Only the few Media Foundation interfaces used are declared here (by vtable
 * slot), the SDK headers are not needed.
 */
#include <windows.h>
#include <mmsystem.h>
#include <string.h>
#include "core.h"
#include "poqhd.h"

/* --- Media Foundation, declared by hand ---------------------------------- */

#define MF_VERSION_ 0x00020070
#define MF_SOURCE_READER_ALL_STREAMS_ 0xFFFFFFFE
#define MF_SOURCE_READER_FIRST_VIDEO_STREAM_ 0xFFFFFFFC
#define MF_SOURCE_READER_FIRST_AUDIO_STREAM_ 0xFFFFFFFD
#define MF_SOURCE_READERF_ENDOFSTREAM_ 0x00000002

static const GUID MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING_ =
    { 0xfb394f3d, 0xccf1, 0x42ee, { 0xbb, 0xb3, 0xf9, 0xb8, 0x45, 0xd5, 0x68, 0x1d } };
static const GUID MF_MT_MAJOR_TYPE_ = { 0x48eba18e, 0xf8c9, 0x4687, { 0xbf, 0x11, 0x0a, 0x74, 0xc9, 0xf9, 0x6a, 0x8f } };
static const GUID MF_MT_SUBTYPE_ = { 0xf7e34c9a, 0x42e8, 0x4714, { 0xb7, 0x4b, 0xcb, 0x29, 0xd7, 0x2c, 0x35, 0xe5 } };
static const GUID MF_MT_FRAME_SIZE_ = { 0x1652c33d, 0xd6b2, 0x4012, { 0xb8, 0x34, 0x72, 0x03, 0x08, 0x49, 0xa3, 0x7d } };
static const GUID MF_MT_DEFAULT_STRIDE_ = { 0x644b4e48, 0x1e02, 0x4516, { 0xb0, 0xeb, 0xc0, 0x1c, 0xa9, 0xd4, 0x9a, 0xc6 } };
static const GUID MF_MT_AUDIO_NUM_CHANNELS_ = { 0x37e48bf5, 0x645e, 0x4c5b, { 0x89, 0xde, 0xad, 0xa9, 0xe2, 0x9b, 0x69, 0x6a } };
static const GUID MF_MT_AUDIO_SAMPLES_PER_SECOND_ = { 0x5faeeae7, 0x0290, 0x4c31, { 0x9e, 0x8a, 0xc5, 0x34, 0xf6, 0x8d, 0x9d, 0xba } };
static const GUID MF_MT_AUDIO_BITS_PER_SAMPLE_ = { 0xf2deb57f, 0x40fa, 0x4764, { 0xaa, 0x33, 0xed, 0x4f, 0x2d, 0x1f, 0xf6, 0x69 } };
static const GUID MFMediaType_Video_ = { 0x73646976, 0x0000, 0x0010, { 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71 } };
static const GUID MFMediaType_Audio_ = { 0x73647561, 0x0000, 0x0010, { 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71 } };
static const GUID MFVideoFormat_RGB32_ = { 0x00000016, 0x0000, 0x0010, { 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71 } };
static const GUID MFAudioFormat_PCM_ = { 0x00000001, 0x0000, 0x0010, { 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71 } };

/* vtable slots */
#define VT(obj, i) ((*(void***)(obj))[i])
#define UNK_RELEASE 2
#define ATTR_GETUINT32 7
#define ATTR_GETUINT64 8
#define ATTR_SETUINT32 21
#define ATTR_SETGUID 24
#define READER_SETSTREAMSELECTION 4
#define READER_GETCURRENTMEDIATYPE 6
#define READER_SETCURRENTMEDIATYPE 7
#define READER_READSAMPLE 9
#define SAMPLE_CONVERTTOCONTIGUOUSBUFFER 41
#define BUFFER_LOCK 3
#define BUFFER_UNLOCK 4

typedef HRESULT(WINAPI* MFSTARTUPPROC)(ULONG, DWORD);
typedef HRESULT(WINAPI* MFCREATEATTRIBUTESPROC)(void**, UINT32);
typedef HRESULT(WINAPI* MFCREATEMEDIATYPEPROC)(void**);
typedef HRESULT(WINAPI* MFCREATESOURCEREADERFROMURLPROC)(LPCWSTR, void*, void**);

typedef ULONG(WINAPI* RELEASEPROC)(void*);
typedef HRESULT(WINAPI* GETUINT32PROC)(void*, REFGUID, UINT32*);
typedef HRESULT(WINAPI* GETUINT64PROC)(void*, REFGUID, UINT64*);
typedef HRESULT(WINAPI* SETUINT32PROC)(void*, REFGUID, UINT32);
typedef HRESULT(WINAPI* SETGUIDPROC)(void*, REFGUID, REFGUID);
typedef HRESULT(WINAPI* SETSTREAMSELECTIONPROC)(void*, DWORD, BOOL);
typedef HRESULT(WINAPI* GETCURRENTMEDIATYPEPROC)(void*, DWORD, void**);
typedef HRESULT(WINAPI* SETCURRENTMEDIATYPEPROC)(void*, DWORD, DWORD*, void*);
typedef HRESULT(WINAPI* READSAMPLEPROC)(void*, DWORD, DWORD, DWORD*, DWORD*, LONGLONG*, void**);
typedef HRESULT(WINAPI* CONVERTPROC)(void*, void**);
typedef HRESULT(WINAPI* LOCKPROC)(void*, BYTE**, DWORD*, DWORD*);
typedef HRESULT(WINAPI* UNLOCKPROC)(void*);

static MFSTARTUPPROC p_MFStartup;
static MFCREATEATTRIBUTESPROC p_MFCreateAttributes;
static MFCREATEMEDIATYPEPROC p_MFCreateMediaType;
static MFCREATESOURCEREADERFROMURLPROC p_MFCreateSourceReaderFromURL;

static void com_release(void* p)
{
    if (p)
        ((RELEASEPROC)VT(p, UNK_RELEASE))(p);
}

/* --- state ----------------------------------------------------------------- */

#define AUDIO_BUFFERS 8

typedef struct
{
    WCHAR path[MAX_PATH];
    HANDLE thread;
    HANDLE opened;          /* set once the file is opened or not */
    volatile LONG open_ok;
    volatile LONG refs;     /* the player's and the thread's: the last one frees it */
    volatile LONG stop;
    volatile LONG ended;

    void* reader;
    int w, h, stride;
    int rate, channels;
    BOOL has_audio, has_video;

    HWAVEOUT wo;
    WAVEHDR hdr[AUDIO_BUFFERS];
    LONGLONG audio_pos;     /* last audio position seen, and when it changed */
    LONGLONG audio_qpc;
} PLAYBACK;

static CRITICAL_SECTION g_cs;
static BOOL g_ready;
static PLAYBACK* g_current;

/* the frame shown, BGRX */
static DWORD* g_frame;
static int g_frame_w, g_frame_h;
static DWORD g_frame_serial;
static BOOL g_frame_active;

BOOL poqhd_mf_available()
{
    static int state = -1;

    if (state >= 0)
        return state;

    HMODULE plat = LoadLibraryA("mfplat.dll");
    HMODULE rw = LoadLibraryA("mfreadwrite.dll");

    p_MFStartup = plat ? (MFSTARTUPPROC)GetProcAddress(plat, "MFStartup") : NULL;
    p_MFCreateAttributes = plat ? (MFCREATEATTRIBUTESPROC)GetProcAddress(plat, "MFCreateAttributes") : NULL;
    p_MFCreateMediaType = plat ? (MFCREATEMEDIATYPEPROC)GetProcAddress(plat, "MFCreateMediaType") : NULL;
    p_MFCreateSourceReaderFromURL = rw ? (MFCREATESOURCEREADERFROMURLPROC)GetProcAddress(rw, "MFCreateSourceReaderFromURL") : NULL;

    state = p_MFStartup && p_MFCreateAttributes && p_MFCreateMediaType && p_MFCreateSourceReaderFromURL &&
        SUCCEEDED(p_MFStartup(MF_VERSION_, 0));

    if (!g_ready)
    {
        InitializeCriticalSection(&g_cs);
        g_ready = TRUE;
    }

    poqhd_log("video: Media Foundation %s\n", state ? "available" : "not available (videos use the original player)");
    return state;
}

/* --- renderer side ---------------------------------------------------------- */

/* the current video frame for the renderer; FALSE when no video is playing */
BOOL poqhd_mf_frame(DWORD** pixels, int* w, int* h, DWORD* serial)
{
    if (!g_ready)
        return FALSE;

    EnterCriticalSection(&g_cs);
    BOOL active = g_frame_active && g_frame;
    *pixels = g_frame;
    *w = g_frame_w;
    *h = g_frame_h;
    *serial = g_frame_serial;
    LeaveCriticalSection(&g_cs);
    return active;
}

void poqhd_mf_frame_lock() { EnterCriticalSection(&g_cs); }
void poqhd_mf_frame_unlock() { LeaveCriticalSection(&g_cs); }

static void publish_frame(PLAYBACK* pb, const BYTE* src)
{
    EnterCriticalSection(&g_cs);

    /* a playback closed while still ending shows nothing more */
    if (g_current != pb)
    {
        LeaveCriticalSection(&g_cs);
        return;
    }

    if (g_frame_w != pb->w || g_frame_h != pb->h || !g_frame)
    {
        free(g_frame);
        g_frame = malloc((size_t)pb->w * pb->h * 4);
        g_frame_w = pb->w;
        g_frame_h = pb->h;
    }

    if (g_frame)
    {
        int stride = pb->stride ? pb->stride : pb->w * 4;
        const BYTE* row = stride < 0 ? src + (size_t)(-stride) * (pb->h - 1) : src;

        for (int y = 0; y < pb->h; y++, row += stride)
            memcpy(g_frame + (size_t)y * pb->w, row, (size_t)pb->w * 4);

        g_frame_serial++;
        g_frame_active = TRUE;
    }

    LeaveCriticalSection(&g_cs);

    /* the game does not flip during videos: wake the renderer */
    ReleaseSemaphore(g_ddraw.render.sem, 1, NULL);
}

/* --- playback --------------------------------------------------------------- */

static BOOL setup_reader(PLAYBACK* pb)
{
    void* attr = NULL;

    if (FAILED(p_MFCreateAttributes(&attr, 1)))
        return FALSE;

    /* converts the decoder's NV12 to RGB32 for us */
    ((SETUINT32PROC)VT(attr, ATTR_SETUINT32))(attr, &MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING_, TRUE);

    HRESULT hr = p_MFCreateSourceReaderFromURL(pb->path, attr, &pb->reader);
    com_release(attr);

    if (FAILED(hr))
    {
        poqhd_log("video: cannot open %ls (%08X)\n", pb->path, (unsigned)hr);
        return FALSE;
    }

    SETSTREAMSELECTIONPROC select = (SETSTREAMSELECTIONPROC)VT(pb->reader, READER_SETSTREAMSELECTION);
    select(pb->reader, MF_SOURCE_READER_ALL_STREAMS_, FALSE);
    select(pb->reader, MF_SOURCE_READER_FIRST_VIDEO_STREAM_, TRUE);
    select(pb->reader, MF_SOURCE_READER_FIRST_AUDIO_STREAM_, TRUE);

    /* video: RGB32 */
    void* mt = NULL;

    if (SUCCEEDED(p_MFCreateMediaType(&mt)))
    {
        ((SETGUIDPROC)VT(mt, ATTR_SETGUID))(mt, &MF_MT_MAJOR_TYPE_, &MFMediaType_Video_);
        ((SETGUIDPROC)VT(mt, ATTR_SETGUID))(mt, &MF_MT_SUBTYPE_, &MFVideoFormat_RGB32_);
        pb->has_video = SUCCEEDED(((SETCURRENTMEDIATYPEPROC)VT(pb->reader, READER_SETCURRENTMEDIATYPE))(
            pb->reader, MF_SOURCE_READER_FIRST_VIDEO_STREAM_, NULL, mt));
        com_release(mt);
    }

    if (pb->has_video)
    {
        void* cur = NULL;

        if (SUCCEEDED(((GETCURRENTMEDIATYPEPROC)VT(pb->reader, READER_GETCURRENTMEDIATYPE))(
            pb->reader, MF_SOURCE_READER_FIRST_VIDEO_STREAM_, &cur)))
        {
            UINT64 size = 0;
            UINT32 stride = 0;

            ((GETUINT64PROC)VT(cur, ATTR_GETUINT64))(cur, &MF_MT_FRAME_SIZE_, &size);

            if (SUCCEEDED(((GETUINT32PROC)VT(cur, ATTR_GETUINT32))(cur, &MF_MT_DEFAULT_STRIDE_, &stride)))
                pb->stride = (int)stride;

            pb->w = (int)(size >> 32);
            pb->h = (int)(size & 0xFFFFFFFF);
            com_release(cur);
        }

        pb->has_video = pb->w > 0 && pb->h > 0;
    }

    /* audio: 16 bit PCM at the stream's rate and channels */
    mt = NULL;

    if (SUCCEEDED(p_MFCreateMediaType(&mt)))
    {
        ((SETGUIDPROC)VT(mt, ATTR_SETGUID))(mt, &MF_MT_MAJOR_TYPE_, &MFMediaType_Audio_);
        ((SETGUIDPROC)VT(mt, ATTR_SETGUID))(mt, &MF_MT_SUBTYPE_, &MFAudioFormat_PCM_);
        ((SETUINT32PROC)VT(mt, ATTR_SETUINT32))(mt, &MF_MT_AUDIO_BITS_PER_SAMPLE_, 16);
        pb->has_audio = SUCCEEDED(((SETCURRENTMEDIATYPEPROC)VT(pb->reader, READER_SETCURRENTMEDIATYPE))(
            pb->reader, MF_SOURCE_READER_FIRST_AUDIO_STREAM_, NULL, mt));
        com_release(mt);
    }

    if (pb->has_audio)
    {
        void* cur = NULL;
        UINT32 rate = 0, ch = 0;

        if (SUCCEEDED(((GETCURRENTMEDIATYPEPROC)VT(pb->reader, READER_GETCURRENTMEDIATYPE))(
            pb->reader, MF_SOURCE_READER_FIRST_AUDIO_STREAM_, &cur)))
        {
            ((GETUINT32PROC)VT(cur, ATTR_GETUINT32))(cur, &MF_MT_AUDIO_SAMPLES_PER_SECOND_, &rate);
            ((GETUINT32PROC)VT(cur, ATTR_GETUINT32))(cur, &MF_MT_AUDIO_NUM_CHANNELS_, &ch);
            com_release(cur);
        }

        pb->rate = rate;
        pb->channels = ch;
        pb->has_audio = rate > 0 && ch > 0;
    }

    if (pb->has_audio)
    {
        WAVEFORMATEX wf = { 0 };
        wf.wFormatTag = WAVE_FORMAT_PCM;
        wf.nChannels = (WORD)pb->channels;
        wf.nSamplesPerSec = pb->rate;
        wf.wBitsPerSample = 16;
        wf.nBlockAlign = (WORD)(pb->channels * 2);
        wf.nAvgBytesPerSec = pb->rate * wf.nBlockAlign;

        if (waveOutOpen(&pb->wo, WAVE_MAPPER, &wf, 0, 0, CALLBACK_NULL) != MMSYSERR_NOERROR)
        {
            pb->wo = NULL;
            pb->has_audio = FALSE;
        }
    }

    poqhd_log("video: %ls %dx%d%s, audio %d Hz x%d\n", pb->path, pb->w, pb->h, pb->has_video ? "" : " (no video: the original is played)",
        pb->rate, pb->channels);

    return pb->has_video;
}

/* reads one sample of a stream: data copied out, timestamp in 100 ns; FALSE at the end */
static BOOL read_sample(PLAYBACK* pb, DWORD stream, BYTE** data, DWORD* len, LONGLONG* ts)
{
    for (;;)
    {
        DWORD index = 0, flags = 0;
        void* sample = NULL;

        HRESULT hr = ((READSAMPLEPROC)VT(pb->reader, READER_READSAMPLE))(
            pb->reader, stream, 0, &index, &flags, ts, &sample);

        if (FAILED(hr) || (flags & MF_SOURCE_READERF_ENDOFSTREAM_))
        {
            com_release(sample);
            return FALSE;
        }

        if (!sample)
            continue;   /* stream tick or format change */

        void* buf = NULL;
        BYTE* p = NULL;
        DWORD max = 0, cur = 0;
        BOOL ok = FALSE;

        if (SUCCEEDED(((CONVERTPROC)VT(sample, SAMPLE_CONVERTTOCONTIGUOUSBUFFER))(sample, &buf)) &&
            SUCCEEDED(((LOCKPROC)VT(buf, BUFFER_LOCK))(buf, &p, &max, &cur)))
        {
            *data = malloc(cur);

            if (*data)
            {
                memcpy(*data, p, cur);
                *len = cur;
                ok = TRUE;
            }

            ((UNLOCKPROC)VT(buf, BUFFER_UNLOCK))(buf);
        }

        com_release(buf);
        com_release(sample);
        return ok;
    }
}

/*
 * Playback position in 100 ns: the audio device's, or the wall clock without
 * audio. When the sound stalls or ends before the picture, the clock runs on
 * from the last audio position.
 */
static LONGLONG clock_now(PLAYBACK* pb, LONGLONG start_qpc, LONGLONG freq)
{
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);

    if (pb->has_audio && pb->wo)
    {
        MMTIME t = { TIME_SAMPLES };

        if (waveOutGetPosition(pb->wo, &t, sizeof(t)) == MMSYSERR_NOERROR && t.wType == TIME_SAMPLES)
        {
            LONGLONG pos = (LONGLONG)t.u.sample * 10000000 / pb->rate;

            if (pos != pb->audio_pos || !pb->audio_qpc)
            {
                pb->audio_pos = pos;
                pb->audio_qpc = now.QuadPart;
            }

            LONGLONG idle = (now.QuadPart - pb->audio_qpc) * 10000000 / freq;
            return idle > 2000000 ? pos + idle : pos;
        }
    }

    return (now.QuadPart - start_qpc) * 10000000 / freq;
}

static void queue_audio(PLAYBACK* pb, BOOL* audio_eos)
{
    for (int i = 0; i < AUDIO_BUFFERS && !*audio_eos; i++)
    {
        WAVEHDR* h = &pb->hdr[i];

        if (h->dwFlags & WHDR_PREPARED)
        {
            if (!(h->dwFlags & WHDR_DONE))
                continue;

            waveOutUnprepareHeader(pb->wo, h, sizeof(*h));
            free(h->lpData);
            memset(h, 0, sizeof(*h));
        }

        BYTE* data = NULL;
        DWORD len = 0;
        LONGLONG ts;

        if (!read_sample(pb, MF_SOURCE_READER_FIRST_AUDIO_STREAM_, &data, &len, &ts))
        {
            *audio_eos = TRUE;
            break;
        }

        h->lpData = (LPSTR)data;
        h->dwBufferLength = len;
        waveOutPrepareHeader(pb->wo, h, sizeof(*h));
        waveOutWrite(pb->wo, h, sizeof(*h));
    }
}

static BOOL audio_playing(PLAYBACK* pb)
{
    for (int i = 0; i < AUDIO_BUFFERS; i++)
        if ((pb->hdr[i].dwFlags & WHDR_PREPARED) && !(pb->hdr[i].dwFlags & WHDR_DONE))
            return TRUE;

    return FALSE;
}

static void playback_release(PLAYBACK* pb)
{
    if (InterlockedDecrement(&pb->refs) == 0)
    {
        if (pb->thread)
            CloseHandle(pb->thread);

        if (pb->opened)
            CloseHandle(pb->opened);

        free(pb);
    }
}

static void playback_loop(PLAYBACK* pb)
{
    LARGE_INTEGER freq, start;

    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&start);

    BOOL audio_eos = !pb->has_audio, video_eos = !pb->has_video;
    BYTE* frame = NULL;
    DWORD frame_len = 0;
    LONGLONG frame_ts = 0;

    while (!pb->stop)
    {
        if (!audio_eos)
            queue_audio(pb, &audio_eos);

        if (!video_eos && !frame && !read_sample(pb, MF_SOURCE_READER_FIRST_VIDEO_STREAM_, &frame, &frame_len, &frame_ts))
            video_eos = TRUE;

        if (frame && clock_now(pb, start.QuadPart, freq.QuadPart) >= frame_ts)
        {
            if (frame_len >= (DWORD)(abs(pb->stride ? pb->stride : pb->w * 4) * pb->h))
                publish_frame(pb, frame);

            free(frame);
            frame = NULL;
            continue;
        }

        if (video_eos && audio_eos && !(pb->wo && audio_playing(pb)))
            break;

        Sleep(2);
    }

    free(frame);
}

static DWORD WINAPI playback_thread(LPVOID param)
{
    PLAYBACK* pb = param;

    CoInitializeEx(NULL, COINIT_MULTITHREADED);
    InterlockedExchange(&pb->open_ok, setup_reader(pb));
    SetEvent(pb->opened);

    if (pb->open_ok)
        playback_loop(pb);

    if (pb->wo)
    {
        waveOutReset(pb->wo);

        for (int i = 0; i < AUDIO_BUFFERS; i++)
        {
            if (pb->hdr[i].dwFlags & WHDR_PREPARED)
                waveOutUnprepareHeader(pb->wo, &pb->hdr[i], sizeof(pb->hdr[i]));

            free(pb->hdr[i].lpData);
        }

        waveOutClose(pb->wo);
        pb->wo = NULL;
    }

    com_release(pb->reader);
    pb->reader = NULL;

    EnterCriticalSection(&g_cs);
    if (g_current == pb)
        g_frame_active = FALSE;
    LeaveCriticalSection(&g_cs);

    ReleaseSemaphore(g_ddraw.render.sem, 1, NULL);
    InterlockedExchange(&pb->ended, TRUE);
    CoUninitialize();
    playback_release(pb);
    return 0;
}

/* --- interface for the libvlc replacement ------------------------------------ */

void* poqhd_mf_play(const char* path)
{
    if (!poqhd_mf_available())
        return NULL;

    PLAYBACK* pb = calloc(1, sizeof(*pb));

    if (!pb)
        return NULL;

    MultiByteToWideChar(CP_ACP, 0, path, -1, pb->path, MAX_PATH);
    pb->refs = 2;
    pb->opened = CreateEventA(NULL, TRUE, FALSE, NULL);

    EnterCriticalSection(&g_cs);
    g_current = pb;
    LeaveCriticalSection(&g_cs);

    pb->thread = pb->opened ? CreateThread(NULL, 0, playback_thread, pb, 0, NULL) : NULL;

    if (!pb->thread)
    {
        pb->refs = 1;
        poqhd_mf_close(pb);
        return NULL;
    }

    /* a file it cannot play: NULL, the original is played instead */
    if (WaitForSingleObject(pb->opened, 5000) != WAIT_OBJECT_0 || !pb->open_ok)
    {
        poqhd_mf_close(pb);
        return NULL;
    }

    return pb;
}

BOOL poqhd_mf_playing(void* h)
{
    PLAYBACK* pb = h;
    return pb && !pb->ended;
}

void poqhd_mf_stop(void* h)
{
    PLAYBACK* pb = h;

    if (!pb)
        return;

    InterlockedExchange(&pb->stop, TRUE);

    if (pb->thread && WaitForSingleObject(pb->thread, 5000) == WAIT_TIMEOUT)
        poqhd_log("video: %ls does not stop, left to end by itself\n", pb->path);
}

void poqhd_mf_close(void* h)
{
    PLAYBACK* pb = h;

    if (!pb)
        return;

    poqhd_mf_stop(pb);

    EnterCriticalSection(&g_cs);
    if (g_current == pb)
    {
        g_current = NULL;
        g_frame_active = FALSE;
    }
    LeaveCriticalSection(&g_cs);

    /* a thread still running frees it when it ends */
    playback_release(pb);
}
