#include "video/video.hpp"

#include "base/config.hpp"
#include "base/log.hpp"
#include "base/patch.hpp"
#include "base/text.hpp"
#include "video/player.hpp"

#include <string>
#include <vector>

namespace video
{

namespace
{

/* ---- the real libvlc ---- */

namespace vlc
{

struct Instance;
struct Media;
struct Player;

using NewMedia = Media* __cdecl(Instance*, const char* name);

Instance* (__cdecl* new_instance)(int count, const char* const* arguments);
void (__cdecl* release)(Instance*);
NewMedia* media_new_path;
NewMedia* media_new_location;
NewMedia* media_new_as_node;
void (__cdecl* media_release)(Media*);
Player* (__cdecl* player_new)(Instance*);
void (__cdecl* player_release)(Player*);
void (__cdecl* player_set_media)(Player*, Media*);
void (__cdecl* player_set_hwnd)(Player*, HWND);
int (__cdecl* player_play)(Player*);
void (__cdecl* player_stop)(Player*);
int (__cdecl* player_will_play)(Player*);
void (__cdecl* video_set_key_input)(Player*, unsigned on);
void (__cdecl* video_set_mouse_input)(Player*, unsigned on);

}

/* ---- what the game has in their place (game thread) ---- */

struct Instance
{
    std::vector<std::string> arguments;
    vlc::Instance* real = nullptr;

    ~Instance()
    {
        if (real)
            vlc::release(real);
    }

    vlc::Instance* started()
    {
        if (real)
            return real;

        std::vector<const char*> list;

        for (const std::string& a : arguments)
            list.push_back(a.c_str());

        real = vlc::new_instance(static_cast<int>(list.size()), list.data());
        log_line("video: libvlc started for a video without an MP4 version");
        return real;
    }
};

struct Media
{
    vlc::NewMedia** make = nullptr;     /* what the game made it with */
    std::string name;
};

struct Player
{
    Instance* instance;
    Media media = {};
    HWND hwnd = nullptr;
    vlc::Player* real = nullptr;
    std::unique_ptr<Playback> mp4 = {};
    bool skip = false;                  /* a publisher's logo, to be stopped once it plays */

    ~Player()
    {
        if (real)
            vlc::player_release(real);
    }

    bool playing() const { return mp4 ? mp4->playing() : real && vlc::player_will_play(real); }

    void stop()
    {
        if (mp4)
            mp4->stop();

        if (real)
            vlc::player_stop(real);
    }

    /* the original file */
    int play_with_vlc()
    {
        vlc::Instance* with = instance->started();
        vlc::Media* original = with ? (*media.make)(with, media.name.c_str()) : nullptr;

        if (original && !real)
            real = vlc::player_new(with);

        if (!original || !real)
            return -1;

        vlc::player_set_media(real, original);
        vlc::media_release(original);

        /* the keys and the mouse stay the game window's */
        vlc::video_set_key_input(real, 0);
        vlc::video_set_mouse_input(real, 0);
        vlc::player_set_hwnd(real, hwnd);
        return vlc::player_play(real);
    }
};

Player* g_active;       /* the one last played */

Instance* __cdecl new_instance(int count, const char* const* arguments)
{
    return new Instance{ { arguments, arguments + count } };
}

void __cdecl release(Instance* instance)
{
    delete instance;
}

template <vlc::NewMedia** Make> Media* __cdecl media_new(Instance*, const char* name)
{
    return new Media{ Make, name ? name : "" };
}

void __cdecl media_release(Media* media)
{
    delete media;
}

Player* __cdecl player_new(Instance* instance)
{
    return new Player{ instance };
}

void __cdecl player_release(Player* player)
{
    if (g_active == player)
        g_active = nullptr;

    delete player;
}

void __cdecl player_set_media(Player* player, const Media* media)
{
    player->media = *media;
}

void __cdecl player_set_hwnd(Player* player, HWND hwnd)
{
    player->hwnd = hwnd;
}

int __cdecl player_play(Player* player)
{
    const std::filesystem::path original = game_path(player->media.name);       /* (from the game's folder, as libvlc takes it) */
    const std::wstring name = original.stem();
    const bool is_file = player->media.make == &vlc::media_new_path;
    const std::filesystem::path mp4 = g_config.game / L"movie_hd" / (name + L".mp4");
    std::error_code error;
    int result = 0;

    g_active = player;
    player->skip = g_config.skip_intro && _wcsnicmp(name.c_str(), L"logo", 4) == 0;
    player->mp4 = is_file && g_config.video_mp4 && exists(mp4, error) ? Playback::start(mp4) : nullptr;

    if (player->mp4)
    {
        log_line("video: {} plays from movie_hd", utf8(name));
    }
    else if (!is_file || exists(original, error))
    {
        result = player->play_with_vlc();
        log_line("video: {} {} libvlc", utf8(name), result == 0 ? "plays with" : "can not be played with");
    }
    else
    {
        log_line("video: {} does not exist", utf8(original.native()));
    }

    return result;
}

void __cdecl player_stop(Player* player)
{
    player->stop();
}

int __cdecl player_will_play(Player* player)
{
    if (!player->playing())
        return 0;

    if (!std::exchange(player->skip, false))
        return 1;

    player->stop();
    log_line("video: intro skipped");
    return 0;
}

}

bool key(WPARAM key)
{
    if (key != VK_ESCAPE || !g_active || !g_active->playing())
        return false;

    g_active->stop();
    log_line("video: skipped by Esc");
    return true;
}

void init()
{
    const HMODULE library = GetModuleHandleW(L"libvlc.dll"), game = reinterpret_cast<HMODULE>(exe);
    std::vector<std::pair<void**, void*>> taken;
    bool complete = true;

    auto find = [&](auto*& real, const char* name) {
        real = reinterpret_cast<std::remove_reference_t<decltype(real)>>(GetProcAddress(library, name));

        if (!real)
            log_line("video: libvlc has no {}", name);

        complete &= real != nullptr;
    };
    auto take = [&](auto*& real, const char* name, auto* ours) {
        void** slot = patch::import_slot(game, "libvlc.dll", name);

        find(real, name);
        taken.emplace_back(slot, reinterpret_cast<void*>(ours));
        complete &= slot != nullptr;
    };

    take(vlc::new_instance, "libvlc_new", new_instance);
    take(vlc::release, "libvlc_release", release);
    take(vlc::media_new_path, "libvlc_media_new_path", media_new<&vlc::media_new_path>);
    take(vlc::media_new_location, "libvlc_media_new_location", media_new<&vlc::media_new_location>);
    take(vlc::media_new_as_node, "libvlc_media_new_as_node", media_new<&vlc::media_new_as_node>);
    take(vlc::media_release, "libvlc_media_release", media_release);
    take(vlc::player_new, "libvlc_media_player_new", player_new);
    take(vlc::player_release, "libvlc_media_player_release", player_release);
    take(vlc::player_set_media, "libvlc_media_player_set_media", player_set_media);
    take(vlc::player_set_hwnd, "libvlc_media_player_set_hwnd", player_set_hwnd);
    take(vlc::player_play, "libvlc_media_player_play", player_play);
    take(vlc::player_stop, "libvlc_media_player_stop", player_stop);
    take(vlc::player_will_play, "libvlc_media_player_will_play", player_will_play);
    find(vlc::video_set_key_input, "libvlc_video_set_key_input");
    find(vlc::video_set_mouse_input, "libvlc_video_set_mouse_input");

    /* all or none: libvlc is never given our objects */
    if (!complete)
    {
        log_line("video: not as expected, left as the game's");
        return;
    }

    for (const auto& [slot, ours] : taken)
        patch::set_pointer(slot, ours);
}

}
