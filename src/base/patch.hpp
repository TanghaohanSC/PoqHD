/*
 * The game's code and data changed in memory: POQ.exe's code is encrypted on
 * disk (SteamStub), so nothing is patched there.
 *
 * Functions are taken over where a call goes through a pointer or a jump (an
 * import, a vtable's slot, an incremental link thunk: jmp rel32) by changing
 * that; detour takes over any function. Each gives where it went before, to
 * be called on, null: not changed (it is not what was expected).
 */
#pragma once

#include <windows.h>

#include <cstddef>
#include <cstdint>
#include <span>

/* the T at offset bytes into an object of the game's */
template <class T> T& at(void* object, std::ptrdiff_t offset = 0)
{
    return *reinterpret_cast<T*>(static_cast<BYTE*>(object) + offset);
}

template <class T> const T& at(const void* object, std::ptrdiff_t offset = 0)
{
    return *reinterpret_cast<const T*>(static_cast<const BYTE*>(object) + offset);
}

/* the game's method in slot of an object's vtable, called */
template <class R = void, class... Args> R call_virtual(void* object, int slot, Args... args)
{
    using Method = R(__thiscall*)(void*, Args...);

    return reinterpret_cast<Method>(at<void**>(object)[slot])(object, args...);
}

/* POQ.exe in memory (not inline: each source file has its own, there before its other globals, which are made with it) */
BYTE* const exe = reinterpret_cast<BYTE*>(GetModuleHandleW(nullptr));

/* POQ.exe's function at an address (from its base) as an F */
template <class F> F* exe_function(DWORD rva)
{
    return reinterpret_cast<F*>(exe + rva);
}

namespace patch
{

/* the bytes at at replaced */
bool write(void* at, std::span<const BYTE> bytes);

template <class T> bool write_value(void* at, const T& value)
{
    return write(at, { reinterpret_cast<const BYTE*>(&value), sizeof(value) });
}

/* where code at at goes: through its jump (a thunk), else at itself */
BYTE* jump_target(BYTE* at);

void* set_pointer(void* slot, void* value);
void* set_rel32(BYTE* at, void* target);
void* set_thunk(BYTE* module, DWORD thunk, DWORD target, void* hook);
void* set_detour(BYTE* function, std::span<const BYTE> prologue, void* hook);

/* a module's import descriptors, the last without a name; null: it has none */
const IMAGE_IMPORT_DESCRIPTOR* imports_of(HMODULE module);

/* where module's import of dll!name (or an ordinal: MAKEINTRESOURCEA) is kept; null: it has none */
void** import_slot(HMODULE module, const char* dll, const char* name);

/* a pointer: an import, a vtable's slot */
template <class F> F* pointer(void* slot, F* hook)
{
    return reinterpret_cast<F*>(set_pointer(slot, reinterpret_cast<void*>(hook)));
}

/* the call or jump at at (E8/E9 rel32) */
template <class F> F* rel32(BYTE* at, F* hook)
{
    return reinterpret_cast<F*>(set_rel32(at, reinterpret_cast<void*>(hook)));
}

/* module's thunk (its address from the module's base), if it goes to target */
template <class F> F* thunk(BYTE* module, DWORD thunk, DWORD target, F* hook)
{
    return reinterpret_cast<F*>(set_thunk(module, thunk, target, reinterpret_cast<void*>(hook)));
}

/* a function, if it starts with these bytes (the build of the game PoqHD is made for) */
template <class F> F* detour(BYTE* function, std::span<const BYTE> prologue, F* hook)
{
    return reinterpret_cast<F*>(set_detour(function, prologue, reinterpret_cast<void*>(hook)));
}

/* each slot of module's import tables: visit(void*& slot), which may change it (write_value) */
template <class Visit> void each_import(HMODULE module, Visit visit)
{
    for (const IMAGE_IMPORT_DESCRIPTOR* d = imports_of(module); d && d->Name; d++)
        for (void** slot = &at<void*>(module, d->FirstThunk); *slot; slot++)
            visit(*slot);
}

template <class F> F* import(HMODULE module, const char* dll, const char* name, F* hook)
{
    void** slot = import_slot(module, dll, name);

    return slot ? pointer(slot, hook) : nullptr;
}

}
