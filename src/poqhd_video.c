/*
 * PoqHD video: the game's libvlc calls go through here.
 *
 * The game plays its videos with 13 libvlc functions (instance, media from a
 * path, player, set_hwnd, play, will_play, stop, release). All of them are
 * replaced:
 *
 *  - when movie_hd\<name>.mp4 exists (H.264 + AAC) and Windows Media
 *    Foundation is there, it is played by poqhd_mfplay.c and shown by the
 *    Direct3D 11 renderer (black bars); libvlc is never initialised (its 358 plugins are
 *    not loaded),
 *  - otherwise the original file is played by the real libvlc, created on
 *    first use, exactly as before,
 *  - a video that does not exist at all (the game asks for Logo2/Logo3)
 *    simply counts as finished, as it did with VLC.
 *
 * The game's state machine moves on once will_play reports the player done;
 * Esc stops the playing video, which the game handles like its end. Videos are
 * stopped on the game's thread only: libvlc's stop waits for its video window,
 * which is the game window's child.
 */
#include <windows.h>
#include <string.h>
#include <stdio.h>
#include "core.h"
#include "poqhd.h"

/* the real libvlc */
static void* (__cdecl* r_new)(int, const char* const*);
static void (__cdecl* r_release)(void*);
static void* (__cdecl* r_media_new_path)(void*, const char*);
static void* (__cdecl* r_media_new_location)(void*, const char*);
static void* (__cdecl* r_media_new_as_node)(void*, const char*);
static void (__cdecl* r_media_release)(void*);
static void* (__cdecl* r_player_new)(void*);
static void (__cdecl* r_player_release)(void*);
static void (__cdecl* r_set_media)(void*, void*);
static void (__cdecl* r_set_hwnd)(void*, void*);
static int (__cdecl* r_play)(void*);
static void (__cdecl* r_stop)(void*);
static int (__cdecl* r_will_play)(void*);
static void (__cdecl* r_set_key_input)(void*, unsigned);
static void (__cdecl* r_set_mouse_input)(void*, unsigned);

typedef struct
{
    void* real;
    int argc;
    char** argv;
} VINST;

typedef struct
{
    VINST* inst;
    int kind;               /* 0 path, 1 location, 2 node */
    char name[MAX_PATH];
    void* real;
} VMEDIA;

typedef struct
{
    VINST* inst;
    VMEDIA* media;
    void* hwnd;
    void* real;             /* real libvlc player (fallback) */
    void* mf;               /* Media Foundation playback */
    BOOL skip;              /* skip_intro: a publisher logo, stopped once it has started */
} VPLAYER;

static CRITICAL_SECTION g_cs;
static VPLAYER* g_active;   /* the player currently playing, guarded by g_cs */
static BOOL g_hooked;

/* --- helpers ---------------------------------------------------------------- */

static void* real_instance(VINST* inst)
{
    if (!inst->real)
    {
        inst->real = r_new(inst->argv ? inst->argc : 0, (const char* const*)inst->argv);
        poqhd_log("video: libvlc started for a video without an MP4 version\n");
    }

    return inst->real;
}

static void* real_media(VMEDIA* md)
{
    if (!md->real && real_instance(md->inst))
    {
        void* inst = md->inst->real;
        md->real = md->kind == 0 ? r_media_new_path(inst, md->name) :
            md->kind == 1 ? r_media_new_location(inst, md->name) : r_media_new_as_node(inst, md->name);
    }

    return md->real;
}

/* "movie/Logo1.Avi" -> "Logo1" */
static void video_name(const char* path, char* out, int size)
{
    const char* name = path;

    for (const char* p = path; *p; p++)
        if (*p == '/' || *p == '\\')
            name = p + 1;

    strncpy(out, name, size - 1);
    out[size - 1] = 0;

    char* dot = strrchr(out, '.');

    if (dot)
        *dot = 0;
}

static BOOL file_exists(const char* path)
{
    return GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES;
}

/* whether the player plays: Media Foundation's or libvlc's */
static BOOL video_playing(VPLAYER* mp)
{
    return mp->mf ? poqhd_mf_playing(mp->mf) : mp->real && r_will_play(mp->real);
}

static void video_stop(VPLAYER* mp)
{
    if (mp->mf)
        poqhd_mf_stop(mp->mf);

    if (mp->real)
        r_stop(mp->real);
}

/* --- the libvlc functions ----------------------------------------------------- */

static void* __cdecl v_new(int argc, const char* const* argv)
{
    VINST* inst = calloc(1, sizeof(*inst));

    if (!inst)
        return NULL;

    inst->argc = argc;
    inst->argv = calloc(argc + 1, sizeof(char*));

    for (int i = 0; i < argc && inst->argv; i++)
        inst->argv[i] = _strdup(argv[i]);

    return inst;
}

static void __cdecl v_release(void* p)
{
    VINST* inst = p;

    if (!inst)
        return;

    if (inst->real)
        r_release(inst->real);

    for (int i = 0; i < inst->argc && inst->argv; i++)
        free(inst->argv[i]);

    free(inst->argv);
    free(inst);
}

static void* v_media(void* inst, const char* name, int kind)
{
    VMEDIA* md = calloc(1, sizeof(*md));

    if (md)
    {
        md->inst = inst;
        md->kind = kind;
        strncpy(md->name, name ? name : "", sizeof(md->name) - 1);
    }

    return md;
}

static void* __cdecl v_media_new_path(void* inst, const char* path) { return v_media(inst, path, 0); }
static void* __cdecl v_media_new_location(void* inst, const char* mrl) { return v_media(inst, mrl, 1); }
static void* __cdecl v_media_new_as_node(void* inst, const char* name) { return v_media(inst, name, 2); }

static void __cdecl v_media_release(void* p)
{
    VMEDIA* md = p;

    if (!md)
        return;

    if (md->real)
        r_media_release(md->real);

    free(md);
}

static void* __cdecl v_player_new(void* inst)
{
    VPLAYER* mp = calloc(1, sizeof(*mp));

    if (mp)
        mp->inst = inst;

    return mp;
}

static void __cdecl v_set_media(void* p, void* md)
{
    VPLAYER* mp = p;

    if (mp)
        mp->media = md;
}

static void __cdecl v_set_hwnd(void* p, void* hwnd)
{
    VPLAYER* mp = p;

    if (!mp)
        return;

    mp->hwnd = hwnd;

    if (mp->real)
        r_set_hwnd(mp->real, hwnd);
}

static int __cdecl v_play(void* p)
{
    VPLAYER* mp = p;

    if (!mp || !mp->media)
        return -1;

    char name[MAX_PATH], hd[MAX_PATH * 2];
    video_name(mp->media->name, name, sizeof(name));
    _snprintf(hd, sizeof(hd) - 1, "%smovie_hd\\%s.mp4", g_config.game_path, name);
    hd[sizeof(hd) - 1] = 0;

    /* the game's path, as libvlc resolves it (relative to the working directory) */
    const char* orig = mp->media->name;

    BOOL intro = _strnicmp(name, "logo", 4) == 0;
    int result = 0;

    EnterCriticalSection(&g_cs);
    g_active = mp;
    LeaveCriticalSection(&g_cs);

    if (mp->media->kind == 0 && g_poqhd.video_mp4 && file_exists(hd) && (mp->mf = poqhd_mf_play(hd)))
    {
        poqhd_log("video: %s plays from movie_hd (Media Foundation)\n", name);
    }
    else if (mp->media->kind != 0 || file_exists(orig))
    {
        /* the original file with the original player */
        if (!mp->real && real_instance(mp->inst) && real_media(mp->media))
        {
            mp->real = r_player_new(mp->inst->real);

            if (mp->real)
            {
                r_set_media(mp->real, mp->media->real);

                /* keep input on the game window */
                r_set_key_input(mp->real, 0);
                r_set_mouse_input(mp->real, 0);

                if (mp->hwnd)
                    r_set_hwnd(mp->real, mp->hwnd);
            }
        }

        result = mp->real ? r_play(mp->real) : -1;
        poqhd_log("video: %s plays with libvlc\n", name);
    }
    else
    {
        /* does not exist: finished at once (VLC fails to open it the same way) */
        poqhd_log("video: %s does not exist\n", orig);
        return 0;
    }

    mp->skip = intro && g_poqhd.skip_intro;
    return result;
}

static int __cdecl v_will_play(void* p)
{
    VPLAYER* mp = p;

    if (!mp || !video_playing(mp))
        return 0;

    if (mp->skip)
    {
        mp->skip = FALSE;
        video_stop(mp);
        poqhd_log("video: intro skipped\n");
        return 0;
    }

    return 1;
}

static void __cdecl v_stop(void* p)
{
    if (p)
        video_stop(p);
}

static void __cdecl v_player_release(void* p)
{
    VPLAYER* mp = p;

    if (!mp)
        return;

    EnterCriticalSection(&g_cs);

    if (g_active == mp)
        g_active = NULL;

    LeaveCriticalSection(&g_cs);

    if (mp->mf)
        poqhd_mf_close(mp->mf);

    if (mp->real)
        r_player_release(mp->real);

    free(mp);
}

/* called from the window procedure on WM_KEYDOWN, returns TRUE if the key was used */
BOOL poqhd_video_key(WPARAM key)
{
    if (key != VK_ESCAPE || !g_hooked)
        return FALSE;

    BOOL skipped = FALSE;

    EnterCriticalSection(&g_cs);

    VPLAYER* mp = g_active;

    if (mp && video_playing(mp))
    {
        video_stop(mp);
        skipped = TRUE;
    }

    LeaveCriticalSection(&g_cs);

    if (skipped)
        poqhd_log("video: skipped by Esc\n");

    return skipped;
}

/* --- setup ------------------------------------------------------------------- */

typedef struct
{
    const char* name;
    void** real;
    void* hook;         /* NULL: only looked up, the game does not import it */
} VLCFN;

/* called at load time: the game creates its libvlc instance before DirectDraw */
void poqhd_video_early()
{
    HMODULE vlc = GetModuleHandleA("libvlc.dll");
    BYTE* base = (BYTE*)GetModuleHandleA(NULL);

    if (!vlc)
        return;

    VLCFN fns[] =
    {
        { "libvlc_new", (void**)&r_new, (void*)v_new },
        { "libvlc_release", (void**)&r_release, (void*)v_release },
        { "libvlc_media_new_path", (void**)&r_media_new_path, (void*)v_media_new_path },
        { "libvlc_media_new_location", (void**)&r_media_new_location, (void*)v_media_new_location },
        { "libvlc_media_new_as_node", (void**)&r_media_new_as_node, (void*)v_media_new_as_node },
        { "libvlc_media_release", (void**)&r_media_release, (void*)v_media_release },
        { "libvlc_media_player_new", (void**)&r_player_new, (void*)v_player_new },
        { "libvlc_media_player_release", (void**)&r_player_release, (void*)v_player_release },
        { "libvlc_media_player_set_media", (void**)&r_set_media, (void*)v_set_media },
        { "libvlc_media_player_set_hwnd", (void**)&r_set_hwnd, (void*)v_set_hwnd },
        { "libvlc_media_player_play", (void**)&r_play, (void*)v_play },
        { "libvlc_media_player_stop", (void**)&r_stop, (void*)v_stop },
        { "libvlc_media_player_will_play", (void**)&r_will_play, (void*)v_will_play },
        { "libvlc_video_set_key_input", (void**)&r_set_key_input, NULL },
        { "libvlc_video_set_mouse_input", (void**)&r_set_mouse_input, NULL },
    };

    int n = sizeof(fns) / sizeof(fns[0]);

    for (int i = 0; i < n; i++)
    {
        *fns[i].real = (void*)GetProcAddress(vlc, fns[i].name);

        if (!*fns[i].real)
        {
            poqhd_log("video: libvlc has no %s, videos left as they are\n", fns[i].name);
            return;
        }
    }

    /* all imports or none: the game must never mix our objects with libvlc's */
    void** slots[32] = { 0 };

    for (int i = 0; i < n; i++)
    {
        if (fns[i].hook && !(slots[i] = poqhd_import_slot((HMODULE)base, "libvlc.dll", fns[i].name)))
        {
            poqhd_log("video: import of %s not found, videos left as they are\n", fns[i].name);
            return;
        }
    }

    InitializeCriticalSection(&g_cs);

    for (int i = 0; i < n; i++)
    {
        if (fns[i].hook)
            poqhd_patch_ptr(slots[i], fns[i].hook);
    }

    g_hooked = TRUE;
}

void poqhd_video_init()
{
    if (g_hooked)
        poqhd_log("video: player replaced (movie_hd MP4 via Media Foundation, else libvlc); Esc skips videos\n");
}
