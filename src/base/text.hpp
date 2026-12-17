/*
 * Text between the encodings met here: UTF-8 (PoqHD's files, the log), GBK
 * (the game's files and strings, whatever the system's language), the
 * system's code page (the game's paths), UTF-16 (Windows).
 */
#pragma once

#include <filesystem>
#include <string>
#include <string_view>

inline constexpr unsigned code_page_system = 0;     /* CP_ACP */
inline constexpr unsigned code_page_gbk = 936;
inline constexpr unsigned code_page_utf8 = 65001;

/* characters the code page has not: its default character */
std::string encode(std::wstring_view text, unsigned code_page);

/* bytes that are no text in the code page: U+FFFD, or the code page's */
std::wstring decode(std::string_view text, unsigned code_page);

inline std::string utf8(std::wstring_view text) { return encode(text, code_page_utf8); }

/* a text of PoqHD's (UTF-8) for the game */
inline std::string gbk_of(std::string_view text) { return encode(decode(text, code_page_utf8), code_page_gbk); }

/* a path as the game names it: its folder comes from GetModuleFileNameA, and it opens it as such */
inline std::filesystem::path game_path(std::string_view name) { return decode(name, code_page_system); }
