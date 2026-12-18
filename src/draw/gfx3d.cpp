#include "draw/gfx3d.hpp"

#include "base/log.hpp"

#include <unordered_map>

namespace gfx3d
{

Classes g_class;
HMODULE g_module;

namespace
{

thread_local int t_depth;

std::unordered_map<BYTE*, void*> g_taken;   /* the thunks taken: where they went */

BYTE* exported(const char* name)
{
    return reinterpret_cast<BYTE*>(GetProcAddress(g_module, name));
}

void* take_at(BYTE* thunk, const char* name, void* hook)
{
    if (!thunk || thunk[0] != 0xE9)
    {
        log_line("draw: Gfx3D's {} is not where expected", name);
        return nullptr;
    }

    void* was = patch::set_rel32(thunk, hook);

    if (was)
        g_taken[thunk] = was;

    return was;
}

}

bool init()
{
    g_module = GetModuleHandleW(L"Gfx3D.dll");

    if (!g_module)
        return false;

    g_class.sbmp = exported("??_7SBMP@@6B@");
    g_class.rtbmp = exported("??_7RTBMP@@6B@");
    g_class.cdd = exported("??_7CDD@@6B@");
    return g_class.sbmp && g_class.rtbmp && g_class.cdd;
}

Class class_of(BYTE* o)
{
    constexpr int who_am_i = 0x34 / 4;      /* DBUF::WhoAmI: CDD 0, SBMP 4 */
    static std::unordered_map<void*, Class> seen;
    void* v = vtbl(o);

    if (v == g_class.rtbmp)
        return Class::rtbmp;

    if (v == g_class.sbmp)
        return Class::sbmp;

    if (v == g_class.cdd)
        return Class::cdd;

    if (auto known = seen.find(v); known != seen.end())
        return known->second;

    const int who = call_virtual<int>(o, who_am_i);
    const Class c = who == 0 ? Class::cdd : who == 4 ? Class::sbmp : Class::other;

    log_line("draw: class with vtable {} is {}", v, c == Class::cdd ? "a CDD" : c == Class::sbmp ? "an SBMP" : "not known");
    seen[v] = c;
    return c;
}

void* take_thunk(const char* name, void* hook)
{
    return take_at(exported(name), name, hook);
}

void* take_delete_thunk(void* vtable, void* hook)
{
    return take_at(at<BYTE*>(vtable), "deleting destructor", hook);
}

void* original_of(const char* name)
{
    BYTE* thunk = exported(name);

    if (auto taken = g_taken.find(thunk); taken != g_taken.end())
        return taken->second;

    return thunk ? patch::jump_target(thunk) : nullptr;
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
