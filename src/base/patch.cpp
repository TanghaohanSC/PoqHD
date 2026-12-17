#include "base/patch.hpp"

#include <MinHook.h>

#include <algorithm>
#include <cstring>

namespace patch
{

bool write(void* at, std::span<const BYTE> bytes)
{
    DWORD protection;

    if (!VirtualProtect(at, bytes.size(), PAGE_EXECUTE_READWRITE, &protection))
        return false;

    std::ranges::copy(bytes, static_cast<BYTE*>(at));
    VirtualProtect(at, bytes.size(), protection, &protection);
    FlushInstructionCache(GetCurrentProcess(), at, bytes.size());
    return true;
}

BYTE* jump_target(BYTE* code)
{
    return code[0] == 0xE9 ? code + 5 + at<int>(code, 1) : code;
}

void* set_pointer(void* slot, void* value)
{
    void* before = at<void*>(slot);

    return write_value(slot, value) ? before : nullptr;
}

void* set_rel32(BYTE* code, void* target)
{
    void* before = code + 5 + at<int>(code, 1);
    const auto rel = static_cast<int>(static_cast<BYTE*>(target) - (code + 5));

    return write_value(code + 1, rel) ? before : nullptr;
}

void* set_thunk(BYTE* module, DWORD thunk, DWORD target, void* hook)
{
    BYTE* code = module + thunk;

    return code[0] == 0xE9 && jump_target(code) == module + target ? set_rel32(code, hook) : nullptr;
}

void* set_detour(BYTE* function, std::span<const BYTE> prologue, void* hook)
{
    static const bool ready = MH_Initialize() == MH_OK;
    void* original;

    if (!ready || !std::ranges::equal(prologue, std::span(function, prologue.size())) ||
        MH_CreateHook(function, hook, &original) != MH_OK || MH_EnableHook(function) != MH_OK)
        return nullptr;

    return original;
}

const IMAGE_IMPORT_DESCRIPTOR* imports_of(HMODULE module)
{
    const auto& headers = at<IMAGE_NT_HEADERS>(module, at<IMAGE_DOS_HEADER>(module).e_lfanew);
    const DWORD rva = headers.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT].VirtualAddress;

    return rva ? &at<IMAGE_IMPORT_DESCRIPTOR>(module, rva) : nullptr;
}

void** import_slot(HMODULE module, const char* dll, const char* name)
{
    if (!module)
        return nullptr;

    for (const IMAGE_IMPORT_DESCRIPTOR* d = imports_of(module); d && d->Name; d++)
    {
        if (_stricmp(&at<char>(module, d->Name), dll) != 0 || !d->OriginalFirstThunk)
            continue;

        const auto* names = &at<IMAGE_THUNK_DATA>(module, d->OriginalFirstThunk);
        auto* slots = &at<void*>(module, d->FirstThunk);

        for (; names->u1.AddressOfData; names++, slots++)
        {
            const bool by_ordinal = IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal);

            if (by_ordinal != IS_INTRESOURCE(name))
                continue;

            if (by_ordinal ? IMAGE_ORDINAL(names->u1.Ordinal) == LOWORD(name) :
                             std::strcmp(at<IMAGE_IMPORT_BY_NAME>(module, names->u1.AddressOfData).Name, name) == 0)
                return slots;
        }
    }

    return nullptr;
}

}
