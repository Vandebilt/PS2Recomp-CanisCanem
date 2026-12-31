#include "MiniTest.h"
#include "ps2_audio_stream.h"
#include "ps2x/iop/iop_subsystem.h"
#include "../../ps2xIOP/tests/iop_compat_test_support.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <vector>

namespace
{
    std::vector<int16_t> rampFrames(size_t frames, int16_t first)
    {
        std::vector<int16_t> samples(frames * 2u);
        for (size_t i = 0; i < frames; ++i)
        {
            samples[i * 2u] = static_cast<int16_t>(first + static_cast<int16_t>(i));
            samples[i * 2u + 1u] = static_cast<int16_t>(-(first + static_cast<int16_t>(i)));
        }
        return samples;
    }

    // A game that makes its sound in bursts, one for each of its vblanks, and a device that takes it 10 ms at a time.
    struct Playing
    {
        Spu2FrameRing ring{12000u, 960u, 5760u, 576u}; // as Spu2AudioOutput has it
        double vblanks = 120.0;   // a second
        double rate = 48000.0;    // frames that the game makes in a second
        double now = 0.0, burstAt = 0.0, takenAt = 0.003;
        double owed = 0.0, waiting = 0.0; // frames
        uint64_t taken = 0u;
        std::vector<int16_t> burst = std::vector<int16_t>(4096u, 1000), out = std::vector<int16_t>(960u);

        // `stall` seconds without the game every `every` seconds.
        void play(double seconds, double every = 0.0, double stall = 0.0)
        {
            const double end = now + seconds;
            double stallAt = every > 0.0 ? now + every : end + 1.0;
            waiting = 0.0;
            taken = 0u;
            while (now < end)
            {
                if (burstAt <= takenAt)
                {
                    now = burstAt;
                    owed += rate / vblanks;
                    ring.push(burst.data(), static_cast<size_t>(owed));
                    owed -= static_cast<double>(static_cast<size_t>(owed));
                    burstAt += 1.0 / vblanks;
                    if (now >= stallAt)
                    {
                        burstAt += stall;
                        stallAt += every;
                    }
                }
                else
                {
                    now = takenAt;
                    waiting += static_cast<double>(ring.available());
                    ++taken;
                    ring.pop(out.data(), 480u);
                    takenAt += 0.01;
                }
            }
        }

        // How long a sound waits its turn, in milliseconds.
        double delay() const { return waiting / static_cast<double>(taken) / 48.0; }
    };
}

void register_ps2_audio_stream_tests()
{
    MiniTest::Case("Spu2FrameRing", [](TestCase &tc)
    {
        tc.Run("playback waits for the prebuffer, then keeps frame order", [](TestCase &t)
        {
            Spu2FrameRing ring(64u, 8u, 64u);
            std::vector<int16_t> out(8u, 7);
            const std::vector<int16_t> first = rampFrames(4u, 100);
            ring.push(first.data(), 4u);
            t.Equals(ring.pop(out.data(), 4u), size_t{0}, "a short queue must not start playback");
            t.Equals(out[0], int16_t{0}, "waiting for the prebuffer plays silence");

            const std::vector<int16_t> second = rampFrames(4u, 104);
            ring.push(second.data(), 4u);
            t.Equals(ring.pop(out.data(), 4u), size_t{4}, "a full prebuffer starts playback");
            t.Equals(out[0], int16_t{100}, "the oldest frame plays first");
            t.Equals(out[1], int16_t{-100}, "channels stay interleaved");
            t.Equals(out[6], int16_t{103}, "frames come out in order");
        });

        tc.Run("an underrun pads silence and rebuffers before resuming", [](TestCase &t)
        {
            Spu2FrameRing ring(64u, 8u, 64u);
            const std::vector<int16_t> frames = rampFrames(10u, 1);
            ring.push(frames.data(), 10u);
            std::vector<int16_t> out(32u, 7);
            t.Equals(ring.pop(out.data(), 16u), size_t{10}, "every queued frame should play");
            t.Equals(out[19], int16_t{-10}, "the last queued frame is intact");
            t.Equals(out[20], int16_t{0}, "the missing tail is silence");
            t.Equals(ring.underruns(), uint64_t{1}, "running dry is counted");

            const std::vector<int16_t> trickle = rampFrames(2u, 50);
            ring.push(trickle.data(), 2u);
            t.Equals(ring.pop(out.data(), 2u), size_t{0}, "a trickle after an underrun must wait for the prebuffer");
        });

        tc.Run("a sound waits little, whatever the pictures per second and however fast the game is", [](TestCase &t)
        {
            for (const double vblanks : {60.0, 90.0, 120.0})
            {
                for (const double rate : {48000.0, 48050.0, 47040.0, 48960.0})
                {
                    Playing game;
                    game.vblanks = vblanks;
                    game.rate = rate;
                    game.play(15.0);
                    game.play(20.0);
                    t.IsTrue(game.delay() < (vblanks < 90.0 ? 44.0 : 38.0), "it waits for its turn, not more");
                    t.Equals(game.ring.underruns(), uint64_t{0}, "without running dry");
                    t.IsTrue(std::abs(game.ring.speed() - 1.0) < 0.0031, "and in tune");
                }
            }
        });

        tc.Run("after running dry it keeps more in reserve, for as long as it is of use", [](TestCase &t)
        {
            Playing game;
            game.play(10.0);
            game.play(20.0, 2.0, 0.04); // 40 ms without the game every two seconds
            const uint64_t first = game.ring.underruns();
            t.IsTrue(first >= 1u && first <= 3u, "it soon knows how much");
            game.play(20.0, 2.0, 0.04);
            t.Equals(game.ring.underruns(), first, "and from then on they are not heard");
            game.play(60.0);
            game.play(5.0);
            t.IsTrue(game.delay() < 32.0 && game.ring.reserve() == 576u, "a calm minute later all is as at first");
        });

        tc.Run("while the line gets longer and shorter the sound stays in tune", [](TestCase &t)
        {
            for (const double rate : {48000.0, 48600.0, 47400.0})
            {
                Spu2FrameRing ring{12000u, 960u, 5760u, 576u};
                std::vector<int16_t> tone(2048u), out(960u);
                constexpr double kStep = 2.0 * 3.14159265358979 * 220.0 / 48000.0; // from one frame to the next, 202 at most
                double angle = 0.0, owed = 0.0, madeAt = 0.0, takenAt = 0.003;
                int last = 0, widest = 0, turns = 0;
                size_t frames = 0u;
                for (int step = 0; step < 6000; ++step)
                {
                    if (madeAt <= takenAt)
                    {
                        owed += rate / 144.0;
                        const size_t count = static_cast<size_t>(owed);
                        owed -= static_cast<double>(count);
                        for (size_t i = 0; i < count; ++i, angle += kStep)
                            tone[i * 2u] = tone[i * 2u + 1u] = static_cast<int16_t>(7000.0 * std::sin(angle));
                        ring.push(tone.data(), count);
                        madeAt += 1.0 / 144.0 + (step % 1500 == 700 ? 0.045 : 0.0); // now and then something takes long
                        continue;
                    }
                    ring.pop(out.data(), 480u);
                    takenAt += 0.01;
                    for (size_t i = 0; i < 480u; ++i)
                    {
                        const int now = out[i * 2u];
                        if (step > 400)
                        {
                            widest = std::max(widest, frames != 0u ? std::abs(now - last) : 0);
                            turns += last < 0 && now >= 0 ? 1 : 0;
                            ++frames;
                        }
                        last = now;
                    }
                }
                const double heard = turns * 48000.0 / static_cast<double>(frames);
                t.IsTrue(heard > 217.0 && heard < 222.0, "the note is the same");
                t.IsTrue(widest < 420, "and nothing jumps where a piece is taken out or repeated");
            }
        });

        tc.Run("a game that stops to load something does not leave a longer delay behind", [](TestCase &t)
        {
            Playing game;
            game.play(10.0);
            game.play(12.0, 3.0, 0.4);
            game.play(3.0);
            game.play(1.0);
            t.IsTrue(game.ring.underruns() >= 3u, "each stop is heard, nobody could wait for that");
            t.IsTrue(game.delay() < 32.0 && game.ring.reserve() == 576u, "and leaves nothing behind");
        });

        tc.Run("when sound is missing there is no click, neither when it goes nor when it is back", [](TestCase &t)
        {
            Spu2FrameRing ring{12000u, 960u, 5760u, 576u};
            std::vector<int16_t> tone(960u), out(960u);
            constexpr double kStep = 2.0 * 3.14159265358979 * 440.0 / 48000.0; // 440 Hz: from one frame to the next, 576 at most
            double angle = 0.0;
            int last = 0, widest = 0;
            bool silent = false;
            for (int turn = 0; turn < 600; ++turn)
            {
                if (turn % 100 < 90) // and 100 ms without any
                {
                    for (size_t i = 0; i < 480u; ++i, angle += kStep)
                        tone[i * 2u] = tone[i * 2u + 1u] = static_cast<int16_t>(10000.0 * std::sin(angle));
                    ring.push(tone.data(), 480u);
                }
                ring.pop(out.data(), 480u);
                for (size_t i = 0; i < 480u; ++i)
                {
                    widest = std::max(widest, std::abs(out[i * 2u] - last));
                    last = out[i * 2u];
                }
                silent = silent || (turn > 100 && std::all_of(out.begin(), out.end(), [](int16_t sample) { return sample == 0; }));
            }
            t.IsTrue(ring.underruns() >= 5u, "it does run dry");
            t.IsTrue(widest < 700, "and nothing jumps");
            t.IsTrue(silent, "a long stop ends in silence");
        });

        tc.Run("played at its own speed, what comes out is what went in", [](TestCase &t)
        {
            Spu2FrameRing ring(4096u, 8u, 4096u, 64u);
            const std::vector<int16_t> frames = rampFrames(256u, 0);
            ring.push(frames.data(), 256u);
            std::vector<int16_t> out(200u);
            t.Equals(ring.pop(out.data(), 100u), size_t{100}, "the callback is always filled");
            t.IsTrue(out[0] == 0 && out[2] == 1 && out[198] == 99 && ring.available() == 156u, "frame by frame");
        });

        tc.Run("a full ring drops new frames and a long queue is trimmed to the latency cap", [](TestCase &t)
        {
            Spu2FrameRing ring(16u, 1u, 8u);
            const std::vector<int16_t> frames = rampFrames(20u, 0);
            t.Equals(ring.push(frames.data(), 20u), size_t{16}, "frames beyond capacity are dropped");
            std::vector<int16_t> out(8u);
            t.Equals(ring.pop(out.data(), 4u), size_t{4}, "playback starts");
            t.Equals(out[0], int16_t{8}, "audio more than the latency cap behind is skipped");
        });
    });

    MiniTest::Case("IopSpu2Output", [](TestCase &tc)
    {
        tc.Run("the IOP delivers SPU2 frames at 48 kHz of emulated time", [](TestCase &t)
        {
            iop_test::Host host;
            ps2x::iop::IopSubsystem subsystem(host);
            // 0.1 s of EE time at 294.912 MHz.
            for (int i = 0; i < 100; ++i)
                subsystem.runEeCycles(294912u);
            t.IsTrue(host.audioFrames >= 4800u - 512u && host.audioFrames <= 4800u,
                     "0.1 s should yield 4800 frames, flushed in blocks of at most 512");
        });
    });
}
