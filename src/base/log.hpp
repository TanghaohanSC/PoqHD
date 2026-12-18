/*
 * The log, <game>\poqhd.log (UTF-8), begun again at each start with the
 * version and the build.
 *
 *   log_line("sound: {}, {} Hz", name, rate);
 *
 * Any thread. Nothing is written before log_open.
 *
 * The development build is the one played with to find what is wrong: its
 * lines begin with the time of day (a screenshot's name has it too), and the
 * logs of its earlier runs are kept, <game>\poqhd_logs\<when last written>.log,
 * the newest 30.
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
