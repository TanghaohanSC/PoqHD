/*
 * PoqHD's own picture library: a library of the game's kind (PoqHD\poqhd.lib,
 * made by hdart/library.py) with the pictures PoqHD adds to the game. The game
 * knows its libraries by a list (Res\Combination.json: a name and a range of
 * picture numbers each); PoqHD's is added to that list as the game reads it,
 * and the game then reads its pictures as it reads its own. Their redrawn
 * versions are with the others (PoqHD\hdart).
 */
#pragma once

#include <optional>
#include <string>
#include <string_view>

namespace library
{

/* the library's first number: the megabyte of numbers after the game's last library */
constexpr int first = 13631488;

/* its pictures as a table names them (each a picture and, the number after it, the record a table names) */
constexpr int magazine = first + 1;     /* 《大众软件》 in the bag: the cover of the issue the game was on */

/* the game has the library: its pictures' numbers can be named (the game reads its list before any table) */
bool added();

/* the file (its name) is the game's list of libraries */
bool lists(std::string_view name);

/* the list with PoqHD's library added; nothing: as it is */
std::optional<std::string> list(std::string_view name, std::string_view text);

}
