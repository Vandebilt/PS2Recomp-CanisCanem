#pragma once

#include "runtime/ee_scheduler.h" // for whoever asks it for the clock

#include <cstdint>

// Bully (SLUS-21269) stops while a bank of sounds comes or goes, for a new place or a mission: once in every refresh it looks whether
// the console's other processor has finished, up to two hundred times or five hundred. Dozens of refreshes went by, which on the console
// the disc needed and here are only seen as a hitch. So it looks again after a millisecond, and gives up after the same time as on the
// console. The other half of that wait is in the modules of the disc: see tools/bully_sound_patch.py.
namespace ps2_host
{
    // Who waits for the next refresh only to ask again.
    inline bool asksForBanks(uint32_t back)
    {
        switch (back)
        {
        case 0x3ED6D8u: // whether it is there
        case 0x3EEC10u:
        case 0x3ED79Cu: // whether it is gone
        case 0x3EEF30u:
        case 0x3EEFFCu:
        case 0x3EFDD0u:
        case 0x3EFEDCu:
            return true;
        default:
            return false;
        }
    }

    // In the loop that waits for the next refresh: how many there have been, until it is not what it was. `cycle`: the clock of the
    // console, of which there are 294912 in a millisecond; `back`: who waits.
    inline uint32_t bankRefresh(uint64_t cycle, uint32_t back, uint32_t now)
    {
        static thread_local uint64_t s_until = 0u;
        if (!asksForBanks(back))
            return now;
        if (s_until == 0u || s_until > cycle + 294912u)
            s_until = cycle + 294912u;
        if (cycle < s_until)
            return now;
        s_until = 0u;
        return ~now;
    }

    // How many times it looks: the refreshes of the console, in milliseconds.
    inline constexpr int32_t bankLooks(int32_t refreshes) { return refreshes * 1000 / 60; }

    // Whether it goes on looking, after so many times: two hundred refreshes.
    inline constexpr bool bankLooksAgain(int32_t times) { return times < bankLooks(200); }
}
