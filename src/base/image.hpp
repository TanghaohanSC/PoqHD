/*
 * Pictures in memory and PNG files (lodepng), made smaller (stb_image_resize2).
 */
#pragma once

#include "base/size.hpp"

#include <cstdint>
#include <filesystem>
#include <span>
#include <vector>

/* RGBA, 8 bits a channel, the colour not multiplied by alpha */
struct Image
{
    int w = 0, h = 0;
    std::vector<std::uint8_t> px;

    Image() = default;
    Image(int width, int height) : w(width), h(height), px(static_cast<std::size_t>(width) * height * 4) {}

    explicit operator bool() const { return !px.empty(); }
    Size size() const { return { w, h }; }
    std::uint8_t* at(int x, int y) { return px.data() + (static_cast<std::size_t>(y) * w + x) * 4; }
    const std::uint8_t* at(int x, int y) const { return px.data() + (static_cast<std::size_t>(y) * w + x) * 4; }
};

/* empty: not a PNG, not there */
Image png_decode(std::span<const std::uint8_t> png);
Image png_read(const std::filesystem::path& file);

bool png_write(const std::filesystem::path& file, const Image& image);

/* each pixel the mean of those it covers, their colours weighted by alpha (a see-through pixel's does not show) */
Image reduced(const Image& image, Size to);
