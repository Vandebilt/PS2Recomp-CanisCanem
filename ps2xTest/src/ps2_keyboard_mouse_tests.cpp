#include "MiniTest.h"
#include "runtime/ps2_aim.h"
#include "runtime/ps2_host_options.h"
#include "runtime/ps2_keyboard_mouse.h"
#include "../../ps2xRuntime/src/lib/Kernel/VBlankPacing.h"

#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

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

        tc.Run("while he aims the mouse turns the view by itself, and not the stick", [](TestCase &t)
        {
            const auto float_bits = [](float value) { uint32_t bits; std::memcpy(&bits, &value, sizeof(bits)); return bits; };
            const uint32_t wide = float_bits(70.0f), low = float_bits(40.0f), high = float_bits(140.0f);
            const float speed = mouseSpeed.exchange(1.0f);
            const auto wait = [](int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); };
            const auto up = [&](uint32_t view) { return aimMousePitch(low, high, view, 70u, 0u); };
            up(wide);
            aimMouseYaw(wide, 70u);
            t.IsTrue(up(wide) == 0.0f && aimMouseYaw(wide, 70u) == 0.0f, "nothing while it is still");
            moveMouse(100.0f, -50.0f); // to the right and up
            wait(10);
            const KeyboardMousePad aiming = keyboardMousePad();
            t.IsTrue(aiming.right.x == 128u && aiming.right.y == 128u, "the stick stays where it is");
            const float pitch = up(wide), now = aimMouseNow(), yaw = aimMouseYaw(wide, 70u);
            t.IsTrue(std::fabs(yaw + 100.0f * 0.0022f * 57.29578f) < 0.01f, "it turns as much as the mouse moved, whatever the pictures: " + std::to_string(yaw));
            t.IsTrue(std::fabs(pitch - 50.0f * 0.0022f * 57.29578f / 100.0f) < 0.0001f, "and up, as a part of the way from the lowest to the highest: " + std::to_string(pitch));
            t.IsTrue(now == pitch && aimMouseNow() == 0.0f, "at once, and not little by little as with a stick");
            t.IsTrue(up(wide) == 0.0f && aimMouseYaw(wide, 70u) == 0.0f, "only once");
            moveMouse(100.0f, 0.0f);
            up(wide);
            const float closer = aimMouseYaw(float_bits(35.0f), 70u);
            t.IsTrue(std::fabs(closer - yaw / 2.0f) < 0.01f, "through a sight that makes things twice as big, half of it");
            moveMouse(100.0f, 0.0f);
            wait(130);
            up(wide);
            t.IsTrue(aimMouseYaw(wide, 70u) == 0.0f, "what it does while nobody asks is not kept for later");
            moveMouse(0.0f, -50.0f);
            t.IsTrue(aimMousePitch(low, high, wide, 70u, 1u) == -pitch, "the option of the game that turns it upside down counts as well");
            aimMouseYaw(wide, 70u);
            // Walking, the camera that follows him: degrees, and metres up and down.
            moveMouse(100.0f, 50.0f);
            std::vector<uint8_t> memory(0x6C7060u);
            const float around = walkMouseYaw(memory.data()), lower = walkMouseUp(memory.data());
            t.IsTrue(std::fabs(around - yaw) < 0.0001f, "as far as when he aims: " + std::to_string(around));
            t.IsTrue(std::fabs(lower - 50.0f * 0.0022f * 3.5f) < 0.0001f, "to look down the camera goes up: " + std::to_string(lower));
            moveMouse(1.0f, 0.0f);
            t.IsTrue(walkMouseYaw(memory.data()) < -0.12f && walkMouseUp(memory.data()) == 0.0f, "and the least that it moves counts");
            // A lock, or a stall of the fair: the camera still follows him, but the mouse is for the game being played.
            const uint32_t game = 0x100000u;
            std::memcpy(memory.data() + 0x5E6E6Cu, &game, sizeof(game));
            moveMouse(100.0f, 0.0f);
            t.IsTrue(walkMouseYaw(memory.data()) < 0.0f, "while it has not begun he still looks around");
            memory[game + 4u] = 1u;
            wait(130);
            moveMouse(100.0f, 0.0f);
            t.IsTrue(walkMouseYaw(memory.data()) == 0.0f && walkMouseUp(memory.data()) == 0.0f, "the camera does not take it");
            t.IsTrue(keyboardMousePad().right.x > 128u, "and it moves the stick");
            for (int i = 0; i < 60; ++i, wait(7))
                keyboardMousePad();
            wait(130);
            moveMouse(100.0f, 0.0f);
            const KeyboardMousePad walking = keyboardMousePad();
            t.IsTrue(walking.right.x > 128u, "and when he puts it down the mouse is the stick again");
            wait(10);
            for (int i = 0; i < 60; ++i, wait(7))
                keyboardMousePad();
            mouseSpeed = speed;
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
