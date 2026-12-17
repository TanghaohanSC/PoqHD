/*
 * The camera's smooth pans (CViewPort): the engine truncated each step to
 * whole pixels, so diagonal pans moved unevenly and drifted toward the axes;
 * the remainder is carried to the next step.
 */
#pragma once

namespace camera
{

void init();

}
