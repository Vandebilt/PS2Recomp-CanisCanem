#ifndef PS2_HOST_OPTIONS_H
#define PS2_HOST_OPTIONS_H

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>

class PS2Runtime;

// Choices of the person playing that the recompiled code or the pad ask about while the game runs.
namespace ps2_host
{
    // Vertical blanks a game waits for between pictures, for the games whose limit is patched to ask (see
    // tools/bully_60fps_patch.py): 1 is 60 pictures per second, 2 is 30. PS2X_FPS=30 starts with 2; F3 switches.
    extern std::atomic<int32_t> vblanksPerPicture;

    // Vertical blanks per second: 60 on the console. A game that waits for one between pictures and measures its own time step goes
    // as fast as they come, with everything at its speed. `refreshWanted` is what the person playing asks for (PS2X_FPS=90, 120,
    // 180...); `refreshRate` is the one in force, which only the scheduler changes: whatever does not put up pictures of its own
    // (the movies, and all that comes before them) counts on the 60 of the console.
    inline std::atomic<uint32_t> refreshWanted{60u};
    inline std::atomic<uint32_t> refreshRate{60u};

    // The game has finished a picture, which it puts up after the next vertical blank.
    void pictureDone(PS2Runtime &runtime);
    inline bool pictureGoing = false; // it is working on one; only for its thread

    // A game that is patched to ask for its limit does so over and over, from the moment when it has finished a picture.
    inline int32_t vblanksToWait(PS2Runtime &runtime)
    {
        if (pictureGoing)
        {
            pictureGoing = false;
            pictureDone(runtime);
        }
        return vblanksPerPicture.load(std::memory_order_relaxed);
    }

    // When the game last measured the time of a picture, in nanoseconds of the host's clock; and that of the one before.
    inline std::atomic<int64_t> pictureSeen{INT64_MIN / 2}, pictureBefore{INT64_MIN / 2};
    inline int64_t hostNanoseconds()
    {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    // The rate for the next vertical blank.
    inline uint32_t refreshFor(int64_t now, int64_t lastPicture, int64_t lastMovie, uint32_t wanted)
    {
        const bool playing = now - lastPicture < 250000000ll && now - lastMovie > 1000000000ll;
        return playing && wanted > 60u ? wanted : 60u;
    }

    // How many times more than `eeSpeed` the processor has to be for a picture to fit in the shorter time that it has now.
    inline uint32_t extraEeSpeed(uint32_t rate)
    {
        uint32_t shift = 0u;
        while ((60u << shift) < rate)
            ++shift;
        return shift;
    }

    // True while the EE clock follows the host's (PS2X_REALTIME=0 turns it off): a scene that is too much for the host then
    // drops pictures, as on the console, instead of running in slow motion.
    extern std::atomic<bool> realTimeClock;

    // When the game last asked for a piece of a movie, in nanoseconds of the host's clock. The EE clock is left alone for a
    // second after that: the movie player counts on it, and stops for good if a vblank comes before its work is done.
    extern std::atomic<int64_t> movieSeen;
    inline void noteMovie()
    {
        movieSeen.store(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(), std::memory_order_relaxed);
    }

    // How much faster than the console's its processor is: 1 << eeSpeed times. A game patched to put up 60 pictures per second has
    // half the cycles for each, and one that uses more misses the vblank however fast the host is. What the recompiled code is
    // charged for its work is divided by that; the clock, the vblanks and the sound stay as they were. PS2X_EE_SPEED=1, 2, 4 or
    // 8 changes `eeSpeedWanted`; during movies, whose player measures its own work, it is 1.
    inline std::atomic<uint32_t> eeSpeed{0u};
    inline std::atomic<uint32_t> eeSpeedWanted{0u};
    inline uint32_t eeCharge(uint32_t cycles)
    {
        const uint32_t charged = cycles >> eeSpeed.load(std::memory_order_relaxed);
        return charged != 0u ? charged : 1u;
    }

    // False leaves out the blur that Bully lays over what is far: the picture at half its width, twice, moved two pixels.
    // At the console's resolution it reads as a blur, at 2560x1792 as double vision. PS2X_FAR_BLUR=0 starts without it, F6 switches.
    extern std::atomic<bool> farBlur;

    // A game that rounds the time of every picture down to whole milliseconds loses 1% of it at 30 pictures per second and
    // 4% at 60 (16.67 becomes 16). These keep what was cut off for the next time, so that its clocks keep real time at any
    // pace. `clock` tells one use from another; only the EE thread calls them.
    inline float carryFraction(int clock, float value)
    {
        static double s_left[4] = {};
        const double total = static_cast<double>(value) + s_left[clock & 3];
        s_left[clock & 3] = total - std::floor(total);
        return static_cast<float>(std::floor(total));
    }

    inline uint32_t carryQuotient(uint32_t value, uint32_t divisor)
    {
        pictureBefore.store(pictureSeen.exchange(hostNanoseconds(), std::memory_order_relaxed), std::memory_order_relaxed); // the game's clock asks this once per picture
        pictureGoing = true;
        static uint64_t s_left = 0u;
        const uint64_t total = static_cast<uint64_t>(value) + s_left % divisor;
        s_left = total % divisor;
        return static_cast<uint32_t>(total / divisor);
    }
}

#endif // PS2_HOST_OPTIONS_H
