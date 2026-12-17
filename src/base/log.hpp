/*
 * The log, <game>\poqhd.log (UTF-8), begun again at each start.
 *
 *   log_line("sound: {}, {} Hz", name, rate);
 *
 * Any thread. Nothing is written before log_open.
 */
#pragma once

#include "base/build.hpp"

#include <filesystem>
#include <format>
#include <string_view>

void log_open(const std::filesystem::path& file);
void log_write(std::string_view line);

template <class... Args> void log_line(std::format_string<Args...> fmt, Args&&... args)
{
    log_write(std::format(fmt, std::forward<Args>(args)...));
}

/* a line in the log of the development build only */
template <class... Args> void dev_log(std::format_string<Args...> fmt, Args&&... args)
{
    if constexpr (dev_build)
        log_write(std::format(fmt, std::forward<Args>(args)...));
}
