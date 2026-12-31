#ifndef PS2_LOST_CAMERA_H
#define PS2_LOST_CAMERA_H

// The town of Bully is some 1,500 metres across, and it loads the ground around the camera square by square from where it was. If a
// division by zero ever sends the camera to 10^33 metres it never gets there, and it stops for good, on the console as well. With this
// the ground stays where it can, and the camera, that is worked out again in every picture, comes back by itself.
namespace ps2_host
{
    // Where the ground is loaded, along the town or across it: in the middle, if it cannot be a place of it.
    inline float withinTown(float metres)
    {
        return metres > -4000.0f && metres < 4000.0f ? metres : 0.0f; // what is not a number is not either
    }
}

#endif
