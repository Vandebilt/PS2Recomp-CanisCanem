#include "MiniTest.h"
#include "runtime/ps2_gfx_thread.h"
#include "runtime/ps2_memory.h"
#include "runtime/gs/gs_frontend.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

namespace
{
    constexpr uint32_t kVif1Channel = 0x10009000u;
    constexpr uint32_t kSource = 0x00030000u;
    constexpr uint32_t kGifStat = 0x10003020u;

    uint32_t vifCmd(uint8_t opcode, uint8_t num, uint16_t imm)
    {
        return (static_cast<uint32_t>(opcode) << 24) | (static_cast<uint32_t>(num) << 16) | imm;
    }

    // Holds the VU1 kick (and with it the thread that runs VIF1) until the test opens it, so the test can look at the
    // EE side while graphics work is still pending. The timeout keeps a broken implementation from hanging the run.
    struct Gate
    {
        std::mutex mutex;
        std::condition_variable opened;
        bool open = false;
        std::atomic<bool> ran{false};
        std::thread::id thread;

        void pass()
        {
            std::unique_lock<std::mutex> lock(mutex);
            opened.wait_for(lock, std::chrono::seconds(2), [this]() { return open; });
            thread = std::this_thread::get_id();
        }

        void release()
        {
            {
                std::lock_guard<std::mutex> lock(mutex);
                open = true;
            }
            opened.notify_all();
        }

        std::thread releaseAfter(int milliseconds)
        {
            return std::thread([this, milliseconds]()
                               {
                std::this_thread::sleep_for(std::chrono::milliseconds(milliseconds));
                release(); });
        }
    };

    // A memory with the worker attached and a VU1 kick that waits at `gate`.
    struct Deferred
    {
        PS2Memory mem;
        Gate gate;

        bool begin()
        {
            if (!mem.initialize())
                return false;
            mem.setVu1MscalCallback([this](uint32_t, uint32_t, uint32_t)
                                    {
                gate.pass();
                gate.ran = true; });
            ps2gfx::start(mem);
            return true;
        }

        ~Deferred()
        {
            gate.release();
            ps2gfx::stop();
        }
    };

    // MSCAL 0, then an UNPACK V4-32 of one vector to VU1 address 0. Two quadwords.
    std::vector<uint32_t> makeKickAndUnpack(uint32_t x, uint32_t y, uint32_t z, uint32_t w)
    {
        return {vifCmd(0x14u, 0u, 0u), vifCmd(0x01u, 0u, 0x0101u), vifCmd(0x6Cu, 1u, 0u), x, y, z, w,
                vifCmd(0x00u, 0u, 0u)};
    }

    void kickVif1(PS2Memory &mem, const std::vector<uint32_t> &stream)
    {
        std::memcpy(mem.getRDRAM() + kSource, stream.data(), stream.size() * sizeof(uint32_t));
        mem.writeIORegister(kVif1Channel + 0x10u, kSource);
        mem.writeIORegister(kVif1Channel + 0x20u, static_cast<uint32_t>(stream.size() / 4u));
        mem.writeIORegister(kVif1Channel + 0x00u, 0x101u); // STR, from memory
    }

    uint32_t vu1Word(PS2Memory &mem, uint32_t index)
    {
        uint32_t value = 0u;
        std::memcpy(&value, mem.getVU1Data() + index * sizeof(uint32_t), sizeof(value));
        return value;
    }
}

void register_ps2_gfx_thread_tests()
{
    MiniTest::Case("PS2GfxThread", [](TestCase &tc)
    {
        tc.Run("VIF1 DMA returns before its work runs and the channel already looks complete", [](TestCase &t)
        {
            Deferred d;
            t.IsTrue(d.begin(), "PS2Memory initialize should succeed");

            kickVif1(d.mem, makeKickAndUnpack(1u, 2u, 3u, 4u));

            t.IsFalse(d.gate.ran.load(), "the kick should return before the VIF1 work has run");
            t.Equals(d.mem.readIORegister(kVif1Channel) & 0x100u, 0u, "CHCR.STR should read back clear");
            const auto causes = d.mem.consumeCompletedDmacCauses();
            t.IsTrue(causes.size() == 1u && causes[0] == 1u, "the VIF1 completion should be queued at once");

            d.gate.release();
            ps2gfx::waitIdle();
            t.IsTrue(d.gate.ran.load(), "the queued work should run");
            t.IsTrue(d.gate.thread != std::this_thread::get_id(), "the work should run on the graphics thread");
            t.Equals(vu1Word(d.mem, 3u), 4u, "the UNPACK after the kick should reach VU1 memory");
        });

        tc.Run("an EE read of VU1 data waits for the queued VIF1 work", [](TestCase &t)
        {
            Deferred d;
            t.IsTrue(d.begin(), "PS2Memory initialize should succeed");

            kickVif1(d.mem, makeKickAndUnpack(1u, 2u, 3u, 4u));
            std::thread releaser = d.gate.releaseAfter(50);
            t.Equals(d.mem.read32(PS2_VU1_DATA_BASE), 1u, "the read should see the unpacked value");
            releaser.join();
        });

        tc.Run("VIF1 data is copied when the DMA is kicked", [](TestCase &t)
        {
            Deferred d;
            t.IsTrue(d.begin(), "PS2Memory initialize should succeed");

            kickVif1(d.mem, makeKickAndUnpack(1u, 2u, 3u, 4u));
            std::memset(d.mem.getRDRAM() + kSource, 0, 32u); // the game reuses its buffer
            d.gate.release();
            ps2gfx::waitIdle();
            t.Equals(vu1Word(d.mem, 0u), 1u, "the worker should see the data as it was at the kick");
        });

        tc.Run("the buffer of a job that has run is used again", [](TestCase &t)
        {
            Deferred d;
            t.IsTrue(d.begin(), "PS2Memory initialize should succeed");

            std::vector<uint8_t> data(64u * 1024u, 0u); // VIF NOPs
            const uint8_t *const place = data.data();
            ps2gfx::Job job;
            job.vif1.push_back(std::move(data));
            ps2gfx::submit(std::move(job));
            ps2gfx::waitIdle();

            const std::vector<uint8_t> again = ps2gfx::takeBuffer(1000u);
            t.IsTrue(again.empty() && again.capacity() >= 64u * 1024u && again.data() == place, "the next buffer should be the one that came back");
            const std::vector<uint8_t> longer = ps2gfx::takeBuffer(256u * 1024u);
            t.IsTrue(longer.empty() && longer.capacity() >= 256u * 1024u && longer.data() != place, "one in use must not be given twice, and there has to be room");
        });

        tc.Run("GIF_STAT reports a FIFO MSKPATH3 without waiting for queued work", [](TestCase &t)
        {
            Deferred d;
            t.IsTrue(d.begin(), "PS2Memory initialize should succeed");

            kickVif1(d.mem, makeKickAndUnpack(1u, 2u, 3u, 4u));
            const uint32_t setMask = vifCmd(0x06u, 0u, 0x8000u);
            d.mem.write128(0x10005000u, _mm_set_epi32(0, 0, 0, static_cast<int32_t>(setMask)));

            t.IsTrue((d.mem.readIORegister(kGifStat) & 0x2u) != 0u, "M3P should show the mask just written");
            t.IsFalse(d.gate.ran.load(), "neither the FIFO write nor the status read should wait");

            d.gate.release();
            ps2gfx::waitIdle();
            t.IsTrue(d.mem.isPath3Masked(), "the queued FIFO command should execute MSKPATH3");
            t.IsTrue((d.mem.readIORegister(kGifStat) & 0x2u) != 0u, "M3P should stay set");
        });

        tc.Run("a VIF1 FBRST waits for the queued VIF1 work", [](TestCase &t)
        {
            Deferred d;
            t.IsTrue(d.begin(), "PS2Memory initialize should succeed");

            kickVif1(d.mem, makeKickAndUnpack(1u, 2u, 3u, 4u));
            std::thread releaser = d.gate.releaseAfter(50);
            d.mem.writeIORegister(0x10003C10u, 0x1u); // VIF1_FBRST.RST
            t.IsTrue(d.gate.ran.load(), "the reset should happen after the work queued before it");
            releaser.join();
        });

        tc.Run("clearing CSR FINISH waits for the queued work that may set it", [](TestCase &t)
        {
            Deferred d;
            t.IsTrue(d.begin(), "PS2Memory initialize should succeed");
            d.mem.setVu1MscalCallback([&d](uint32_t, uint32_t, uint32_t)
                                      {
                d.gate.pass();
                d.mem.gs().csr.fetch_or(0x2ull); // FINISH, as the GS would when the drawing completes
                d.gate.ran = true; });

            kickVif1(d.mem, makeKickAndUnpack(1u, 2u, 3u, 4u));
            std::thread releaser = d.gate.releaseAfter(50);
            d.mem.write32(0x12001000u, 0x2u); // write one to clear FINISH
            releaser.join();
            ps2gfx::waitIdle();
            t.Equals(d.mem.gs().csr.load() & 0x2ull, 0ull, "FINISH from the earlier drawing should not survive the clear");
        });

        tc.Run("a direct GS register write waits for the queued work", [](TestCase &t)
        {
            Deferred d;
            t.IsTrue(d.begin(), "PS2Memory initialize should succeed");
            GS gs;
            gs.init(d.mem.getGSVRAM(), static_cast<uint32_t>(PS2_GS_VRAM_SIZE), &d.mem.gs());

            kickVif1(d.mem, makeKickAndUnpack(1u, 2u, 3u, 4u));
            std::thread releaser = d.gate.releaseAfter(50);
            gs.writeRegister(0x4Cu, 0ull); // FRAME_1
            t.IsTrue(d.gate.ran.load(), "the GS access should happen after the work queued before it");
            releaser.join();
        });

        tc.Run("the EE is held back when the graphics thread is more than a frame behind", [](TestCase &t)
        {
            Deferred d;
            t.IsTrue(d.begin(), "PS2Memory initialize should succeed");

            d.mem.gs().vsyncTick.store(1u);
            kickVif1(d.mem, makeKickAndUnpack(1u, 2u, 3u, 4u)); // frame 1, stuck on the graphics thread
            d.mem.gs().vsyncTick.store(2u);
            kickVif1(d.mem, makeKickAndUnpack(1u, 2u, 3u, 4u)); // frame 2: one frame of lead is allowed
            t.IsFalse(d.gate.ran.load(), "one frame of lead should not make the EE wait");

            std::thread releaser = d.gate.releaseAfter(50);
            d.mem.gs().vsyncTick.store(3u);
            kickVif1(d.mem, makeKickAndUnpack(1u, 2u, 3u, 4u)); // frame 3 waits for frame 1
            t.IsTrue(d.gate.ran.load(), "the EE should wait for the oldest frame before queuing a third");
            releaser.join();
        });

        tc.Run("a picture put up in a vblank is told of when that is over, without waiting for more graphics", [](TestCase &t)
        {
            Deferred deferred;
            t.IsTrue(deferred.begin(), "PS2Memory should initialize");
            deferred.gate.release();
            const auto over = [&deferred](uint64_t tick, uint64_t page)
            {
                deferred.mem.gs().dispfb1 = page;
                deferred.mem.gs().vsyncTick.store(tick);
                ps2gfx::vblankOver(deferred.mem);
                while (ps2gfx::busy())
                    std::this_thread::yield();
                return ps2gfx::captureRegisters().vsyncTick.load();
            };
            t.Equals(over(5u, 70u), uint64_t{5}, "another page: there is a picture");
            t.Equals(ps2gfx::captureRegisters().dispfb1 & 0x1FFu, uint64_t{70}, "that one");
            t.Equals(over(6u, 70u), uint64_t{5}, "the same page: the game has nothing new, and may be drawing in it");
            t.Equals(over(7u, 0u), uint64_t{7}, "and the next one");
            t.Equals(over(7u, 70u), uint64_t{7}, "only once for each vblank");
        });

        tc.Run("a vetoed kick and a stopped worker process inside the kick", [](TestCase &t)
        {
            Deferred d;
            t.IsTrue(d.begin(), "PS2Memory initialize should succeed");
            d.gate.release();

            ps2gfx::setDeferPredicate([]() { return false; });
            kickVif1(d.mem, makeKickAndUnpack(1u, 2u, 3u, 4u));
            t.IsTrue(d.gate.ran.load(), "a vetoed kick should run before returning");
            t.IsTrue(d.gate.thread == std::this_thread::get_id(), "a vetoed kick should run on the EE thread");
            ps2gfx::setDeferPredicate(nullptr);

            d.gate.ran = false;
            ps2gfx::stop();
            kickVif1(d.mem, makeKickAndUnpack(5u, 6u, 7u, 8u));
            t.IsTrue(d.gate.ran.load(), "without a worker the kick should run before returning");
            t.IsTrue(d.gate.thread == std::this_thread::get_id(), "without a worker the kick should run on the EE thread");
            t.Equals(vu1Word(d.mem, 0u), 5u, "without a worker the data should be there at once");
        });
    });
}
