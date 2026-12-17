#include "base/files.hpp"

#include <windows.h>
#include <wil/resource.h>

std::optional<std::vector<std::uint8_t>> read_file(const std::filesystem::path& file)
{
    wil::unique_hfile h(CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    LARGE_INTEGER size;

    if (!h || !GetFileSizeEx(h.get(), &size) || size.HighPart)
        return std::nullopt;

    std::vector<std::uint8_t> data(size.LowPart);
    DWORD got;

    if (!ReadFile(h.get(), data.data(), size.LowPart, &got, nullptr) || got != size.LowPart)
        return std::nullopt;

    return data;
}

bool write_file(const std::filesystem::path& file, std::span<const std::uint8_t> data)
{
    wil::unique_hfile h(CreateFileW(file.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr));
    DWORD written;

    return h && WriteFile(h.get(), data.data(), static_cast<DWORD>(data.size()), &written, nullptr) && written == data.size() && FlushFileBuffers(h.get());
}

std::optional<std::uintmax_t> take_request(const std::filesystem::path& file)
{
    std::error_code error;
    const std::uintmax_t size = std::filesystem::file_size(file, error);

    if (error || !std::filesystem::remove(file, error))
        return std::nullopt;

    return size;
}
