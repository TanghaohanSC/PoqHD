/*
 * PoqHD audio: streaming background music.
 *
 * The game's music player (an OpenAL source driven through freealut) loads
 * every track it plays into one AL buffer with alutCreateBufferFromFile and
 * never frees it: after a long session the cache holds most of the ~392 MB in
 * Music\, inside a process that is not large address aware.
 *
 * Play / Stop / IsPlaying are replaced with a player that streams the same
 * WAV files through the same AL source in short buffers. Behaviour is kept:
 * a track plays once and the game's music manager restarts it after its
 * random pause. music_loop=1 loops tracks seamlessly instead.
 */
#include <windows.h>
#include <string.h>
#include "core.h"
#include "poqhd.h"

/* Poq.exe incremental-link thunks (build 8087562) and the functions they jump to */
#define RVA_THUNK_PLAY          0x7694
#define RVA_THUNK_STOP          0x43E5
#define RVA_THUNK_ISPLAYING     0x2AAE
#define RVA_THUNK_ALUTEXIT      0x131B
#define RVA_PLAY                0x17D260
#define RVA_STOP                0x17D440
#define RVA_ISPLAYING           0x17D1B0
#define RVA_ALUTEXIT            0x17D4F0

/* music player object */
#define PLAYER_GAIN             0x08
#define PLAYER_SOURCE           0x0C

#define AL_BUFFER               0x1009
#define AL_GAIN                 0x100A
#define AL_SOURCE_STATE         0x1010
#define AL_PLAYING              0x1012
#define AL_BUFFERS_QUEUED       0x1015
#define AL_BUFFERS_PROCESSED    0x1016
#define AL_FORMAT_MONO8         0x1100
#define AL_FORMAT_MONO16        0x1101
#define AL_FORMAT_STEREO8       0x1102
#define AL_FORMAT_STEREO16      0x1103
#define AL_DIRECT_CHANNELS_SOFT 0x1033  /* AL_SOFT_direct_channels */

#define STREAM_BUFFERS          4
#define STREAM_MS               250

typedef void (__cdecl* ALGENBUFFERS)(int n, unsigned* buffers);
typedef void (__cdecl* ALDELETEBUFFERS)(int n, const unsigned* buffers);
typedef void (__cdecl* ALBUFFERDATA)(unsigned buffer, int format, const void* data, int size, int freq);
typedef void (__cdecl* ALSOURCEI)(unsigned source, int param, int value);
typedef void (__cdecl* ALSOURCEF)(unsigned source, int param, float value);
typedef void (__cdecl* ALGETSOURCEI)(unsigned source, int param, int* value);
typedef void (__cdecl* ALSOURCEOP)(unsigned source);
typedef void (__cdecl* ALSOURCEBUFFERS)(unsigned source, int n, unsigned* buffers);
typedef int (__cdecl* ALGETERROR)(void);
typedef BOOL (__cdecl* ALUTEXIT)(void);
typedef char (__cdecl* ALISEXTENSIONPRESENT)(const char* name);

static struct
{
    ALGENBUFFERS GenBuffers;
    ALDELETEBUFFERS DeleteBuffers;
    ALBUFFERDATA BufferData;
    ALSOURCEI Sourcei;
    ALSOURCEF Sourcef;
    ALGETSOURCEI GetSourcei;
    ALSOURCEOP SourcePlay;
    ALSOURCEOP SourceStop;
    ALSOURCEBUFFERS SourceQueueBuffers;
    ALSOURCEBUFFERS SourceUnqueueBuffers;
    ALGETERROR GetError;
} al;

typedef struct
{
    HANDLE file;
    DWORD data_start;
    DWORD data_size;
    DWORD pos;
    int format;
    int rate;
    int block;          /* bytes per sample frame */
} WAVSTREAM;

static CRITICAL_SECTION g_cs;
static ALISEXTENSIONPRESENT g_is_ext;
static ALUTEXIT g_alut_exit;
static WAVSTREAM g_wav;
static unsigned g_source;
static unsigned g_buffers[STREAM_BUFFERS];
static BOOL g_have_buffers;
static BOOL g_active;           /* a track is playing (or still draining) */
static BOOL g_eof;
static BOOL g_shutdown;
static BYTE* g_chunk;
static int g_chunk_size;
static HANDLE g_wake;

static void poqhd_wav_close()
{
    if (g_wav.file && g_wav.file != INVALID_HANDLE_VALUE)
        CloseHandle(g_wav.file);

    memset(&g_wav, 0, sizeof(g_wav));
}

static BOOL poqhd_read(HANDLE f, void* buf, DWORD n)
{
    DWORD got = 0;
    return ReadFile(f, buf, n, &got, NULL) && got == n;
}

/* RIFF/WAVE, PCM 8/16 bit mono/stereo (plus WAVE_FORMAT_EXTENSIBLE carrying PCM) */
static BOOL poqhd_wav_open(const char* path)
{
    poqhd_wav_close();

    HANDLE f = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL);

    if (f == INVALID_HANDLE_VALUE)
        return FALSE;

    DWORD riff[3];
    WORD fmt[8] = { 0 };
    BOOL have_fmt = FALSE;

    if (!poqhd_read(f, riff, sizeof(riff)) || riff[0] != 0x46464952 /* RIFF */ || riff[2] != 0x45564157 /* WAVE */)
    {
        CloseHandle(f);
        return FALSE;
    }

    for (;;)
    {
        DWORD hdr[2];

        if (!poqhd_read(f, hdr, sizeof(hdr)))
            break;

        DWORD size = hdr[1];
        DWORD next = SetFilePointer(f, 0, NULL, FILE_CURRENT) + size + (size & 1);

        if (hdr[0] == 0x20746D66 /* fmt  */ && size >= 16)
        {
            have_fmt = poqhd_read(f, fmt, 16);
        }
        else if (hdr[0] == 0x61746164 /* data */ && have_fmt)
        {
            int tag = fmt[0], channels = fmt[1], bits = fmt[7];

            if ((tag != 1 && tag != 0xFFFE) || channels < 1 || channels > 2 || (bits != 8 && bits != 16))
                break;

            g_wav.file = f;
            g_wav.data_start = SetFilePointer(f, 0, NULL, FILE_CURRENT);
            g_wav.data_size = size;
            g_wav.pos = 0;
            g_wav.rate = fmt[2] | (fmt[3] << 16);
            g_wav.block = channels * bits / 8;
            g_wav.format = channels == 1 ?
                (bits == 8 ? AL_FORMAT_MONO8 : AL_FORMAT_MONO16) :
                (bits == 8 ? AL_FORMAT_STEREO8 : AL_FORMAT_STEREO16);

            /* clamp to the file, some tools write bogus sizes */
            DWORD file_size = GetFileSize(f, NULL);

            if (g_wav.data_start + g_wav.data_size > file_size)
                g_wav.data_size = file_size - g_wav.data_start;

            g_wav.data_size -= g_wav.data_size % g_wav.block;

            int chunk = g_wav.rate * g_wav.block * STREAM_MS / 1000;

            if (chunk > g_chunk_size)
            {
                free(g_chunk);
                g_chunk = malloc(chunk);
                g_chunk_size = g_chunk ? chunk : 0;
            }

            if (!g_chunk || g_wav.data_size == 0)
                break;

            return TRUE;
        }

        if (SetFilePointer(f, next, NULL, FILE_BEGIN) == INVALID_SET_FILE_POINTER)
            break;
    }

    memset(&g_wav, 0, sizeof(g_wav));
    CloseHandle(f);
    return FALSE;
}

/* fills an AL buffer with the next part of the track, returns FALSE at the end */
static BOOL poqhd_stream_fill(unsigned buffer)
{
    if (g_wav.pos >= g_wav.data_size && g_poqhd.music_loop)
    {
        g_wav.pos = 0;
        SetFilePointer(g_wav.file, g_wav.data_start, NULL, FILE_BEGIN);
    }

    DWORD n = g_wav.data_size - g_wav.pos;

    if (n > (DWORD)g_chunk_size)
        n = g_chunk_size - g_chunk_size % g_wav.block;

    DWORD got = 0;

    if (n == 0 || !ReadFile(g_wav.file, g_chunk, n, &got, NULL) || got == 0)
        return FALSE;

    got -= got % g_wav.block;

    if (got == 0)
        return FALSE;

    g_wav.pos += got;
    al.BufferData(buffer, g_wav.format, g_chunk, got, g_wav.rate);
    return TRUE;
}

static void poqhd_stream_stop()
{
    if (g_source)
    {
        al.SourceStop(g_source);
        al.Sourcei(g_source, AL_BUFFER, 0);     /* drops the queue */
    }

    poqhd_wav_close();
    g_active = FALSE;
    g_eof = FALSE;
}

static DWORD WINAPI poqhd_stream_thread(LPVOID param)
{
    for (;;)
    {
        WaitForSingleObject(g_wake, 50);

        EnterCriticalSection(&g_cs);

        if (g_shutdown)
        {
            LeaveCriticalSection(&g_cs);
            return 0;
        }

        if (g_active)
        {
            int processed = 0, queued = 0, state = 0;

            al.GetSourcei(g_source, AL_BUFFERS_PROCESSED, &processed);

            while (processed-- > 0)
            {
                unsigned b = 0;
                al.SourceUnqueueBuffers(g_source, 1, &b);

                if (!g_eof && poqhd_stream_fill(b))
                    al.SourceQueueBuffers(g_source, 1, &b);
                else
                    g_eof = TRUE;
            }

            al.GetSourcei(g_source, AL_BUFFERS_QUEUED, &queued);
            al.GetSourcei(g_source, AL_SOURCE_STATE, &state);

            if (queued == 0)
            {
                /* the track finished */
                poqhd_stream_stop();
                poqhd_log("music: track finished\n");
            }
            else if (state != AL_PLAYING)
            {
                /* starved (the game hitched for longer than the queue), carry on */
                al.SourcePlay(g_source);
            }
        }

        LeaveCriticalSection(&g_cs);
    }
}

/* thiscall Play(const std::string& path), ret 4 */
static void __fastcall poqhd_music_play(BYTE* player, void* edx, const BYTE* str)
{
    /* MSVC std::string: 16 byte inline buffer or pointer, size at +10h, capacity at +14h */
    const char* path = *(DWORD*)(str + 0x14) >= 16 ? *(const char**)str : (const char*)str;

    EnterCriticalSection(&g_cs);

    poqhd_stream_stop();
    g_source = *(unsigned*)(player + PLAYER_SOURCE);

    if (!g_have_buffers)
    {
        al.GetError();
        al.GenBuffers(STREAM_BUFFERS, g_buffers);
        g_have_buffers = al.GetError() == 0;
    }

    if (g_have_buffers && !g_shutdown && poqhd_wav_open(path))
    {
        int n = 0;

        while (n < STREAM_BUFFERS && poqhd_stream_fill(g_buffers[n]))
            n++;

        if (n > 0)
        {
            al.SourceQueueBuffers(g_source, n, g_buffers);
            al.Sourcef(g_source, AL_GAIN, *(float*)(player + PLAYER_GAIN));

            /*
             * Music is already a stereo mix: its channels go straight to the
             * outputs, untouched by headphone HRTF / virtual speakers (alsoft.ini,
             * which DSOAL brings for the sound effects).
             */
            if (g_is_ext && g_is_ext("AL_SOFT_direct_channels"))
                al.Sourcei(g_source, AL_DIRECT_CHANNELS_SOFT, 1);
            al.SourcePlay(g_source);
            g_active = TRUE;
            g_eof = n < STREAM_BUFFERS;
            poqhd_log("music: %s (%d Hz)\n", path, g_wav.rate);
        }
        else
        {
            poqhd_wav_close();
        }
    }
    else if (g_have_buffers)
    {
        poqhd_log("music: can not play %s\n", path);
    }

    LeaveCriticalSection(&g_cs);
    SetEvent(g_wake);
}

static void __fastcall poqhd_music_stop(BYTE* player)
{
    EnterCriticalSection(&g_cs);
    g_source = *(unsigned*)(player + PLAYER_SOURCE);
    poqhd_stream_stop();
    LeaveCriticalSection(&g_cs);
}

static BOOL __fastcall poqhd_music_is_playing(BYTE* player)
{
    int state = 0;

    EnterCriticalSection(&g_cs);

    BOOL playing = g_active;

    if (!playing)
    {
        al.GetSourcei(*(unsigned*)(player + PLAYER_SOURCE), AL_SOURCE_STATE, &state);
        playing = state == AL_PLAYING;
    }

    LeaveCriticalSection(&g_cs);
    return playing;
}

/* the context goes away with alutExit, the stream has to stop before */
static BOOL __cdecl poqhd_alut_exit()
{
    EnterCriticalSection(&g_cs);

    poqhd_stream_stop();

    if (g_have_buffers)
        al.DeleteBuffers(STREAM_BUFFERS, g_buffers);

    g_have_buffers = FALSE;
    g_shutdown = TRUE;

    LeaveCriticalSection(&g_cs);

    return g_alut_exit();
}

/* redirects an E9 thunk that must currently jump to expected_rva, returns the old target */
static void* poqhd_thunk(BYTE* base, DWORD thunk_rva, DWORD expected_rva, void* hook)
{
    BYTE* thunk = base + thunk_rva;

    if (thunk[0] != 0xE9 || thunk + 5 + *(int*)(thunk + 1) != base + expected_rva)
        return NULL;

    DWORD old_protect;
    VirtualProtect(thunk + 1, 4, PAGE_EXECUTE_READWRITE, &old_protect);
    *(int*)(thunk + 1) = (int)((BYTE*)hook - (thunk + 5));
    VirtualProtect(thunk + 1, 4, old_protect, &old_protect);
    FlushInstructionCache(GetCurrentProcess(), thunk, 5);

    return base + expected_rva;
}

void poqhd_audio_init()
{
    if (!g_poqhd.music_stream)
        return;

    HMODULE oal = GetModuleHandleA("OpenAL32.dll");
    BYTE* base = (BYTE*)GetModuleHandleA(NULL);

    if (!oal)
        return;

    al.GenBuffers = (ALGENBUFFERS)GetProcAddress(oal, "alGenBuffers");
    al.DeleteBuffers = (ALDELETEBUFFERS)GetProcAddress(oal, "alDeleteBuffers");
    al.BufferData = (ALBUFFERDATA)GetProcAddress(oal, "alBufferData");
    al.Sourcei = (ALSOURCEI)GetProcAddress(oal, "alSourcei");
    al.Sourcef = (ALSOURCEF)GetProcAddress(oal, "alSourcef");
    al.GetSourcei = (ALGETSOURCEI)GetProcAddress(oal, "alGetSourcei");
    al.SourcePlay = (ALSOURCEOP)GetProcAddress(oal, "alSourcePlay");
    al.SourceStop = (ALSOURCEOP)GetProcAddress(oal, "alSourceStop");
    al.SourceQueueBuffers = (ALSOURCEBUFFERS)GetProcAddress(oal, "alSourceQueueBuffers");
    al.SourceUnqueueBuffers = (ALSOURCEBUFFERS)GetProcAddress(oal, "alSourceUnqueueBuffers");
    al.GetError = (ALGETERROR)GetProcAddress(oal, "alGetError");

    g_is_ext = (ALISEXTENSIONPRESENT)GetProcAddress(oal, "alIsExtensionPresent");

    void** fns = (void**)&al;

    for (int i = 0; i < (int)(sizeof(al) / sizeof(void*)); i++)
    {
        if (!fns[i])
        {
            poqhd_log("music: OpenAL entry point missing, streaming disabled\n");
            return;
        }
    }

    /* check all thunks before touching any */
    static const DWORD thunks[][2] = {
        { RVA_THUNK_PLAY, RVA_PLAY }, { RVA_THUNK_STOP, RVA_STOP },
        { RVA_THUNK_ISPLAYING, RVA_ISPLAYING }, { RVA_THUNK_ALUTEXIT, RVA_ALUTEXIT } };

    for (int i = 0; i < 4; i++)
    {
        BYTE* t = base + thunks[i][0];

        if (t[0] != 0xE9 || t + 5 + *(int*)(t + 1) != base + thunks[i][1])
        {
            poqhd_log("music: unexpected code at %08X, streaming disabled\n", (unsigned)thunks[i][0]);
            return;
        }
    }

    InitializeCriticalSection(&g_cs);
    g_wake = CreateEventA(NULL, FALSE, FALSE, NULL);

    HANDLE thread = CreateThread(NULL, 0, poqhd_stream_thread, NULL, 0, NULL);

    if (!thread)
        return;

    CloseHandle(thread);

    g_alut_exit = (ALUTEXIT)poqhd_thunk(base, RVA_THUNK_ALUTEXIT, RVA_ALUTEXIT, (void*)poqhd_alut_exit);
    poqhd_thunk(base, RVA_THUNK_STOP, RVA_STOP, (void*)poqhd_music_stop);
    poqhd_thunk(base, RVA_THUNK_ISPLAYING, RVA_ISPLAYING, (void*)poqhd_music_is_playing);
    poqhd_thunk(base, RVA_THUNK_PLAY, RVA_PLAY, (void*)poqhd_music_play);

    poqhd_log("music: streaming%s\n", g_poqhd.music_loop ? ", seamless loop" : "");
}
