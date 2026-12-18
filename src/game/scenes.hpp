/*
 * Mistakes in the original's scene files (scene\...\*.ONT: what stands in a
 * scene, lines of name=value, GBK), mended as the game reads them. Each fix
 * names what it changes; a file that is not as expected there is left as it
 * is and logged.
 */
#pragma once

#include <optional>
#include <string>
#include <string_view>

namespace scenes
{

/* there are fixes for the file (its name) */
bool mends(std::string_view name);

/* the file mended; nothing: as it is */
std::optional<std::string> mend(std::string_view name, std::string_view text);

}
