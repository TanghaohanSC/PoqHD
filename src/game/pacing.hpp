/*
 * Frame pacing: the game's clock and the display's (the pacing setting).
 */
#pragma once

namespace pacing
{

void init();

/* the game's clock follows the display: each frame is to be shown at its refresh */
bool locked();

/* a display's refreshes in a tick of the game's clock locked to it; 0: at this rate (Hz) the game's speed would be more than 6% off */
int refreshes_a_tick(double rate);

/* the display has another mode: its refreshes are measured anew */
void display_changed();

}
