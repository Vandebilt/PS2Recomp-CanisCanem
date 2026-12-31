#include "MiniTest.h"
#include "runtime/ps2_frame_rate.h"
#include "runtime/ps2_pause_click.h"
#include "runtime/ps2_aim.h"
#include "runtime/ps2_picture_step.h"
#include "runtime/ps2_scene_camera.h"
#include "runtime/ps2_bank_wait.h"
#include "runtime/ps2_lost_camera.h"
#include "runtime/ps2_pause_rows.h"
#include "runtime/ps2_subtitles.h"
#include "runtime/ps2_trails.h"

#include <limits>
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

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

        tc.Run("what a game does once per picture comes to the same in a second, whatever the pictures", [](TestCase &t)
        {
            const auto lasts = [](float seconds) { const float step = seconds * 50.0f; uint32_t bits; std::memcpy(&bits, &step, sizeof(bits)); return bits; };
            for (const int rate : {25, 30, 60, 90, 120, 144})
            {
                const uint32_t step = lasts(1.0f / static_cast<float>(rate));
                float speed = 1.0f, angle = 0.0f, place = 0.0f;
                for (int picture = 0; picture < rate; ++picture)
                {
                    speed *= factorFor(0.97f, step);
                    angle += shareFor(0.05f, step);
                    place += (1.0f - place) * blendFor(0.1f, step);
                }
                t.IsTrue(std::abs(speed - std::pow(0.97f, 30.0f)) < 0.001f, "a ball slows down as much");
                t.IsTrue(std::abs(angle - 1.5f) < 0.001f, "what turns has turned as much");
                t.IsTrue(std::abs(place - (1.0f - std::pow(0.9f, 30.0f))) < 0.001f, "and what goes somewhere is as near");
            }
            // The clock of the console counts whole milliseconds: 33 and 34 of them are the same picture.
            for (const float seconds : {0.033f, 0.034f})
                t.IsTrue(factorFor(0.97f, lasts(seconds)) == 0.97f && shareFor(0.05f, lasts(seconds)) == 0.05f && blendFor(0.6f, lasts(seconds)) == 1.0f - (1.0f - 0.6f), "at 30 nothing changes");
            t.IsTrue(factorFor(1.0f, lasts(0.007f)) == 1.0f, "no brake is no brake");
            // While the game is paused its clock stands still, but the pages of the menu have to appear.
            const uint32_t rate = refreshRate.exchange(144u);
            const int32_t blanks = vblanksPerPicture.exchange(1);
            t.IsTrue(std::abs(shareFor(0.05f, lasts(0.0f)) * 144.0f - 1.5f) < 0.001f, "at 144 pictures per second they take as long");
            t.IsTrue(shareFor(0.05f, lasts(0.0005f)) == shareFor(0.05f, lasts(0.0f)), "and in the class of art, where it only creeps");
            refreshRate = 60u;
            vblanksPerPicture = 2;
            t.IsTrue(shareFor(0.05f, lasts(0.0f)) == 0.05f, "and at 30 it is as it was");
            refreshRate = rate;
            vblanksPerPicture = blanks;
            t.IsTrue(std::abs(moveFor(0.1f, lasts(1.0f / 60.0f)) - 0.2f) < 0.001f && moveFor(1.0f, lasts(1.0f / 144.0f)) == 1.0f && moveFor(0.0f, lasts(1.0f / 144.0f)) == 0.0f, "a stick moves as fast, and a key goes all the way at once");
        });

        tc.Run("aiming turns as fast, whatever the pictures and however far the stick is pushed", [](TestCase &t)
        {
            // What Bully does with the stick while he aims: the speed keeps a part of itself, less the less it is pushed, and gets a push.
            const auto turned = [](int rate, float kept)
            {
                const float lasts = 50.0f / static_cast<float>(rate);
                uint32_t step;
                std::memcpy(&step, &lasts, sizeof(step));
                float speed = 0.0f, angle = 0.0f;
                for (int picture = 0; picture < 2 * rate; ++picture)
                {
                    speed *= aimKeeps(kept, step);
                    speed = std::min(speed + aimGains(2.25f * 1.33f * lasts / 50.0f), 2.25f);
                    angle += speed * lasts;
                }
                return angle;
            };
            for (const float kept : {0.0f, 0.0004f, 0.15f, 0.65f, 0.95f, 1.0f})
            {
                const float console = turned(30, kept);
                for (const int rate : {60, 90, 120, 144})
                    t.IsTrue(std::abs(turned(rate, kept) - console) < 0.05f * console, "keeping " + std::to_string(kept) + " at " + std::to_string(rate) + ": " + std::to_string(turned(rate, kept)) + ", and not " + std::to_string(console));
            }
            // The other way round it starts from nothing, and nothing is kept.
            t.IsTrue(aimGains(0.5f) == 0.5f, "a push without anything kept is as the game has it");
        });

        tc.Run("what a game counts or throws once per picture is as much in a second, whatever the pictures", [](TestCase &t)
        {
            for (const int rate : {25, 30, 60, 90, 120, 144})
            {
                int counted = 0, most = 0;
                double chances = 0.0;
                uint32_t before = 1234567u;
                for (int picture = 1; picture <= 10 * rate; ++picture)
                {
                    const uint32_t now = 1234567u + static_cast<uint32_t>(1000ll * picture / rate);
                    const float lasts = static_cast<float>(now - before) / 20.0f;
                    uint32_t step;
                    std::memcpy(&step, &lasts, sizeof(step));
                    const int turns = turnsFor(now, before, step);
                    counted += turns;
                    most = std::max(most, turns);
                    chances += chanceFor(200, step);
                    before = now;
                }
                t.IsTrue(std::abs(counted - 300) <= 1, "thirty in each second at " + std::to_string(rate) + ", and not " + std::to_string(counted / 10.0));
                t.IsTrue(most == (rate < 30 ? 2 : 1), "one at a time");
                t.IsTrue(std::abs(chances - 60000.0) < 1000.0, "and as many chances at " + std::to_string(rate) + ": " + std::to_string(chances));
            }
            const float shortest = 0.35f;
            uint32_t step;
            std::memcpy(&step, &shortest, sizeof(step));
            t.IsTrue(turnsFor(10u, 5000u, step) == 0, "none when a game is loaded and the clock goes back");
            // In a class the clock of the game stands still, and on the console the pictures went on being counted.
            const uint32_t rate = refreshRate.exchange(144u);
            const int32_t blanks = vblanksPerPicture.exchange(1);
            const int64_t seen = pictureSeen.load(), before = pictureBefore.load();
            int counted = 0, shown = 0;
            for (int64_t picture = 1; picture <= 1440; ++picture)
            {
                pictureBefore = 77'000'000'000 + (picture - 1) * 1'000'000'000 / 144;
                pictureSeen = 77'000'000'000 + picture * 1'000'000'000 / 144;
                counted += turnsFor(5000u, 5000u, 0u);
                shown += turnsFor(5000u, 5000u, 0u, 16);
            }
            t.IsTrue(std::abs(counted - 300) <= 1 && std::abs(shown - 4800) <= 16, "by the clock of the host: " + std::to_string(counted) + " and " + std::to_string(shown));
            pictureSeen = seen;
            pictureBefore = before;
            refreshRate = rate;
            vblanksPerPicture = blanks;
        });

        tc.Run("who comes into view does it little by little, in the half second of the console", [](TestCase &t)
        {
            for (const int rate : {30, 60, 90, 120, 144})
            {
                int shown = 1, pictures = 0, longest = 0;
                for (uint32_t before = 800u; shown < 255; ++pictures)
                {
                    const uint32_t now = 800u + static_cast<uint32_t>(1000ll * (pictures + 1) / rate);
                    const float lasts = 50.0f / static_cast<float>(rate);
                    uint32_t step;
                    std::memcpy(&step, &lasts, sizeof(step));
                    const int more = turnsFor(now, before, step, 16);
                    longest = std::max(longest, more);
                    shown += more;
                    before = now;
                }
                const double seconds = static_cast<double>(pictures) / rate;
                t.IsTrue(seconds > 0.51 && seconds < 0.55, "at " + std::to_string(rate) + " it takes " + std::to_string(seconds) + " s");
                t.IsTrue(longest <= 480 / rate + 1, "without jumps");
            }
        });

        tc.Run("a timer of whole milliseconds keeps up with the clock", [](TestCase &t)
        {
            for (const int rate : {30, 60, 90, 120, 144})
            {
                uint32_t before = 5000u;
                int64_t whole = 0, some = 0, dropped = 0;
                for (int picture = 1; picture <= 10 * rate; ++picture)
                {
                    const uint32_t now = 5000u + static_cast<uint32_t>(1000ll * picture / rate);
                    const float lasts = 50.0f / static_cast<float>(rate);
                    uint32_t step;
                    std::memcpy(&step, &lasts, sizeof(step));
                    dropped += static_cast<int64_t>(lasts * 20.0f);
                    whole += static_cast<int64_t>(wholeFor(lasts * 20.0f, now, before, step));
                    some += static_cast<int64_t>(wholeFor(lasts * 15.0f, now, before, step, 3u, 4u));
                    before = now;
                }
                if (rate == 30)
                    t.IsTrue(whole == dropped, "at 30 nothing changes");
                else
                    t.IsTrue(whole == 10000 && std::abs(some - 7500) <= 1, "ten seconds are ten seconds at " + std::to_string(rate) + ": " + std::to_string(whole) + ", and not " + std::to_string(dropped));
            }
        });

        tc.Run("a texture that moves a step every few pictures of the console goes as far, and does not jump", [](TestCase &t)
        {
            for (const uint32_t every : {0u, 4u})
            {
                uint32_t gone = 0u, before = 700u;
                int steps = 0;
                float at = 0.0f, longest = 0.0f;
                for (int picture = 1; picture <= 10 * 144; ++picture)
                {
                    const uint32_t now = 700u + static_cast<uint32_t>(1000ll * picture / 144);
                    const float lasts = static_cast<float>(now - before) / 20.0f;
                    uint32_t step;
                    std::memcpy(&step, &lasts, sizeof(step));
                    if (every <= 1u)
                        steps += turnsFor(now, before, step);
                    else if (gone += static_cast<uint32_t>(turnsFor(now, before, step)); gone >= every)
                        gone -= every, ++steps;
                    const float there = static_cast<float>(steps) + betweenFor(now, step, every, gone);
                    if (picture > 1)
                        longest = std::max(longest, std::abs(there - at));
                    at = there;
                    before = now;
                }
                const float whole = every <= 1u ? 300.0f : 75.0f;
                t.IsTrue(std::abs(at - whole) < 1.1f, "as far as on the console: " + std::to_string(at));
                t.IsTrue(longest < 0.26f, "little by little: " + std::to_string(longest));
            }
            const float console = 33.0f / 20.0f;
            uint32_t step;
            std::memcpy(&step, &console, sizeof(step));
            t.IsTrue(betweenFor(1017u, step, 0u, 0u) == 0.0f && betweenFor(1017u, step, 4u, 2u) == 0.0f, "at 30 it takes its steps as it did");
        });

        tc.Run("the click of the pause is heard before the voices stop", [](TestCase &t)
        {
            std::vector<uint8_t> ram(0x02000000u);
            constexpr uint32_t kSound = 0x7122E0u, kMenu = 0x5E6FD4u;
            uint8_t &are = ram[kSound + 0x61u];
            PauseClick click;
            // What the game does in each picture: when they are not as it wants them, it stops them or starts them again.
            const auto picture = [&](uint32_t ms, bool wanted) -> int
            {
                std::memcpy(&ram[kSound + 0x37E8u], &ms, sizeof(ms));
                if (click.stopped(ram.data(), kSound, wanted) == static_cast<uint32_t>(wanted))
                    return 0;
                are = wanted ? 1u : 0u;
                return wanted ? 1 : -1;
            };
            t.Equals(picture(1000u, false), 0, "nothing happens while it plays");
            ram[kMenu] = 1u;
            t.IsTrue(picture(1007u, true) == 0 && are == 1u, "the menu opens: the game believes that they have stopped");
            t.Equals(picture(1007u + pauseClickMs - 7u, true), 0, "but the click goes on");
            t.IsTrue(picture(1007u + pauseClickMs, true) == 1 && are == 1u, "and they stop when it is over");
            t.Equals(picture(9000u, true), 0, "once");
            ram[kMenu] = 0u;
            t.IsTrue(picture(9007u, false) == -1 && are == 0u, "and start again when the menu closes");
            ram[kMenu] = 1u;
            t.Equals(picture(0xFFFFFFF0u, true), 0, "again, with the clock about to begin anew");
            t.Equals(picture(0x00000010u, true), 0, "which is no time at all");
            ram[kMenu] = 0u;
            t.IsTrue(picture(0x00000020u, false) == 0 && are == 0u, "closed before the click was over: they had not stopped, so they need not start");
            t.IsTrue(picture(5000u, true) == 1 && are == 1u, "without a menu there is no click to wait for");
            t.IsTrue(picture(5007u, false) == -1 && are == 0u, "nor to start again");
        });

        tc.Run("a trail gets a point in each picture of the console, and in between its end goes with what leaves it", [](TestCase &t)
        {
            constexpr uint32_t kAll = 0x1000u, kTrail = kAll + 0x330u;
            constexpr int32_t kMost = 5;
            std::vector<uint8_t> ram(0x8000u);
            const auto read = [&ram](uint32_t address) { return trails::read(ram.data(), address); };
            const auto write = [&ram](uint32_t address, int32_t value) { std::memcpy(trails::at(ram.data(), address), &value, sizeof(value)); };
            const auto place = [](int32_t point) { return kTrail + 0x24u + static_cast<uint32_t>(point % kMost) * 4u; };
            // What the game does to add a point, which here is no more than a number.
            const auto add = [&](int32_t point, int32_t turns)
            {
                const int32_t points = trailPoints(ram.data(), kTrail, read(kTrail + 4u), turns);
                if (points < read(kTrail + 0xCu))
                {
                    write(place(points), point);
                    write(kTrail + 4u, read(kTrail + 4u) + 1);
                    return;
                }
                const int32_t oldest = trailOldest(read(kTrail + 8u) + 1, turns);
                write(kTrail + 8u, oldest < kMost ? oldest : 0);
                write(place(read(kTrail + 8u) + kMost - 1), point);
            };
            const auto all = [&]()
            {
                std::vector<int32_t> points;
                for (int32_t i = 0; i < read(kTrail + 4u); ++i)
                    points.push_back(read(place(read(kTrail + 8u) + i)));
                return points;
            };
            using Points = std::vector<int32_t>;

            write(kTrail + 0xCu, kMost);
            for (int32_t i = 1; i <= 7; ++i)
                add(i, 1);
            t.IsTrue(all() == Points{3, 4, 5, 6, 7}, "on the console: one in each picture, the last five");
            write(kTrail + 4u, 0);
            write(kTrail + 8u, 0);
            add(1, 0);
            t.IsTrue(all() == Points{1}, "the first one does not wait");
            for (int32_t i = 2; i <= 12; ++i) // four pictures for each of the console, that ends in the first of them
                add(i, i % 4 == 1 ? 1 : 0);
            t.IsTrue(all() == Points{4, 8, 12}, "with four times the pictures, as many points as there: each where it was left, and the last one where it is now");
            for (int32_t i = 13; i <= 30; ++i)
                add(i, i % 4 == 1 ? 1 : 0);
            t.IsTrue(all() == Points{16, 20, 24, 28, 30}, "and when there is no room for more only the oldest goes");

            t.IsTrue(trailRests(ram.data(), kAll, 0u, 1) == 0u && ram[kAll + 0x3FC4u] == 0u, "it gets older when a picture of the console ends");
            t.IsTrue(trailRests(ram.data(), kAll, 0u, 0) != 0u && ram[kAll + 0x3FC4u] == 1u, "and rests in the others, but it is still there");
            ram[kAll + 0x3FC4u] = 0u;
            t.IsTrue(trailRests(ram.data(), kAll, 1u, 0) == 1u && ram[kAll + 0x3FC4u] == 0u, "one that is over is over");
        });

        tc.Run("the menu of the pause has two more rows, to save and to close the game", [](TestCase &t)
        {
            using namespace ps2_host;
            constexpr uint32_t kGame = 0x7462F0u, kClass = 0x5DE5D0u, kSaveText = 0x4245F635u, kSaveScreen = 0x1917950u, kMission = 0x729FB0u + 1212u;
            std::vector<uint8_t> ram(0x2000000u);
            const std::array<uint32_t, 9> screens = {1u, 2u, 3u, 4u, 5u, 0u, 10u, 6u, 14u};
            for (uint32_t i = 0u; i < screens.size(); ++i)
            {
                setPauseWord(ram.data(), kGame + i * 12u, kClass);
                setPauseWord(ram.data(), kGame + i * 12u + 4u, 1u);
                setPauseWord(ram.data(), kGame + i * 12u + 8u, screens[i]);
            }
            setPauseWord(ram.data(), kPauseScreens + kPauseSave * 4u, kSaveScreen);
            setPauseWord(ram.data(), kSaveScreen + 4u, kSaveText);
            t.IsTrue(pauseRowsNow(kGame) == kGame && pauseRowAt(kPauseList, 2u, 77u) == 77u, "as the game has them until its menu opens");
            const auto fill = [&](bool photos, bool yearbook)
            {
                std::vector<uint32_t> found;
                const uint32_t rows = pauseRows(ram.data(), kGame, photos, yearbook);
                t.Equals(pauseRowsNow(kGame), rows, "the same when one is chosen");
                for (uint32_t i = 0u; i < static_cast<uint32_t>(pauseRowCount()); ++i)
                {
                    const uint32_t row = pauseRowAt(kPauseList, i, 0u);
                    t.IsTrue(row == rows + i * 12u && pauseWord(ram.data(), row) == kClass && pauseWord(ram.data(), row + 4u) == 1u, "of the same class, and it can be chosen");
                    t.IsTrue(i >= 10u || pauseRowPlace(kPauseList + i * 4u) == kPauseList + i * 4u, "the first ten are where the game writes them");
                    found.push_back(pauseWord(ram.data(), row + 8u));
                }
                return found;
            };
            const auto choose = [&](uint32_t row)
            {
                setPauseWord(ram.data(), kPauseList + 0xCu, row);
                const bool opens = pauseRowOpens(ram.data()) != 0u;
                return std::pair{opens, pauseWish.exchange(PauseWish::None)};
            };
            // The number that a row says and the first thing that its screen does, as the game finds them.
            const auto screenOf = [&](uint32_t row) { return pauseWord(ram.data(), kPauseScreens + pauseWord(ram.data(), kPauseRowsAt + row * 12u + 8u) * 4u); };
            const uint32_t exit = pauseNumber(PauseWish::Exit), notNow = pauseNumber(PauseWish::SaveInMission);

            setPauseWord(ram.data(), kMission, 0xFFFFFFFFu);
            t.IsTrue(fill(false, false) == std::vector<uint32_t>{1u, 2u, 3u, 4u, 5u, 8u, 0u, 10u, exit}, "without what the player has not got yet");
            float height = 0.0f;
            std::memcpy(&height, ram.data() + kPauseList + 0x1Cu, sizeof(height));
            t.IsTrue(height * 0.8f >= 9.0f * 29.0f, "with room to see all of them");
            t.IsTrue(choose(5u) == std::pair{true, PauseWish::None} && choose(7u) == std::pair{true, PauseWish::None}, "saving opens the screen of the game, as the others do");
            t.IsTrue(choose(8u) == std::pair{false, PauseWish::Exit}, "the last one closes the game");
            t.Equals(pauseWord(ram.data(), pauseWord(ram.data(), screenOf(8u)) + 0x14u), 0x4B3FE0u, "where the game looks for its screen there is one that does nothing");
            t.Equals(std::string(reinterpret_cast<const char *>(ram.data()) + pauseRowName(pauseWord(ram.data(), screenOf(8u) + 4u), 1u)), std::string("\xFF\xFF" "QUIT"), "its name, as the texts of the game are");
            t.Equals(pauseRowName(kSaveText, 1234u), 1234u, "and the others have theirs");

            setPauseWord(ram.data(), kMission, 12u);
            t.IsTrue(fill(false, false) == std::vector<uint32_t>{1u, 2u, 3u, 4u, 5u, notNow, 0u, 10u, exit}, "in a mission");
            t.IsTrue(choose(5u) == std::pair{false, PauseWish::SaveInMission}, "it is only told that it cannot be");
            t.Equals(pauseWord(ram.data(), screenOf(5u) + 4u), kSaveText, "and it still says the same");

            t.Equals(fill(true, true).size(), static_cast<size_t>(11u), "all of them");
            t.IsTrue(pauseRowPlace(kPauseList + 40u) + 0x68u == kPauseSpare && pauseRowPlace(kPauseList + 40u + 0x90u) == kPauseList + 40u + 0x90u, "the one that does not fit is not written over the next list");
            pauseRowsOurs.store(false);
        });

        tc.Run("a game with its texts in another language opens with subtitles", [](TestCase &t)
        {
            t.Equals(static_cast<int>(ps2_host::subtitlesAtFirst()), 0, "as it is on the disc");
            ps2_host::textsTranslated.store(true);
            t.Equals(static_cast<int>(ps2_host::subtitlesAtFirst()), 1, "translated");
            ps2_host::textsTranslated.store(false);
        });

        tc.Run("what goes part of the way by a power of the time goes as far at any rate", [](TestCase &t)
        {
            const auto lasts = [](float seconds) { const float fiftieths = seconds * 50.0f; uint32_t bits; std::memcpy(&bits, &fiftieths, sizeof(bits)); return bits; };
            const auto after = [&](int32_t rate, float base) // a fifth of a second towards 1, as the game does it with a base like that
            {
                float place = 0.0f;
                for (int32_t n = 0; n < rate / 5; ++n)
                    place += (1.0f - place) * std::pow(ps2_host::easeFor(base, lasts(1.0f / static_cast<float>(rate))), 1.0f);
                return place;
            };
            const auto pushed = [&](int32_t rate)
            {
                float speed = 0.0f;
                for (int32_t n = 0; n < rate / 5; ++n)
                    speed += 0.01f * std::pow(ps2_host::pushFor(1.9f, lasts(1.0f / static_cast<float>(rate))), 1.0f);
                return speed;
            };
            t.IsTrue(std::fabs(ps2_host::easeFor(0.7f, lasts(1.0f / 30.0f)) - std::pow(0.7f, 5.0f / 3.0f)) < 1e-6f, "at 30 it is what the game had");
            for (const int32_t rate : {60, 90, 120, 180})
            {
                for (const float base : {0.2f, 0.3f, 0.4f, 0.7f, 0.8f})
                    t.IsTrue(std::fabs(after(rate, base) - after(30, base)) < 0.002f, "the same place at " + std::to_string(rate));
                t.IsTrue(std::fabs(pushed(rate) - pushed(30)) < 0.002f, "and the same push at " + std::to_string(rate));
            }
        });

        tc.Run("a bank of sounds is not waited for refresh by refresh", [](TestCase &t)
        {
            t.Equals(ps2_host::bankRefresh(5000000u, 0x147A38u, 7u), 7u, "whoever else waits for a refresh does");
            for (const uint32_t back : {0x3ED6D8u, 0x3EEC10u, 0x3ED79Cu, 0x3EEF30u, 0x3EEFFCu, 0x3EFDD0u, 0x3EFEDCu})
            {
                uint64_t cycle = 1000u;
                while (ps2_host::bankRefresh(cycle, back, 7u) == 7u)
                    cycle += 32u;
                t.IsTrue(cycle - 1000u >= 294912u && cycle - 1000u < 295000u, "it looks again after a millisecond of the console");
            }
            t.IsTrue(ps2_host::bankLooksAgain(3000) && !ps2_host::bankLooksAgain(3400), "for as long as on the console");
            t.Equals(ps2_host::bankLooks(500), 8333, "and the longest waits, that count down, too");
        });

        tc.Run("a camera that is nowhere does not take the ground with it", [](TestCase &t)
        {
            t.IsTrue(withinTown(211.6f) == 211.6f && withinTown(-1275.0f) == -1275.0f && withinTown(0.0f) == 0.0f, "the places of the town, and the insides of the houses, stay as they are");
            t.IsTrue(withinTown(2.36e33f) == 0.0f && withinTown(-2.36e33f) == 0.0f, "what a division by zero gives does not count");
            t.IsTrue(withinTown(std::numeric_limits<float>::quiet_NaN()) == 0.0f && withinTown(std::numeric_limits<float>::infinity()) == 0.0f, "nor what is not a number");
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
