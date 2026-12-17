#include "gfx3d.hpp"

namespace gfx3d
{

Classes g_class;
HMODULE g_module;

namespace
{

thread_local int t_depth;

void* class_vtbl(const char* name)
{
    return reinterpret_cast<void*>(GetProcAddress(g_module, name));
}

}

bool init()
{
    g_module = GetModuleHandleA("Gfx3D.dll");

    if (!g_module)
        return false;

    g_class.sbmp = class_vtbl("??_7SBMP@@6B@");
    g_class.rtbmp = class_vtbl("??_7RTBMP@@6B@");
    g_class.cdd = class_vtbl("??_7CDD@@6B@");
    g_class.dbuf = class_vtbl("??_7DBUF@@6B@");
    g_class.windbuf = class_vtbl("??_7WINDBUF@@6B@");
    g_class.vpaper = class_vtbl("??_7VPaper@@6B@");
    return g_class.sbmp && g_class.rtbmp && g_class.cdd;
}

bool take(const char* name, void* hook, void** orig)
{
    auto* at = reinterpret_cast<BYTE*>(GetProcAddress(g_module, name));

    if (!at || IsBadReadPtr(at, 5) || at[0] != 0xE9)
    {
        poqhd_log("draw: Gfx3D's %s is not where expected\n", name);
        return false;
    }

    void* was = poqhd_patch_rel32(at, hook);

    if (!was)
        return false;

    *orig = was;
    return true;
}

Inside::Inside() : outer(t_depth == 0)
{
    t_depth++;
}

Inside::~Inside()
{
    t_depth--;
}

bool inside()
{
    return t_depth > 0;
}

}
