#pragma once

struct Size
{
    int w, h;

    bool operator==(const Size&) const = default;
};

/* a rectangle by its top left and size */
struct Place
{
    int x, y, w, h;
};
