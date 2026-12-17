/*
 * The camera (CViewPort).
 *
 * - Its smooth pans: the engine truncated each step to whole pixels, so
 *   diagonal pans moved unevenly and drifted toward the axes; the remainder is
 *   carried to the next step.
 * - A map smaller than the view is shown in the middle, not in the top left
 *   corner.
 * - A view made larger or smaller (a new resolution in the game) keeps what it
 *   shows in the middle.
 */
#pragma once

namespace camera
{

void init();

}
