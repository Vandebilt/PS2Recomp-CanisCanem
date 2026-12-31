#pragma once

#include <cstdint>
#include <cstring>

// Bully (SLUS-21269) has twenty trails, the ribbons that wheels, blows and things in the air leave behind. Whatever leaves one adds a
// point to it in every picture, up to some thirty of them, and in every picture each trail gets older and thinner. That is a second of
// the console and a fifth of one at 144 pictures per second, where they were five times shorter. So points are added, and trails get
// older, once for each picture of the console, and in between the last point goes on with what leaves it.
namespace ps2_host
{
    namespace trails
    {
        inline uint8_t *at(uint8_t *ram, uint32_t address) { return ram + (address & 0x1FFFFFFu); }

        inline int32_t read(uint8_t *ram, uint32_t address)
        {
            int32_t value;
            std::memcpy(&value, at(ram, address), sizeof(value));
            return value;
        }
    }

    // Where the game looks whether one of them is over, to go on to the next: neither is there anything to do with it when no picture of
    // the console ends in this one. It notes on the way that there are some, and so does this. `turns`: see turnsFor.
    inline uint32_t trailRests(uint8_t *ram, uint32_t all, uint32_t over, int32_t turns)
    {
        if (turns != 0 || (over & 0xFFu) != 0u)
            return over;
        *trails::at(ram, all + 0x3FC4u) = 1u;
        return 1u;
    }

    // Where the game reads how many points a trail has, to write the next one after them and count it: the last one is that next one.
    inline int32_t trailPoints(uint8_t *ram, uint32_t trail, int32_t points, int32_t turns)
    {
        if (turns != 0 || points <= 0 || points >= trails::read(ram, trail + 0xCu))
            return points;
        --points;
        std::memcpy(trails::at(ram, trail + 4u), &points, sizeof(points));
        return points;
    }

    // Once it has all that fit, the place of the oldest is for the next, and `next` is the oldest from then on: not yet.
    inline int32_t trailOldest(int32_t next, int32_t turns)
    {
        return turns != 0 ? next : next - 1;
    }
}
