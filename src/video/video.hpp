/*
 * The game's videos.
 *
 * The game plays them with 13 functions of libvlc (an instance, a media from
 * a path, a player with a window, play, will_play, stop). All of them are
 * PoqHD's (video.cpp):
 *
 * - movie_hd\<name>.mp4, when it is there, is played by Windows' Media
 *   Foundation (player.cpp) and shown by the GPU; libvlc is never started
 *   (its 358 plugins not loaded);
 * - without one the original file is played by the real libvlc, started then;
 * - a video that does not exist at all (the game asks for Logo2 and Logo3)
 *   counts as finished, as it did with libvlc.
 *
 * The game goes on when will_play says that the player is done: Esc stops the
 * video, which the game takes for its end.
 */
#pragma once

#include <windows.h>

#include <cstdint>
#include <memory>

namespace video
{

/* when the DLL is loaded: the game makes its libvlc instance before DirectDraw */
void init();

/* a key pressed: Esc ends the video playing; true: it was used (game thread) */
bool key(WPARAM key);

/* a picture of the video playing */
struct Frame
{
    const std::uint8_t* pixels;     /* BGRX, from its first row in memory */
    int pitch;
    bool bottom_up;                 /* that is the lowest */
    int w, h;
};

/* null: none plays (any thread) */
std::shared_ptr<const Frame> frame();

}
