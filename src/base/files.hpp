/*
 * Whole files read and written.
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <vector>

/* nothing: not there, or not readable */
std::optional<std::vector<std::uint8_t>> read_file(const std::filesystem::path& file);

/* on the disk when it returns */
bool write_file(const std::filesystem::path& file, std::span<const std::uint8_t> data);

/* the file is there: it is deleted (the development build's requests, <game>\trace and the like), its size */
std::optional<std::uintmax_t> take_request(const std::filesystem::path& file);
