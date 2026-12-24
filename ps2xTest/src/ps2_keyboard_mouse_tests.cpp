#include "MiniTest.h"
#include "runtime/ps2_host_options.h"
#include "runtime/ps2_keyboard_mouse.h"
#include "../../ps2xRuntime/src/lib/Kernel/VBlankPacing.h"

#include <chrono>
#include <cmath>
#include <cstdint>

using namespace ps2_host;

namespace
{
    // What the game's camera turns while the mouse axis is asked for the stick `frames` times.
    double turned(MouseAxis &axis, int frames, double seconds)
    {
        double angle = 0.0;
        for (int i = 0; i < frames; ++i)
            angle += static_cast<double>(cameraRate(static_cast<int>(axis.take(seconds)) - 128)) * seconds;
        return angle;
    }
}

void register_ps2_keyboard_mouse_tests()
{
    MiniTest::Case("PS2KeyboardMouse", [](TestCase &tc)
    {
        tc.Run("the camera turns by what the mouse moved, at 60 and at 30 pictures per second", [](TestCase &t)
        {
            for (const double seconds : {1.0 / 60.0, 1.0 / 30.0})
            {
                for (const double angle : {0.004, 0.03, 0.1, 0.2, -0.004, -0.15})
                {
                    MouseAxis axis;
                    axis.add(angle);
                    t.IsTrue(std::fabs(turned(axis, 12, seconds) - angle) < 0.002, "the whole angle should be turned, dead zone or not");
                    t.Equals(static_cast<int>(axis.take(seconds)), 128, "and then the stick should rest");
                }
            }
        });

        tc.Run("the stick jumps over the dead zone of the game", [](TestCase &t)
        {
            MouseAxis axis;
            axis.add(0.01);
            t.IsTrue(static_cast<int>(axis.take(1.0 / 60.0)) - 128 > static_cast<int>(kCameraDeadZone), "a slow mouse should still turn the camera");
        });

        tc.Run("a flick faster than the camera does not go on for long", [](TestCase &t)
        {
            MouseAxis axis;
            axis.add(-20.0);
            t.Equals(static_cast<int>(axis.take(1.0 / 60.0)), 1, "it should turn as fast as it can");
            const double rest = turned(axis, 60, 1.0 / 60.0);
            t.IsTrue(rest < 0.0 && rest > -static_cast<double>(kCameraTopRate) * 0.15, "and stop shortly after");
        });

        tc.Run("the direction keys move the stick", [](TestCase &t)
        {
            const PadStick rest = movementStick(false, false, false, false, false), forward = movementStick(false, true, true, false, false);
            t.IsTrue(rest.x == 128u && rest.y == 128u, "nothing held, stick at the centre");
            t.IsTrue(forward.x == 255u && forward.y == 1u, "right and forward");
            t.Equals(static_cast<int>(movementStick(true, true, false, true, true).y), 198, "opposite keys cancel and the slow key walks");
        });

        tc.Run("more than 60 refreshes per second only come while the game puts up pictures of its own", [](TestCase &t)
        {
            constexpr int64_t second = 1000000000ll, now = 100 * second, long_ago = INT64_MIN / 2;
            t.Equals(refreshFor(now, now - second / 100, long_ago, 180u), 180u, "playing");
            t.Equals(refreshFor(now, now - second / 100, long_ago, 60u), 60u, "playing as on the console");
            t.Equals(refreshFor(now, now - second / 100, long_ago, 30u), 60u, "30 pictures are one every two refreshes");
            t.Equals(refreshFor(now, now - second / 2, long_ago, 180u), 60u, "a loading screen, or anything else that does not measure pictures");
            t.Equals(refreshFor(now, now - second / 100, now - second / 2, 180u), 60u, "a movie");
            t.Equals(refreshFor(now, long_ago, long_ago, 180u), 60u, "before the first picture");
            uint32_t shifts[4] = {extraEeSpeed(60u), extraEeSpeed(90u), extraEeSpeed(120u), extraEeSpeed(180u)};
            t.IsTrue(shifts[0] == 0u && shifts[1] == 1u && shifts[2] == 1u && shifts[3] == 2u, "the processor gets at least as much faster as the time gets shorter");
        });

        tc.Run("a clock that rounds every picture down keeps real time", [](TestCase &t)
        {
            // Ten seconds at 60 pictures per second, in milliseconds and in EE cycles.
            int64_t milliseconds = 0, fromCycles = 0;
            for (int i = 0; i < 600; ++i)
            {
                milliseconds += static_cast<int32_t>(carryFraction(3, 1000.0f / 60.0f));
                fromCycles += carryQuotient(4915200u, 294912u);
            }
            t.IsTrue(milliseconds >= 9999 && milliseconds <= 10000, "it used to count 9600");
            t.Equals(fromCycles, static_cast<int64_t>(10000), "and the same from cycles");
        });

        tc.Run("the EE clock only follows the host's when a vblank is too late", [](TestCase &t)
        {
            const auto now = std::chrono::steady_clock::now();
            const auto step = std::chrono::milliseconds(1), late = ee_pacing::kLateAllowed + step, nearly = ee_pacing::kLateAllowed - step;
            t.Equals(ee_pacing::realTimeCycle(1000u, 5000u, now + step, now), static_cast<uint64_t>(1000u), "on time: the guest keeps its own count");
            t.Equals(ee_pacing::realTimeCycle(1000u, 5000u, now - nearly, now), static_cast<uint64_t>(1000u), "a little late: the picture is not lost, the next ones make up for it");
            t.Equals(ee_pacing::realTimeCycle(1000u, 5000u, now - late, now), static_cast<uint64_t>(5000u), "too late: the vblank is due now");
            t.Equals(ee_pacing::realTimeCycle(6000u, 5000u, now - late, now), static_cast<uint64_t>(6000u), "never backwards");
        });
    });
}
