/*
 * Mistakes in the original's data tables (Data\*.txt, tab separated), mended
 * as the game reads them. Each fix names the row and the value it changes; a
 * table that is not as expected there is left as it is and logged, never
 * mended blindly.
 */
#pragma once

#include <optional>
#include <string>
#include <string_view>

namespace tables
{

/* there are fixes for the table (its file's name) */
bool mends(std::string_view name);

/* the table mended; nothing: as it is */
std::optional<std::string> mend(std::string_view name, std::string_view text);

}
