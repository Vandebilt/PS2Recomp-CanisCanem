#pragma once

#include "ps2_runtime.h"
#include "ps2_watched_memory.h"
#include "runtime/ee_fast_registry.h"
#include "runtime/ee_scheduler.h"
#include "Kernel/GuestSwitch.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

// PS2X_EE_CHECK=<n>: are the fast twins (tools/eefast.py) right? The game runs on the originals, and many of the calls it makes
// are made again with the twin from the same state, to report the twins that leave something else behind: the first n calls to
// every function, and from then on as many as fit in half of the time, spread over all of them and over the whole game. A twin
// can be right a thousand times and wrong where an animation starts over.
//
// A call that reaches the hardware, the kernel or a host function cannot be made twice. It is let go, and does not keep the
// functions it calls from being checked the next time.
namespace ee_check
{
    // Only the thread of the EE uses these.
    inline bool g_checking = false;  // inside a call that is being made twice
    inline bool g_unsafe = false;    // it turned out that it cannot be

    // The clocks, and the interrupts they bring, wait until the call is over, so that both runs of it see the same console. False
    // when there is something to charge now.
    inline bool putOff(uint32_t &cycles)
    {
        constexpr uint64_t kPatience = 4000000u; // it may be waiting for one of those interrupts
        if (ee_hold::g_depth != 0u || (g_checking && !g_unsafe))
        {
            ee_hold::g_cycles += cycles;
            if (ee_hold::g_depth != 0u || ee_hold::g_cycles < kPatience)
                return true;
            g_unsafe = true;
            cycles = 0u;
        }
        cycles += static_cast<uint32_t>(ee_hold::g_cycles);
        ee_hold::g_cycles = 0u;
        return false;
    }

    struct Function
    {
        const EeFastFunction *twin = nullptr;
        uint64_t calls = 0u;
        int64_t again = 0; // not before this moment
        uint32_t done = 0u, unsafe = 0u, wrong = 0u, flags = 0u;
    };

    struct Settings
    {
        uint32_t first = 3u;             // calls to every function that are checked as they come
        double share = 0.5;              // of the time, for the rest
        int64_t gap = 200000000;         // nanoseconds between two checks of a function
        uint64_t from = 0u;              // vertical blank to start at
        std::string list;                // file that says how each function is doing
        std::function<void(const char *)> say = [](const char *line) { std::fprintf(stderr, "[ee-check] %s\n", line); };
    };

    class Checker
    {
    public:
        explicit Checker(Settings settings) : m_settings(std::move(settings)), m_start(now()), m_told(m_start) {}

        void add(const EeFastFunction &twin) { m_functions[twin.address].twin = &twin; }
        const Function &at(uint32_t address) const { return m_functions.at(address); }

        // In the place of every function that has a twin.
        void call(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const auto found = m_functions.find(ctx->pc);
            if (found == m_functions.end()) // the scheduler goes on in the middle of one: only the original can
            {
                runtime->lookupFunction(ctx->pc)(rdram, ctx, runtime);
                return;
            }
            Function &function = found->second;
            ++function.calls;
            if (g_checking || !due(function, *runtime))
            {
                runToEnd(function.twin->original, rdram, ctx, runtime);
                return;
            }
            const int64_t start = now();
            // Also when a thread switch leaves by throwing.
            struct End
            {
                Checker &checker;
                Function &function;
                int64_t start;
                ~End()
                {
                    g_checking = false;
                    const int64_t end = now();
                    checker.m_spent += end - start;
                    const bool early = function.done + function.unsafe < checker.m_settings.first;
                    function.again = early ? 0 : end + checker.m_settings.gap;
                    checker.tell(end);
                }
            } end{*this, function, start};
            checkTwice(function, rdram, ctx, runtime);
        }

        void tellNow() { tell(now(), true); }

    private:
        static int64_t now()
        {
            return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
        }

        bool due(const Function &function, PS2Runtime &runtime)
        {
            if (m_settings.from != 0u)
            {
                if (runtime.eeScheduler().currentVSyncTick() < m_settings.from)
                    return false;
                m_settings.from = 0u;
                m_start = now();
            }
            if (function.done + function.unsafe < m_settings.first)
                return true;
            const int64_t moment = now();
            return moment >= function.again && static_cast<double>(m_spent) < m_settings.share * static_cast<double>(moment - m_start);
        }

        // A function to its end, also when it leaves in the middle for the scheduler to go on: the recompiler cut some into pieces,
        // and wrote the calls of a function to itself as jumps. What goes on then are the originals.
        static void runToEnd(PS2Runtime::RecompiledFunction function, uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t back = getRegU32(ctx, 31), stack = getRegU32(ctx, 29); // an inner call may come back to the same place
            const uint64_t unwinds = ee_switch::t_unwindRequests;
            function(rdram, ctx, runtime);
            ee_hold::g_left = false;
            for (uint32_t n = 0u; (ctx->pc != back || getRegU32(ctx, 29) != stack) && n < 10000000u && ee_switch::t_unwindRequests == unwinds &&
                                  !ee_switch::t_deferred && runtime->hasFunction(ctx->pc);
                 ++n)
            {
                runtime->lookupFunction(ctx->pc)(rdram, ctx, runtime);
                ee_hold::g_left = false;
            }
        }

        void checkTwice(Function &function, uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            uint8_t *const scratchpad = runtime->memory().getScratchpad(), *const vu0 = runtime->memory().getVU0Data();
            if (m_ram == nullptr)
                m_ram = std::make_unique<ps2_watched::Twice>(rdram, PS2_RAM_SIZE);
            m_ram->begin();
            std::memcpy(m_scratchpad[0], scratchpad, PS2_SCRATCHPAD_SIZE);
            std::memcpy(m_vu0[0], vu0, PS2_VU0_DATA_SIZE);
            m_before = *ctx;
            const uint64_t owed = ee_hold::g_cycles, unwinds = ee_switch::t_unwindRequests;
            g_checking = true;
            g_unsafe = false;
            ++function.unsafe; // unless it gets through
            runToEnd(function.twin->original, rdram, ctx, runtime);
            if (g_unsafe || ee_switch::t_unwindRequests != unwinds || ee_switch::t_deferred)
                return;
            --function.unsafe;
            ++function.done;
            ++m_checks;

            const uint64_t cycles = ee_hold::g_cycles;
            m_after = *ctx;
            std::memcpy(m_scratchpad[1], scratchpad, PS2_SCRATCHPAD_SIZE);
            std::memcpy(m_vu0[1], vu0, PS2_VU0_DATA_SIZE);
            m_ram->between();
            std::memcpy(scratchpad, m_scratchpad[0], PS2_SCRATCHPAD_SIZE);
            std::memcpy(vu0, m_vu0[0], PS2_VU0_DATA_SIZE);
            *ctx = m_before;
            ee_hold::g_cycles = owed;

            m_what.clear();
            try
            {
                runToEnd(function.twin->twin, rdram, ctx, runtime);
            }
            catch (...)
            {
                g_unsafe = true;
            }
            if (g_unsafe || ee_switch::t_unwindRequests != unwinds || ee_switch::t_deferred)
                note("it does not come back (pc %x)", ctx->pc);
            ee_switch::t_deferred = false;
            compareRegisters(*ctx);
            compare("scratchpad", m_scratchpad[1], scratchpad, PS2_SCRATCHPAD_SIZE);
            compare("vu0 memory", m_vu0[1], vu0, PS2_VU0_DATA_SIZE);
            if (const int64_t different = m_ram->finish(); different >= 0)
                note("memory %x is %08x, the original leaves %08x", static_cast<unsigned>(different), m_ram->was(), m_ram->shouldBe());
            if (!m_what.empty())
            {
                if (++function.wrong <= 3u)
                    say("%x, call %llu: %s", function.twin->address, static_cast<unsigned long long>(function.calls), m_what.c_str());
            }
            else
            {
                // A twin leaves out the flags that nobody is going to read; it is worth knowing which.
                compare("mac flags", &m_after.vu0_mac_flags, &ctx->vu0_mac_flags, 4u);
                compare("clip flags", &m_after.vu0_clip_flags, &ctx->vu0_clip_flags, 4u);
                compare("status", &m_after.vu0_status, &ctx->vu0_status, 2u);
                if (!m_what.empty() && ++function.flags == 1u)
                    say("%x, call %llu, only: %s", function.twin->address, static_cast<unsigned long long>(function.calls), m_what.c_str());
            }

            *ctx = m_after;
            std::memcpy(scratchpad, m_scratchpad[1], PS2_SCRATCHPAD_SIZE);
            std::memcpy(vu0, m_vu0[1], PS2_VU0_DATA_SIZE);
            ee_hold::g_cycles = cycles;
        }

        void compareRegisters(const R5900Context &twin)
        {
            const R5900Context &right = m_after;
            compare("pc", &right.pc, &twin.pc, 4u);
            compare("r", right.r, twin.r, sizeof(right.r), 16u);
            compare("f", right.f, twin.f, sizeof(right.f), 4u);
            compare("vf", right.vu0_vf, twin.vu0_vf, sizeof(right.vu0_vf), 16u);
            compare("vi", right.vi, twin.vi, sizeof(right.vi), 2u);
            compare("acc", &right.f_acc, &twin.f_acc, 4u);
            compare("vu0 acc", &right.vu0_acc, &twin.vu0_acc, 16u);
            compare("q", &right.vu0_q, &twin.vu0_q, 4u);
            compare("i", &right.vu0_i, &twin.vu0_i, 4u);
            compare("vu0 r", &right.vu0_r, &twin.vu0_r, 16u);
            compare("hi", &right.hi, &twin.hi, 8u);
            compare("lo", &right.lo, &twin.lo, 8u);
            compare("hi1", &right.hi1, &twin.hi1, 8u);
            compare("lo1", &right.lo1, &twin.lo1, 8u);
            compare("sa", &right.sa, &twin.sa, 4u);
            compare("fcr31", &right.fcr31, &twin.fcr31, 4u);
        }

        void compare(const char *name, const void *right, const void *twin, size_t bytes, size_t each = 0u)
        {
            if (!m_what.empty() || std::memcmp(right, twin, bytes) == 0)
                return;
            size_t at = 0u;
            while (static_cast<const uint8_t *>(right)[at] == static_cast<const uint8_t *>(twin)[at])
                ++at;
            at &= ~size_t{3u};
            uint32_t x = 0u, y = 0u;
            std::memcpy(&x, static_cast<const uint8_t *>(right) + at, std::min<size_t>(4u, bytes - at));
            std::memcpy(&y, static_cast<const uint8_t *>(twin) + at, std::min<size_t>(4u, bytes - at));
            if (each != 0u)
                note("%s%u+%x is %08x, the original leaves %08x", name, static_cast<unsigned>(at / each), static_cast<unsigned>(at % each), y, x);
            else
                note("%s+%x is %08x, the original leaves %08x", name, static_cast<unsigned>(at), y, x);
        }

        template <class... Values>
        void note(const char *format, Values... values)
        {
            if (!m_what.empty())
                return;
            char text[200];
            std::snprintf(text, sizeof(text), format, values...);
            m_what = text;
        }

        template <class... Values>
        void say(const char *format, Values... values)
        {
            char text[300];
            std::snprintf(text, sizeof(text), format, values...);
            m_settings.say(text);
        }

        void tell(int64_t moment, bool always = false)
        {
            if (!always && moment - m_told < 10000000000ll)
                return;
            m_told = moment;
            uint32_t called = 0u, tried = 0u, never = 0u, wrong = 0u;
            for (const auto &[address, function] : m_functions)
            {
                called += function.calls != 0u;
                tried += function.done != 0u;
                never += function.done == 0u && function.unsafe != 0u;
                wrong += function.wrong != 0u;
            }
            say("%u of the %zu functions with a twin were called, %u checked in %llu calls, %u cannot be, %u wrong",
                called, m_functions.size(), tried, static_cast<unsigned long long>(m_checks), never, wrong);
            if (m_settings.list.empty())
                return;
            if (std::FILE *file = std::fopen(m_settings.list.c_str(), "w"))
            {
                std::fputs("address calls checked unsafe wrong flags\n", file);
                for (const auto &[address, function] : m_functions)
                {
                    if (function.calls != 0u)
                        std::fprintf(file, "%x %llu %u %u %u %u\n", address, static_cast<unsigned long long>(function.calls), function.done, function.unsafe, function.wrong, function.flags);
                }
                std::fclose(file);
            }
        }

        Settings m_settings;
        std::unordered_map<uint32_t, Function> m_functions;
        std::unique_ptr<ps2_watched::Twice> m_ram;
        R5900Context m_before, m_after;
        alignas(16) uint8_t m_scratchpad[2][PS2_SCRATCHPAD_SIZE];
        alignas(16) uint8_t m_vu0[2][PS2_VU0_DATA_SIZE];
        std::string m_what;
        int64_t m_start, m_told, m_spent = 0;
        uint64_t m_checks = 0u;
    };
}
