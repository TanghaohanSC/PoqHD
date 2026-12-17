#include "game/address_space.hpp"

#include "base/config.hpp"
#include "base/files.hpp"
#include "base/log.hpp"
#include "base/patch.hpp"
#include "base/text.hpp"

#include <span>

namespace address_space
{

namespace
{

using Path = std::filesystem::path;

/* the file header of an executable in memory or as a file; null: it is not one */
IMAGE_FILE_HEADER* header_of(std::span<BYTE> image)
{
    if (image.size() < sizeof(IMAGE_DOS_HEADER) || at<WORD>(image.data()) != IMAGE_DOS_SIGNATURE)
        return nullptr;

    size_t pe = at<IMAGE_DOS_HEADER>(image.data()).e_lfanew;

    if (pe + sizeof(IMAGE_NT_HEADERS32) > image.size() || at<DWORD>(image.data(), pe) != IMAGE_NT_SIGNATURE)
        return nullptr;

    return &at<IMAGE_NT_HEADERS32>(image.data(), pe).FileHeader;
}

/* next in the place of file, which is kept as old */
bool exchange(const Path& file, const Path& old, const Path& next)
{
    if (!MoveFileExW(file.c_str(), old.c_str(), 0))
        return false;

    if (MoveFileExW(next.c_str(), file.c_str(), 0))
        return true;

    DWORD error = GetLastError();

    MoveFileExW(old.c_str(), file.c_str(), 0);
    SetLastError(error);
    return false;
}

}

void init()
{
    wchar_t name[MAX_PATH];
    Path file = std::wstring_view(name, GetModuleFileNameW(nullptr, name, std::size(name)));
    Path old = file.native() + L".2gb", next = file.native() + L".4gb";

    /* left from the start that replaced the file; no longer in use */
    DeleteFileW(old.c_str());
    DeleteFileW(next.c_str());

    IMAGE_FILE_HEADER* running = header_of({ exe, 0x1000 });

    if (running && running->Characteristics & IMAGE_FILE_LARGE_ADDRESS_AWARE)
    {
        log_line("memory: 4 GB address space");
        return;
    }

    if (!ini_int(L"memory_4gb", 1))
    {
        log_line("memory: 2 GB address space (memory_4gb=0)");
        return;
    }

    auto image = read_file(file);
    IMAGE_FILE_HEADER* header = image ? header_of(*image) : nullptr;

    if (!header)
    {
        log_line("memory: 2 GB address space, {} could not be read", utf8(file.native()));
        return;
    }

    if (header->Characteristics & IMAGE_FILE_LARGE_ADDRESS_AWARE)
    {
        log_line("memory: 2 GB address space now, 4 GB from the next start");
        return;
    }

    header->Characteristics |= IMAGE_FILE_LARGE_ADDRESS_AWARE;

    if (write_file(next, *image) && exchange(file, old, next))
    {
        log_line("memory: 2 GB address space now, {} set to 4 GB from the next start", utf8(file.native()));
        return;
    }

    DWORD error = GetLastError();

    DeleteFileW(next.c_str());
    log_line("memory: 2 GB address space, {} could not be changed (error {})", utf8(file.native()), error);
}

}
