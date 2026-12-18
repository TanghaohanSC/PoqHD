/*
 * Mistakes in the original's quest scripts, corrected in memory. The scripts
 * are C++ compiled into EasyRPG.dll, a class for each room, character and
 * thing of the story, so a correction is a change of that code: a name it
 * asks for, a number it gives, a method of a class taken over. Each is made
 * only where the code is what the correction was written for; one that is
 * not is logged and the script left as it is.
 */
#pragma once

namespace scripts
{

/* (after engine::init) */
void init();

}
