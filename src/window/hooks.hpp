/*
 * System functions replaced for the game's own modules (POQ.exe, Gfx3D.dll
 * and the like): in their import tables, so that the system's and the other
 * libraries' own calls are not touched.
 */
#pragma once

namespace hooks
{

struct Replacement
{
    const char* dll;
    const char* name;
    void* function;
};

/* what is replaced is found, and the modules loaded so far are changed (when the DLL is loaded) */
void init();

/* the modules loaded since */
void apply();

}
