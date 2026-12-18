/*
 * Wrong characters in the original's texts, put right: a character typed for
 * another that sounds or looks like it, one left out or typed twice, a name
 * spelled another way than everywhere else. The texts of the .dlg files (the
 * story's pages, what is said, the encyclopedia) are corrected as the game
 * reads the files; what the scripts compiled into EasyRPG.dll say, in memory.
 * Each correction names its text and the characters it changes; a text that
 * has not those characters is logged and left as it is.
 */
#pragma once

#include <optional>
#include <string>
#include <string_view>

namespace texts
{

/* there are corrections for the .dlg file (its file's name) */
bool mends(std::string_view name);

/* the file with its texts corrected; nothing: as it is */
std::optional<std::string> mend(std::string_view name, std::string_view file);

/* EasyRPG.dll's strings corrected (after engine::init) */
void init();

}
