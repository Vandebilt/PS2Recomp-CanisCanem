#pragma once

#include "runtime/ps2_picture_step.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <utility>

// Aiming in Bully (SLUS-21269), over his shoulder or through a sight. In each picture the game keeps a part of the speed at which the
// view was turning, less the less the stick is pushed, and adds a push: it settles where what is lost and what is added are the same.
// With five times as many pictures the pushes are five times smaller, but as much is lost in each, so a stick that is not all the way
// hardly moved anything. And a mouse, that has to go through that stick, moved nothing unless it was thrown. So the speed settles where it did on
// the console, and the mouse turns the view by itself; also when he walks. The code of the game asks for these where tools/bully_physics_patch.py puts them.
namespace ps2_host
{
    // What the push has to be multiplied by for `speed = speed * kept + push` to settle where it did, once what is kept in a picture is
    // factorFor(kept) and the push counts how long the picture is.
    inline float settleFor(float kept, uint32_t step)
    {
        const float pictures = consolePictures(step);
        if (pictures == 1.0f || kept >= 0.9999f)
            return 1.0f;
        kept = std::max(kept, 0.0f);
        return (1.0f - std::pow(kept, pictures)) / ((1.0f - kept) * pictures);
    }

    // What is kept of the speed, and then the push that goes with it. Only the thread of the game asks.
    inline float g_aimSettles = 1.0f;
    inline float aimKeeps(float kept, uint32_t step)
    {
        g_aimSettles = settleFor(kept, step);
        return factorFor(kept, step);
    }
    inline float aimGains(float push) { return push * std::exchange(g_aimSettles, 1.0f); }

    // How far the mouse has moved since the last time that this was asked, in radians: to the right, or down. While somebody asks it is not
    // for the stick; and what it moved while nobody did, for a tenth of a second or more, does not count.
    double aimMouse(bool pitch);

    // How much closer things look, from how wide the view is and how wide it is when he walks: a float and a whole number, in degrees.
    inline double aimWidth(uint32_t wide, uint32_t usual)
    {
        float degrees;
        std::memcpy(&degrees, &wide, sizeof(degrees));
        return usual == 0u || !(degrees > 0.0f) ? 1.0 : std::clamp(static_cast<double>(degrees) / static_cast<double>(usual), 0.05, 1.0);
    }

    // What the game adds to where he looks: degrees to the left; and up, as a part of the way from the lowest that he can look to the
    // highest (floats, in degrees). It goes slowly to where it is told, which is right for a stick; a mouse is already there, so what it
    // adds to where it is told is added to where it is as well: aimMouseNow, once.
    inline constexpr double kDegrees = 57.29577951308232;
    inline float g_aimUp = 0.0f;
    inline float aimMouseYaw(uint32_t wide, uint32_t usual) { return static_cast<float>(-aimMouse(false) * kDegrees * aimWidth(wide, usual)); }
    inline float aimMousePitch(uint32_t from, uint32_t to, uint32_t wide, uint32_t usual, uint8_t inverted)
    {
        float ends[2];
        std::memcpy(&ends[0], &from, sizeof(from));
        std::memcpy(&ends[1], &to, sizeof(to));
        const double turned = aimMouse(true) * (inverted != 0u ? -1.0 : 1.0), way = std::fabs(static_cast<double>(ends[1]) - static_cast<double>(ends[0]));
        g_aimUp = way > 1.0 ? static_cast<float>(-turned * kDegrees * aimWidth(wide, usual) / way) : 0.0f;
        return g_aimUp;
    }
    inline float aimMouseNow() { return std::exchange(g_aimUp, 0.0f); }

    // And the camera that follows him (0x46c170). Its stick rests until it is pushed by more than half, so a slow mouse did nothing, and it
    // never turned faster than the stick can. It turns by as many degrees as it is told, and goes up, to look down, by metres: what the angle
    // comes to from three and a half of them, which is what it takes (measured). 0x6c7056 is the option of the game that turns it upside down.
    inline constexpr double kFollowsFrom = 3.5;
    // Some of the small games (locks, the fair, the darts) are played with that stick while the camera goes on following him: then the mouse is
    // for the stick. The one being played is where 0x5e6e6c says, and whether it has begun, in its fifth byte.
    inline bool playsSmallGame(const uint8_t *rdram)
    {
        uint32_t game;
        std::memcpy(&game, rdram + 0x5E6E6Cu, sizeof(game));
        return game != 0u && rdram[(game + 4u) & 0x01FFFFFFu] != 0u;
    }
    inline float walkMouseYaw(const uint8_t *rdram) { return playsSmallGame(rdram) ? 0.0f : static_cast<float>(-aimMouse(false) * kDegrees); }
    inline float walkMouseUp(const uint8_t *rdram)
    {
        return playsSmallGame(rdram) ? 0.0f : static_cast<float>(aimMouse(true) * (rdram[0x6C7056u] != 0u ? -kFollowsFrom : kFollowsFrom));
    }
}
