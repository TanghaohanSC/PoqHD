/*
 * EasyRPG.dll, the story's engine: the build of it the addresses in these
 * sources are for, and the mistakes of its own code corrected in memory (the
 * scripts compiled into it have theirs in scripts.cpp). Each correction is
 * made only where the code is what it was written for; one that is not is
 * logged and the code left as it is.
 */
#pragma once

#include <windows.h>

namespace engine
{

void init();

/* EasyRPG.dll, if it is the build known (after init); null: another, or none */
BYTE* base();

}
