#include "MiniTest.h"
#include "runtime/ps2_frame_rate.h"
#include "runtime/ps2_scene_camera.h"

#include <cmath>
#include <cstdint>

namespace
{
    using namespace ps2_host;

    // One that looks `angle` to the right of the north (y), level.
    SceneCamera looking(float angle, Vector position)
    {
        SceneCamera camera;
        camera.at = {std::sin(angle), std::cos(angle), 0.0f};
        camera.up = {0.0f, 0.0f, 1.0f};
        camera.right = {-std::cos(angle), std::sin(angle), 0.0f};
        camera.position = position;
        camera.window = {0.8f, 0.45f};
        camera.known = true;
        return camera;
    }

    bool goes(const Matrix &move, float across, float down, float toAcross, float toDown)
    {
        const float ahead = move[2] * across + move[5] * down + move[8];
        return ahead > 0.0f && std::abs((move[0] * across + move[3] * down + move[6]) / ahead - toAcross) < 0.0005f &&
               std::abs((move[1] * across + move[4] * down + move[7]) / ahead - toDown) < 0.0005f;
    }
}

void register_ps2_frame_rate_tests()
{
    MiniTest::Case("Frame rate meter", [](TestCase &tc)
                   {
        tc.Run("a game that flips its buffers every second vblank shows half as many pictures as vblanks", [](TestCase &t)
        {
            ps2perf::FrameRateMeter meter;
            meter.onVblank(0u); // the first vblank only says which buffer is on screen
            meter.sample(1.0);
            // Two seconds at full speed.
            for (uint32_t i = 0; i < 120u; ++i)
                meter.onVblank((i / 2u) % 2u == 0u ? 140u : 0u);
            const ps2perf::FrameRates rates = meter.sample(2.0);
            t.Equals(rates.vblanksPerSecond, 60.0, "vblanks per second");
            t.Equals(rates.picturesPerSecond, 30.0, "pictures per second");
        });

        tc.Run("a game that flips at every vblank shows one picture per vblank", [](TestCase &t)
        {
            ps2perf::FrameRateMeter meter;
            meter.onVblank(0u);
            meter.sample(1.0);
            for (uint32_t i = 0; i < 60u; ++i)
                meter.onVblank(i % 2u == 0u ? 140u : 0u);
            const ps2perf::FrameRates rates = meter.sample(1.0);
            t.Equals(rates.vblanksPerSecond, 60.0, "vblanks per second");
            t.Equals(rates.picturesPerSecond, 60.0, "pictures per second");
        });

        tc.Run("a slow game is measured by the vblanks it got through in the time that passed", [](TestCase &t)
        {
            ps2perf::FrameRateMeter meter;
            meter.onVblank(0u);
            meter.sample(1.0);
            // 30 vblanks in two seconds, a new picture every second one.
            for (uint32_t i = 0; i < 30u; ++i)
                meter.onVblank((i / 2u) % 2u == 0u ? 140u : 0u);
            const ps2perf::FrameRates rates = meter.sample(2.0);
            t.Equals(rates.vblanksPerSecond, 15.0, "vblanks per second");
            t.Equals(rates.picturesPerSecond, 7.5, "pictures per second");
        });

        tc.Run("each sample covers the time since the one before it", [](TestCase &t)
        {
            ps2perf::FrameRateMeter meter;
            meter.onVblank(0u);
            meter.sample(1.0);
            for (uint32_t i = 0; i < 60u; ++i)
                meter.onVblank(i % 2u == 0u ? 140u : 0u);
            meter.sample(1.0);
            const ps2perf::FrameRates idle = meter.sample(1.0);
            t.Equals(idle.vblanksPerSecond, 0.0, "nothing ran, no vblanks");
            t.Equals(idle.picturesPerSecond, 0.0, "nothing ran, no pictures");
        });

        tc.Run("both display circuits count: a flip of either one is a new picture", [](TestCase &t)
        {
            ps2perf::FrameRateMeter meter;
            meter.onVblank(0u);
            meter.sample(1.0);
            meter.onVblank(140u);            // circuit 1 flips
            meter.onVblank(140u);            // nothing changes
            meter.onVblank(140u | (70u << 16u)); // circuit 2 flips
            const ps2perf::FrameRates rates = meter.sample(1.0);
            t.Equals(rates.vblanksPerSecond, 3.0, "vblanks per second");
            t.Equals(rates.picturesPerSecond, 2.0, "pictures per second");
        });

        tc.Run("a sample over no time reports nothing instead of dividing by zero", [](TestCase &t)
        {
            ps2perf::FrameRateMeter meter;
            meter.onVblank(0u);
            meter.sample(1.0);
            meter.onVblank(140u);
            const ps2perf::FrameRates rates = meter.sample(0.0);
            t.Equals(rates.vblanksPerSecond, 0.0, "vblanks per second");
            t.Equals(rates.picturesPerSecond, 0.0, "pictures per second");
        });

        tc.Run("each picture on the screen has the camera it was drawn from", [](TestCase &t)
        {
            SceneCameras cameras;
            const auto drawn = [&cameras](float which, uint32_t pages) { cameras.drawn(looking(0.0f, {which, 0.0f, 0.0f}), pages); };
            const auto seen = [&cameras](uint64_t tick) { return cameras.at(tick).position[0]; };
            // One picture for each vblank: each is finished while the one before is up, and goes up right after the vblank.
            drawn(1.0f, 0u);
            cameras.onVblank(1u, 0u);
            drawn(2.0f, 70u);
            cameras.onVblank(2u, 70u);
            t.Equals(seen(2u), 1.0f, "the first is up while the second waits");
            drawn(3.0f, 0u);
            cameras.onVblank(3u, 0u);
            t.Equals(seen(3u), 2.0f, "and so on");
            // Then the game takes two vblanks for each.
            cameras.onVblank(4u, 70u);
            t.Equals(seen(4u), 3.0f, "it is still working on the next one");
            drawn(4.0f, 70u);
            cameras.onVblank(5u, 70u);
            t.Equals(seen(5u), 3.0f, "the same picture as before");
            cameras.onVblank(6u, 0u);
            t.Equals(seen(6u), 4.0f, "the new one");
            t.Equals(seen(3u), 2.0f, "the past stays for a while");
            t.IsTrue(!cameras.at(99u).known, "what has not come is not known");
        });

        tc.Run("turning the camera and walking say where things were", [](TestCase &t)
        {
            const SceneCamera still = looking(0.3f, {5.0f, 6.0f, 2.0f});
            t.IsTrue(goes(sceneMove(still, still, false), 0.3f, 0.7f, 0.3f, 0.7f) && goes(sceneMove(still, still, true), 0.3f, 0.7f, 0.3f, 0.7f), "nothing moves");
            // After turning to the right, what is now in the middle was on the right.
            t.IsTrue(goes(sceneMove(looking(0.1f, {}), looking(0.0f, {}), false), 0.5f, 0.5f, 0.5f + 0.5f * std::tan(0.1f) / 0.8f, 0.5f), "a turn");
            // A step forward: a point of the ground nine steps ahead, seen from two above, is now at eight.
            const SceneCamera before = looking(0.0f, {0.0f, 0.0f, 2.0f}), now = looking(0.0f, {0.0f, 1.0f, 2.0f});
            const float there = 0.5f + 0.5f * (2.0f / 9.0f) / 0.45f, here = 0.5f + 0.5f * (2.0f / 8.0f) / 0.45f;
            t.IsTrue(goes(sceneMove(now, before, true), 0.5f, here, 0.5f, there), "the ground comes nearer");
            t.IsTrue(goes(sceneMove(now, before, false), 0.5f, here, 0.5f, here), "what is far away does not");
            const Vector down = groundward(now);
            t.IsTrue(down[0] * 0.5f + down[1] * here + down[2] > 0.0f && down[0] * 0.5f + down[1] * 0.3f + down[2] < 0.0f, "the ground is below the horizon");
        }); });
}
