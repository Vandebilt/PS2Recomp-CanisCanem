#pragma once

#include <cstdint>

// Bully (SLUS-21269) lets the player look around while running: when the stick of the camera moves and the other one is still, it notes
// down the way he runs and keeps to it until that one moves by a twentieth. The thumb on a DualShock 2 hardly ever was that still, so it
// let go by itself. A key always is, and so is the stick of a pad of today when it is pushed all the way: he would run straight on
// however much the camera was turned. So it notes down nothing, and he goes where the camera looks.
namespace ps2_host
{
    // What the game notes down when it is about to keep to the way he runs.
    inline uint8_t keepsHisWay() { return 0u; }
}
