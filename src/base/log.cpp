#include "base/log.hpp"

#include <windows.h>
#include <wil/resource.h>

#include <mutex>
#include <string>

namespace
{

std::mutex g_lock;
wil::unique_hfile g_file;

}

void log_open(const std::filesystem::path& file)
{
    std::scoped_lock lock(g_lock);

    g_file.reset(CreateFileW(file.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr));
}

/* written through to the system at once: what was logged is there when the game crashes */
void log_write(std::string_view line)
{
    std::scoped_lock lock(g_lock);

    if (!g_file)
        return;

    std::string text(line);
    DWORD written;

    text += "\r\n";
    WriteFile(g_file.get(), text.data(), static_cast<DWORD>(text.size()), &written, nullptr);
}
