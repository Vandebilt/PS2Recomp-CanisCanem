#pragma once

#include "runtime/ps2_host_options.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>

// A game made for 30 pictures per second does some things once in each of them, however long it lasts: it takes 3% off the speed of
// a ball, adds a little to an angle, goes part of the way to where something has to be. These say what that comes to in a picture
// that lasts `step`: the bits of a float, in fiftieths of a second, which is how the games of this engine measure it. The code of
// the game asks for them where tools/bully_physics_patch.py puts them.
namespace ps2_host
{
    // Whether the time of the game stands still, or almost, as it does in its menus and in some of the classes, while what it does in
    // every picture goes on. No picture is as short as that.
    inline bool timeStandsStill(float fiftieths) { return !(fiftieths > 0.15f); }

    // How many pictures of the console one lasts. Those of 33 and 34 ms are one: at 30 per second nothing changes. When the time stands
    // still it is as many as are asked for.
    inline float consolePictures(uint32_t step)
    {
        float fiftieths;
        std::memcpy(&fiftieths, &step, sizeof(fiftieths));
        const float pictures = !timeStandsStill(fiftieths) ? std::min(fiftieths * (3.0f / 5.0f), 4.0f)
                                                           : 30.0f * static_cast<float>(vblanksPerPicture.load(std::memory_order_relaxed)) /
                                                                 static_cast<float>(std::max(refreshRate.load(std::memory_order_relaxed), 1u));
        return std::fabs(pictures - 1.0f) < 0.04f ? 1.0f : pictures;
    }

    // For x *= factor.
    inline float factorFor(float factor, uint32_t step)
    {
        const float pictures = consolePictures(step);
        return pictures == 1.0f || factor == 1.0f || factor <= 0.0f ? factor : std::pow(factor, pictures);
    }

    // For x += amount.
    inline float shareFor(float amount, uint32_t step) { return amount * consolePictures(step); }

    // For x += (target - x) * part.
    inline float blendFor(float part, uint32_t step) { return part >= 1.0f ? part : 1.0f - factorFor(1.0f - part, step); }

    // A power of the time of the picture, as one of the console has it; at 30 per second, as the game has it.
    inline float consolePower(float base, uint32_t step)
    {
        float fiftieths;
        std::memcpy(&fiftieths, &step, sizeof(fiftieths));
        return std::pow(base, consolePictures(step) == 1.0f ? fiftieths : 5.0f / 3.0f);
    }

    // For x += (target - x) * base^time, as the game writes it in a few places: the handlebars, the skateboard, the wheel of the weapons.
    // The shorter the picture, the greater the part, so everything answered at once. The part is that of the console, shared out. It
    // goes where the base was, and the exponent is one.
    inline float easeFor(float base, uint32_t step) { return consolePictures(step) == 1.0f ? consolePower(base, step) : blendFor(consolePower(base, step), step); }

    // For x += amount * base^time, the same mistake with a push.
    inline float pushFor(float base, uint32_t step) { return shareFor(consolePower(base, step), step); }

    // For how much a stick (0 to 1) has moved since the picture before: what it would have been in one of the console.
    inline float moveFor(float moved, uint32_t step)
    {
        const float pictures = consolePictures(step);
        return std::min(moved / pictures, std::max(moved, 1.0f));
    }

    // For what cannot be shared out, such as counting a picture or letting a drop fall: how many pictures of the console end in this one;
    // or how much of a whole number that is added in `each` of them. `now` and `before`: the clock of the game in this picture and in the
    // one before, in milliseconds. When it stands still, that of the host counts them.
    inline int32_t turnsFor(uint32_t now, uint32_t before, uint32_t step, int32_t each = 1)
    {
        if (consolePictures(step) == 1.0f)
            return each;
        float fiftieths;
        std::memcpy(&fiftieths, &step, sizeof(fiftieths));
        const bool still = timeStandsStill(fiftieths);
        const auto ended = [each](int64_t us) { return us * 3 * each / 100000; };
        const int64_t until = ended(still ? pictureSeen.load(std::memory_order_relaxed) / 1000 : static_cast<int64_t>(now) * 1000);
        const int64_t since = ended(still ? pictureBefore.load(std::memory_order_relaxed) / 1000 : static_cast<int64_t>(before) * 1000);
        return static_cast<int32_t>(std::clamp<int64_t>(until - since, 0, 4 * each));
    }

    // For a timer that counts whole milliseconds, or `most` for every `least` of them, and drops what is left of each picture: at 144 pictures
    // per second it is 14% late. This is what the clock has counted.
    inline float wholeFor(float counted, uint32_t now, uint32_t before, uint32_t step, uint32_t most = 1u, uint32_t least = 1u)
    {
        const auto until = [most, least](uint32_t ms) { return static_cast<int64_t>(ms) * most / least; };
        return consolePictures(step) == 1.0f ? counted : static_cast<float>(std::max<int64_t>(until(now) - until(before), 0));
    }

    // For what takes a step every `every` pictures of the console, after `gone` of them since the last one: the part of the next step that
    // it has already done, so that it moves in every picture.
    inline float betweenFor(uint32_t now, uint32_t step, uint32_t every, uint32_t gone)
    {
        if (consolePictures(step) == 1.0f)
            return 0.0f;
        const float part = static_cast<float>(static_cast<uint64_t>(now) * 3u % 100u) / 100.0f;
        return every <= 1u ? part : std::min((static_cast<float>(gone) + part) / static_cast<float>(every), 1.0f);
    }

    // For what happens when a number at random is less than this.
    inline int32_t chanceFor(int32_t chance, uint32_t step)
    {
        return std::max(static_cast<int32_t>(std::lround(static_cast<float>(chance) * consolePictures(step))), 1);
    }
}
