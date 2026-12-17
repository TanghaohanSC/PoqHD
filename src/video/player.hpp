/*
 * MP4 files (H.264 and AAC) played by Windows' Media Foundation: the pictures
 * go to the GPU (video::frame), the sound to PoqHD's engine, whose position
 * is the clock.
 */
#pragma once

#include <filesystem>
#include <memory>

namespace video
{

class Playback
{
public:
    /* started; null: it can not be played (no Media Foundation, as on Windows N, or not such a file) */
    static std::unique_ptr<Playback> start(const std::filesystem::path& file);

    /* stops it: nothing more is shown */
    ~Playback();

    bool playing() const;
    void stop();

private:
    struct State;       /* its thread's too: one that does not stop in time ends by itself */

    explicit Playback(std::shared_ptr<State> state);

    std::shared_ptr<State> state;
};

}
