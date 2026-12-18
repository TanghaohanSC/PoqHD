#include "base/log.hpp"

#include <windows.h>
#include <wil/resource.h>

#include <algorithm>
#include <mutex>
#include <string>
#include <vector>

namespace
{

namespace fs = std::filesystem;

constexpr std::size_t kept = 30;

std::mutex g_lock;
wil::unique_hfile g_file;

/* development: the log of the run before moved to poqhd_logs\<when it was last written>.log beside it, the oldest there removed */
[[maybe_unused]] void keep(const fs::path& file)
{
    WIN32_FILE_ATTRIBUTE_DATA data;
    SYSTEMTIME utc, t;

    if (!GetFileAttributesExW(file.c_str(), GetFileExInfoStandard, &data) || !FileTimeToSystemTime(&data.ftLastWriteTime, &utc)
        || !SystemTimeToTzSpecificLocalTime(nullptr, &utc, &t))
        return;

    const fs::path folder = file.parent_path() / L"poqhd_logs";
    std::vector<fs::path> logs;
    std::error_code error;

    fs::create_directories(folder, error);
    fs::rename(file, folder / std::format(L"{:04}-{:02}-{:02}_{:02}-{:02}-{:02}.log", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond),
        error);

    for (fs::directory_iterator f(folder, error), end; !error && f != end; f.increment(error))
        if (f->path().extension() == L".log")
            logs.push_back(f->path());

    std::ranges::sort(logs);        /* by name: by time */

    for (std::size_t i = 0; i + kept < logs.size(); i++)
        fs::remove(logs[i], error);
}

}

void log_open(const std::filesystem::path& file)
{
    {
        std::scoped_lock lock(g_lock);

        if constexpr (dev_build)
            keep(file);

        g_file.reset(CreateFileW(file.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr));
    }

    SYSTEMTIME t;

    GetLocalTime(&t);
    log_line("PoqHD {}{}, {:04}-{:02}-{:02}", version, dev_build ? " development build" : "", t.wYear, t.wMonth, t.wDay);
}

/* written through to the system at once: what was logged is there when the game crashes */
void log_write(std::string_view line)
{
    std::scoped_lock lock(g_lock);

    if (!g_file)
        return;

    std::string text;
    DWORD written;

    if constexpr (dev_build)
    {
        SYSTEMTIME t;

        GetLocalTime(&t);
        text = std::format("{:02}:{:02}:{:02}.{:03} ", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
    }

    text += line;
    text += "\r\n";
    WriteFile(g_file.get(), text.data(), static_cast<DWORD>(text.size()), &written, nullptr);
}
