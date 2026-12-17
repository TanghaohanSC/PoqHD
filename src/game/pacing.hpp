/*
 * Frame pacing: the game's clock and the display's (the pacing setting).
 */
#pragma once

namespace pacing
{

void init();

/* the game's clock follows the display: each frame is to be shown at its refresh */
bool locked();

}
