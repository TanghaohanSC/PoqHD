#include "base/image.hpp"

#include "base/files.hpp"

#include "lodepng.h"
#include "stb_image_resize2.h"

Image png_decode(std::span<const std::uint8_t> png)
{
    Image image;
    unsigned w = 0, h = 0;

    if (lodepng::decode(image.px, w, h, png.data(), png.size()) != 0)
        return {};

    image.w = static_cast<int>(w);
    image.h = static_cast<int>(h);
    return image;
}

Image png_read(const std::filesystem::path& file)
{
    auto data = read_file(file);

    return data ? png_decode(*data) : Image();
}

bool png_write(const std::filesystem::path& file, const Image& image)
{
    std::vector<std::uint8_t> png;

    return image && lodepng::encode(png, image.px, image.w, image.h) == 0 && write_file(file, png);
}

Image reduced(const Image& image, Size to)
{
    Image small(to.w, to.h);

    /* its box filter: for a whole ratio the mean, else with the edges' share */
    if (!image || !stbir_resize(image.px.data(), image.w, image.h, 0, small.px.data(), to.w, to.h, 0, STBIR_RGBA, STBIR_TYPE_UINT8,
            STBIR_EDGE_CLAMP, STBIR_FILTER_BOX))
        return {};

    return small;
}
