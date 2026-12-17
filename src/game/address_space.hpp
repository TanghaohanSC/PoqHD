/*
 * 4 GB of address space. A 32-bit process gets 2 GB unless its executable has
 * IMAGE_FILE_LARGE_ADDRESS_AWARE set in the file header; Windows reads that
 * when the process starts, so it can not be changed while the game runs.
 *
 * A running executable can not be written, but it can be renamed: a copy of
 * Poq.exe with the flag set takes its place and is used from the next start,
 * the old file is deleted then. Nothing else in the file changes. When Steam
 * restores the original file (verify, update) this simply happens again.
 * memory_4gb=0 turns it off (an executable already changed stays so).
 */
#pragma once

namespace address_space
{

void init();

}
