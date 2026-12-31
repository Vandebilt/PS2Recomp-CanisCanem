#include "runtime/ps2_gfx_thread.h"

#include "LargeStackThread.h"
#include "ps2_thread_turns.h"
#include "ThreadNaming.h"
#include "runtime/gs/gs_gpu_renderer.h"
#include "runtime/ps2_frame_rate.h"
#include "runtime/ps2_memory.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>

namespace ps2gfx
{
    namespace
    {
        // VU1 programs translated ahead of time have large host frames, though nothing like the recompiled EE code.
        constexpr size_t kStackBytes = 16u * 1024u * 1024u;
        // The EE is held back when this much guest data is waiting.
        constexpr size_t kMaxQueuedBytes = 64u * 1024u * 1024u;

        struct Display
        {
            uint64_t pmode = 0;
            uint64_t smode2 = 0;
            uint64_t dispfb1 = 0;
            uint64_t display1 = 0;
            uint64_t dispfb2 = 0;
            uint64_t display2 = 0;
            uint64_t bgcolor = 0;
            uint64_t vsyncTick = 0;
        };

        Display readDisplay(const GSRegisters &regs)
        {
            Display display;
            display.pmode = regs.pmode;
            display.smode2 = regs.smode2;
            display.dispfb1 = regs.dispfb1;
            display.display1 = regs.display1;
            display.dispfb2 = regs.dispfb2;
            display.display2 = regs.display2;
            display.bgcolor = regs.bgcolor;
            display.vsyncTick = regs.vsyncTick.load(std::memory_order_acquire);
            return display;
        }

        GSRegisters g_captureRegisters{};

        void writeCaptureRegisters(const Display &display)
        {
            g_captureRegisters.pmode = display.pmode;
            g_captureRegisters.smode2 = display.smode2;
            g_captureRegisters.dispfb1 = display.dispfb1;
            g_captureRegisters.display1 = display.display1;
            g_captureRegisters.dispfb2 = display.dispfb2;
            g_captureRegisters.display2 = display.display2;
            g_captureRegisters.bgcolor = display.bgcolor;
            g_captureRegisters.vsyncTick.store(display.vsyncTick, std::memory_order_release);
        }

        struct QueuedJob
        {
            Job job;
            std::optional<Display> display; // registers at the first kick after a vsync
            size_t bytes = 0;
        };

        struct State
        {
            std::atomic<PS2Memory *> memory{nullptr};
            std::mutex mutex;
            std::condition_variable ready;    // the worker waits here for jobs
            std::condition_variable progress; // producers wait here for completions
            std::deque<QueuedJob> queue;
            std::atomic<uint64_t> submitted{0};
            std::atomic<uint64_t> completed{0};
            size_t queuedBytes = 0;
            bool stopping = false;
            std::unique_ptr<LargeStackThread> thread;
            std::atomic<bool> livePath3Mask{false};
            std::function<bool()> deferPredicate;

            // Producer (EE thread) only.
            std::thread::id producer;
            std::optional<bool> fifoPath3Mask;
            uint64_t displayTick = 0;
            uint32_t shownPages = 0;
            uint64_t frameStart = 0; // jobs submitted before the current frame began
        };

        State &state()
        {
            static State instance;
            return instance;
        }

        std::atomic<uint64_t> g_worked{0};

        // PS2X_GFX_STATS=1: every five seconds, how busy the worker was and how long the EE was held back.
        struct Stats
        {
            bool enabled = false;
            std::atomic<uint64_t> jobs{0};
            std::atomic<uint64_t> busyNs{0};
            std::atomic<uint64_t> syncs{0};
            std::atomic<uint64_t> syncNs{0};
            std::atomic<uint64_t> frames{0};
            std::atomic<uint64_t> frameWaitNs{0};
            // From a vblank to the first graphics after it, which is when the picture before them is known to be finished.
            std::atomic<uint64_t> firstKickUs{0};
            std::atomic<uint64_t> latestFirstKickUs{0};
        };

        Stats &stats()
        {
            static Stats instance;
            return instance;
        }

        uint64_t nanosecondsSince(std::chrono::steady_clock::time_point start)
        {
            return static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count());
        }

        void printStats(std::chrono::steady_clock::time_point &last)
        {
            const auto now = std::chrono::steady_clock::now();
            const double seconds = std::chrono::duration<double>(now - last).count();
            if (seconds < 5.0)
                return;
            last = now;
            Stats &s = stats();
            const uint64_t frames = s.frames.exchange(0);
            std::fprintf(stderr, "[gfx] %.1fs jobs=%llu frames=%llu busy=%.0f%% ee-sync=%llu/%.0fms ee-frame-wait=%.0fms first-kick=%.1f/%.1fms\n",
                         seconds, static_cast<unsigned long long>(s.jobs.exchange(0)),
                         static_cast<unsigned long long>(frames),
                         static_cast<double>(s.busyNs.exchange(0)) / 1.0e7 / seconds,
                         static_cast<unsigned long long>(s.syncs.exchange(0)),
                         static_cast<double>(s.syncNs.exchange(0)) / 1.0e6,
                         static_cast<double>(s.frameWaitNs.exchange(0)) / 1.0e6,
                         static_cast<double>(s.firstKickUs.exchange(0)) / 1.0e3 / static_cast<double>(std::max<uint64_t>(frames, 1u)),
                         static_cast<double>(s.latestFirstKickUs.exchange(0)) / 1.0e3);
        }

        thread_local bool t_onWorker = false;

        struct SpareBuffers
        {
            std::mutex mutex;
            std::vector<std::vector<uint8_t>> buffers; // oldest first
        };

        SpareBuffers &spareBuffers()
        {
            static SpareBuffers instance;
            return instance;
        }

        void recycle(Job &job)
        {
            constexpr size_t kWorthKeeping = 16u * 1024u; // the heap is quick with the small ones
            constexpr size_t kMaxSpares = 12u;
            SpareBuffers &spares = spareBuffers();
            for (auto *streams : {&job.path3, &job.vif1})
            {
                for (std::vector<uint8_t> &data : *streams)
                {
                    if (data.capacity() < kWorthKeeping)
                        continue;
                    std::lock_guard<std::mutex> lock(spares.mutex);
                    if (spares.buffers.size() < kMaxSpares)
                        spares.buffers.push_back(std::move(data));
                }
            }
        }

        void execute(PS2Memory &memory, QueuedJob &item)
        {
            if (item.display)
                writeCaptureRegisters(*item.display);
            if (item.job.empty())
            {
                ps2gs::EndGpuRendererPicture();
                return;
            }
            try
            {
                for (const auto &packet : item.job.path3)
                    memory.submitGifPacket(GifPathId::Path3, packet.data(), static_cast<uint32_t>(packet.size()), false);
                for (const auto &stream : item.job.vif1)
                    memory.processVIF1Data(stream.data(), static_cast<uint32_t>(stream.size()));
                if (memory.m_gifArbiter)
                    memory.m_gifArbiter->drain();
            }
            catch (const std::exception &error)
            {
                // Nothing on this thread may unwind past the queue, or the EE would wait forever.
                std::cerr << "[gfx] job failed: " << error.what() << std::endl;
            }
        }

        void run(PS2Memory &memory)
        {
            t_onWorker = true;
            ThreadNaming::SetCurrentThreadName("GfxThread");
            ps2_host::goFirst();
            State &s = state();
            auto statsTime = std::chrono::steady_clock::now();
            for (;;)
            {
                QueuedJob item;
                {
                    std::unique_lock<std::mutex> lock(s.mutex);
                    s.ready.wait(lock, [&s]() { return s.stopping || !s.queue.empty(); });
                    if (s.queue.empty())
                        return;
                    item = std::move(s.queue.front());
                    s.queue.pop_front();
                }
                const auto begin = std::chrono::steady_clock::now();
                execute(memory, item);
                recycle(item.job);
                const uint64_t took = nanosecondsSince(begin);
                g_worked.fetch_add(took, std::memory_order_relaxed);
                if (stats().enabled)
                {
                    stats().busyNs += took;
                    ++stats().jobs;
                    printStats(statsTime);
                }
                s.livePath3Mask.store(memory.isPath3Masked(), std::memory_order_release);
                {
                    std::lock_guard<std::mutex> lock(s.mutex);
                    s.queuedBytes -= item.bytes;
                    s.completed.fetch_add(1, std::memory_order_release);
                }
                s.progress.notify_all();
            }
        }

        bool containsOnlyMaskCodes(const std::vector<uint8_t> &quadword, std::optional<bool> &mask)
        {
            // A FIFO quadword made of NOP, MSKPATH3 and FLUSH codes carries no data, so its mask bit is known now.
            for (size_t offset = 0; offset + 4u <= quadword.size(); offset += 4u)
            {
                uint32_t code = 0u;
                std::memcpy(&code, quadword.data() + offset, sizeof(code));
                const uint32_t opcode = (code >> 24) & 0x7Fu;
                if (opcode == 0x06u)
                    mask = (code & 0x8000u) != 0u;
                else if (opcode != 0x00u && opcode != 0x10u && opcode != 0x11u && opcode != 0x13u)
                    return false;
            }
            return true;
        }

        uint32_t pagesOf(uint64_t dispfb1, uint64_t dispfb2) { return static_cast<uint32_t>(dispfb1 & 0x1FFu) | static_cast<uint32_t>(dispfb2 & 0x1FFu) << 16u; }

        // Hands a job to the worker. The first one after a vblank takes with it what the display circuits show.
        void enqueue(PS2Memory &memory, QueuedJob &&item)
        {
            State &s = state();
            const Display display = readDisplay(memory.gs());
            const bool newFrame = display.vsyncTick != s.displayTick;
            if (newFrame)
            {
                item.display = display;
                s.displayTick = display.vsyncTick;
                s.shownPages = pagesOf(display.dispfb1, display.dispfb2);
            }
            s.producer = std::this_thread::get_id();
            {
                std::unique_lock<std::mutex> lock(s.mutex);
                if (newFrame)
                {
                    // Let the worker be at most one frame behind: everything older than the previous frame must be done.
                    const auto begin = std::chrono::steady_clock::now();
                    s.progress.wait(lock, [&s]() { return s.completed.load(std::memory_order_acquire) >= s.frameStart; });
                    if (stats().enabled)
                    {
                        stats().frameWaitNs += nanosecondsSince(begin);
                        ++stats().frames;
                        const uint64_t first = static_cast<uint64_t>(ps2perf::frameRate().sinceVblank() * 1.0e6);
                        stats().firstKickUs += first;
                        if (first > stats().latestFirstKickUs.load())
                            stats().latestFirstKickUs.store(first);
                    }
                    s.frameStart = s.submitted.load(std::memory_order_acquire);
                }
                s.progress.wait(lock, [&s, &item]() { return s.queue.empty() || s.queuedBytes + item.bytes <= kMaxQueuedBytes; });
                s.queuedBytes += item.bytes;
                s.queue.push_back(std::move(item));
                s.submitted.fetch_add(1, std::memory_order_release);
            }
            s.ready.notify_one();
        }
    }

    void start(PS2Memory &memory)
    {
        State &s = state();
        stop();
        s.memory.store(&memory, std::memory_order_release);
        s.stopping = false;
        s.submitted.store(0);
        s.completed.store(0);
        s.queuedBytes = 0;
        s.fifoPath3Mask.reset();
        s.frameStart = 0;
        s.producer = std::thread::id{};
        s.livePath3Mask.store(memory.isPath3Masked());
        const char *statsSetting = std::getenv("PS2X_GFX_STATS");
        stats().enabled = statsSetting && statsSetting[0] != '0';
        const Display display = readDisplay(memory.gs());
        s.displayTick = display.vsyncTick;
        writeCaptureRegisters(display);
        s.thread = std::make_unique<LargeStackThread>(kStackBytes, [&memory]() { run(memory); });
    }

    void stop()
    {
        State &s = state();
        if (!s.thread)
            return;
        {
            std::lock_guard<std::mutex> lock(s.mutex);
            s.stopping = true;
        }
        s.ready.notify_all();
        s.thread->join();
        s.thread.reset();
        s.memory.store(nullptr, std::memory_order_release);
    }

    bool active(const PS2Memory &memory)
    {
        return state().memory.load(std::memory_order_acquire) == &memory;
    }

    bool onWorker()
    {
        return t_onWorker;
    }

    std::vector<uint8_t> takeBuffer(size_t bytes)
    {
        std::vector<uint8_t> buffer;
        {
            SpareBuffers &spares = spareBuffers();
            std::lock_guard<std::mutex> lock(spares.mutex);
            // The latest one that is long enough, which the caches may still hold; if there is none, the longest.
            auto best = spares.buffers.end();
            for (auto it = spares.buffers.begin(); it != spares.buffers.end(); ++it)
            {
                if (best == spares.buffers.end() || it->capacity() >= std::min(bytes, best->capacity()))
                    best = it;
            }
            if (best != spares.buffers.end())
            {
                buffer = std::move(*best);
                spares.buffers.erase(best);
            }
        }
        buffer.clear();
        buffer.reserve(bytes);
        return buffer;
    }

    void submit(Job &&job)
    {
        State &s = state();
        PS2Memory *memory = s.memory.load(std::memory_order_acquire);
        if (!memory || job.empty())
            return;

        QueuedJob item;
        for (const auto &packet : job.path3)
            item.bytes += packet.size();
        for (const auto &stream : job.vif1)
            item.bytes += stream.size();

        if (job.vif1Fifo)
        {
            std::optional<bool> mask = s.fifoPath3Mask;
            bool known = true;
            for (const auto &stream : job.vif1)
                known = known && containsOnlyMaskCodes(stream, mask);
            if (known)
                s.fifoPath3Mask = mask;
            else
                s.fifoPath3Mask.reset();
        }
        else if (!job.vif1.empty())
        {
            s.fifoPath3Mask.reset(); // a DMA chain may hold its own MSKPATH3 codes
        }

        item.job = std::move(job);
        enqueue(*memory, std::move(item));
    }

    void vblankOver(PS2Memory &memory)
    {
        const State &s = state();
        const auto &gs = memory.gs();
        if (active(memory) && gs.vsyncTick.load(std::memory_order_relaxed) != s.displayTick && pagesOf(gs.dispfb1, gs.dispfb2) != s.shownPages)
            enqueue(memory, QueuedJob{});
    }

    void waitIdle()
    {
        State &s = state();
        if (t_onWorker)
            return;
        if (!s.memory.load(std::memory_order_acquire))
        {
            // Nothing is deferred, but a GPU renderer may still be working through what it was given.
            ps2gs::WaitGpuRendererIdle();
            return;
        }
        const uint64_t target = s.submitted.load(std::memory_order_acquire);
        if (s.completed.load(std::memory_order_acquire) < target)
        {
            const auto begin = std::chrono::steady_clock::now();
            std::unique_lock<std::mutex> lock(s.mutex);
            s.progress.wait(lock, [&s, target]() { return s.completed.load(std::memory_order_acquire) >= target; });
            if (stats().enabled)
            {
                stats().syncNs += nanosecondsSince(begin);
                ++stats().syncs;
            }
        }
        // What the jobs handed on to a GPU renderer has to be drawn too: FINISH, SIGNAL and LABEL are raised there.
        ps2gs::WaitGpuRendererIdle();
        // The GS is about to be used from the EE: captures must see the registers of the EE's frame.
        if (std::this_thread::get_id() == s.producer)
        {
            PS2Memory *memory = s.memory.load(std::memory_order_acquire);
            const Display display = readDisplay(memory->gs());
            if (display.vsyncTick != s.displayTick && s.completed.load(std::memory_order_acquire) >= s.submitted.load())
            {
                writeCaptureRegisters(display);
                s.displayTick = display.vsyncTick;
                s.shownPages = pagesOf(display.dispfb1, display.dispfb2);
            }
        }
    }

    void waitIdle(const PS2Memory &memory)
    {
        if (active(memory))
            waitIdle();
    }

    uint64_t worked() { return g_worked.load(std::memory_order_relaxed); }

    bool busy()
    {
        State &s = state();
        return s.completed.load(std::memory_order_acquire) < s.submitted.load(std::memory_order_acquire);
    }

    bool observedPath3Mask(const PS2Memory &memory)
    {
        State &s = state();
        if (!active(memory) || t_onWorker || !busy())
            return memory.isPath3Masked();
        if (s.fifoPath3Mask)
            return *s.fifoPath3Mask;
        return s.livePath3Mask.load(std::memory_order_acquire);
    }

    void setDeferPredicate(std::function<bool()> predicate)
    {
        state().deferPredicate = std::move(predicate);
    }

    bool canDefer()
    {
        const State &s = state();
        return !s.deferPredicate || s.deferPredicate();
    }

    const GSRegisters &captureRegisters()
    {
        return g_captureRegisters;
    }
}
