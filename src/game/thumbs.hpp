/*
 * The saves' thumbnails, redrawn.
 */
#pragma once

#include "base/image.hpp"

#include <cstdint>
#include <filesystem>

namespace thumbs
{

void init();

/* the game opens a file: a thumbnail's redrawn versions are known from now on */
void read(const std::filesystem::path& file);

/* the part of the view a thumbnail shows, as the GPU drew it (render thread; draw::shot's other end) */
void taken(Image view, std::uint32_t hash, int scale, const std::filesystem::path& png);

}
