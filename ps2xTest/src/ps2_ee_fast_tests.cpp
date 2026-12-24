#include "MiniTest.h"
#include "ps2_runtime.h"
#include "runtime/ee_fast_registry.h"
#include "runtime/ps2_memory.h"
#include "Kernel/GuestSwitch.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <random>
#include <string>
#include <vector>

#if defined(PS2X_EE_RANDOM_TWINS)
// Random guest functions (ee_twin_functions.cpp) with every address they can be entered at, and their fast twins
// (ps2xRuntime/tools/eefast.py).
struct EeTwinEntry
{
    uint32_t address;
    PS2Runtime::RecompiledFunction function;
};
extern const EeTwinEntry eeTwinEntries[];
extern const uint32_t eeTwinEntryCount;
extern const EeFastFunction *const eeFastTable;
extern const uint32_t eeFastTableCount;
extern PS2Runtime::RecompiledFunction g_ps2RecompiledFunctionTable[];
void reset_ps2_test_function_table();

namespace
{
    uint32_t g_takeOverOneIn = 0u, g_takeOvers = 0u;
    std::mt19937 g_takeOver;

    constexpr uint32_t kReturn = 0x00080000u, kDataA = 0x00200000u, kDataB = 0x00210000u, kGlobals = 0x00220000u, kStack = 0x00300000u;
    // What the functions can reach: their data, the stack, both ends of RDRAM (an access runs over the end) and the scratchpad.
    struct Region
    {
        uint32_t begin, size;
    };
    constexpr Region kRegions[] = {{0x001FF000u, 0x22000u}, {0x002FE000u, 0x3000u}, {0u, 0x40u}, {PS2_RAM_SIZE - 0x40u, 0x40u}};

    struct Machine
    {
        PS2Runtime runtime;
        std::vector<uint8_t> start;
        R5900Context initial{};

        uint8_t *ram() { return runtime.memory().getRDRAM(); }

        std::vector<uint8_t> memory()
        {
            std::vector<uint8_t> all;
            for (const Region &r : kRegions)
                all.insert(all.end(), ram() + r.begin, ram() + r.begin + r.size);
            all.insert(all.end(), runtime.memory().getScratchpad(), runtime.memory().getScratchpad() + PS2_SCRATCHPAD_SIZE);
            return all;
        }

        void restore()
        {
            const uint8_t *from = start.data();
            for (const Region &r : kRegions)
            {
                std::memcpy(ram() + r.begin, from, r.size);
                from += r.size;
            }
            std::memcpy(runtime.memory().getScratchpad(), from, PS2_SCRATCHPAD_SIZE);
        }

        void randomize(uint32_t seed)
        {
            std::mt19937 random(seed);
            const auto word = [&]() -> uint32_t
            {
                static constexpr uint32_t special[] = {0u, 0x80000000u, 1u, 0xFFFFFFFFu, 0x7F800000u, 0xFF800000u, 0x7F7FFFFFu, 0x00800000u, 0x3F800000u, 0xBF800000u, 0x7FFFFFFFu, 0x4B000000u};
                const uint32_t k = random();
                return k % 5u == 0u ? special[(k >> 8) % 12u] : k % 5u < 3u ? (random() & 0x807FFFFFu) | (100u + random() % 56u) << 23 : random();
            };
            start = memory();
            for (size_t i = 0u; i + 4u <= start.size(); i += 4u)
            {
                const uint32_t w = word();
                std::memcpy(start.data() + i, &w, 4u);
            }
            std::memset(&initial, 0, sizeof(initial));
            const auto fill = [&](void *p, size_t bytes)
            {
                for (size_t i = 0u; i < bytes; i += 4u)
                {
                    const uint32_t w = word();
                    std::memcpy(static_cast<uint8_t *>(p) + i, &w, 4u);
                }
            };
            fill(&initial.r[1], sizeof(initial.r[1]) * 31u);
            fill(initial.f, sizeof(initial.f));
            fill(&initial.f_acc, sizeof(initial.f_acc));
            fill(&initial.vu0_vf[1], sizeof(initial.vu0_vf[1]) * 31u);
            fill(&initial.vu0_acc, sizeof(initial.vu0_acc));
            fill(&initial.hi, sizeof(initial.hi));
            fill(&initial.lo, sizeof(initial.lo));
            initial.vu0_vf[0] = _mm_set_ps(1.0f, 0.0f, 0.0f, 0.0f);
            initial.fcr31 = random() & 0x00800000u;
            const auto pointer = [&](int reg, uint32_t value) { initial.r[reg] = _mm_set_epi64x(static_cast<long long>(random()), static_cast<int32_t>(value)); };
            pointer(4, kDataA + 0x800u);
            pointer(5, kDataB + 0x800u);
            pointer(28, kGlobals);
            pointer(29, kStack);
            pointer(31, kReturn);
        }

        // Runs a function to its return, the way the scheduler goes on after a change of thread: at the address left in $pc.
        bool run(R5900Context &ctx, uint32_t address)
        {
            restore();
            std::memcpy(&ctx, &initial, sizeof(ctx));
            ctx.pc = address;
            for (uint32_t steps = 0u; ctx.pc != kReturn; ++steps)
            {
                const PS2Runtime::RecompiledFunction function = ctx.pc < PS2_RAM_SIZE ? g_ps2RecompiledFunctionTable[ctx.pc >> 2] : nullptr;
                if (function == nullptr || steps > 100000u)
                    return false;
                function(ram(), &ctx, &runtime);
            }
            return true;
        }
    };

    std::string difference(const R5900Context &a, const R5900Context &b)
    {
        char text[120] = "";
        const auto compare = [&](const char *name, const void *x, const void *y, size_t bytes)
        {
            for (size_t i = 0u; i < bytes && text[0] == '\0'; i += 4u)
            {
                uint32_t left, right;
                std::memcpy(&left, static_cast<const uint8_t *>(x) + i, 4u);
                std::memcpy(&right, static_cast<const uint8_t *>(y) + i, 4u);
                if (left != right)
                    std::snprintf(text, sizeof(text), "%s+%u is %08x, the original leaves %08x", name, static_cast<unsigned>(i), right, left);
            }
        };
        compare("r", a.r, b.r, sizeof(a.r));
        compare("f", a.f, b.f, sizeof(a.f));
        compare("vf", a.vu0_vf, b.vu0_vf, sizeof(a.vu0_vf));
        compare("hi", &a.hi, &b.hi, sizeof(a.hi));
        compare("lo", &a.lo, &b.lo, sizeof(a.lo));
        compare("fpu acc", &a.f_acc, &b.f_acc, sizeof(a.f_acc));
        compare("vu0 acc", &a.vu0_acc, &b.vu0_acc, sizeof(a.vu0_acc));
        compare("fcr31", &a.fcr31, &b.fcr31, sizeof(a.fcr31));
        return text;
    }
}

bool eeTestTick()
{
    if (g_takeOverOneIn == 0u || g_takeOver() % g_takeOverOneIn != 0u)
        return false;
    ++g_takeOvers;
    ++ee_switch::t_unwindRequests; // as PS2Runtime::eeCheckpointDue
    return true;
}
#endif

void register_ps2_ee_fast_tests()
{
    MiniTest::Case("PS2EeFast", [](TestCase &tc)
    {
#if defined(PS2X_EE_RANDOM_TWINS)
        tc.Run("fast twins of random functions leave what the recompiled functions leave", [](TestCase &t)
        {
            const auto machine = std::make_unique<Machine>();
            t.IsTrue(machine->runtime.memory().initialize(), "the memory should initialize");
            reset_ps2_test_function_table();
            const auto use = [](bool twins)
            {
                for (uint32_t i = 0u; i < eeTwinEntryCount; ++i)
                    g_ps2RecompiledFunctionTable[eeTwinEntries[i].address >> 2] = eeTwinEntries[i].function;
                for (uint32_t i = 0u; twins && i < eeFastTableCount; ++i)
                {
                    g_ps2RecompiledFunctionTable[eeFastTable[i].address >> 2] = eeFastTable[i].twin;
                    eeMarkTwinStart(eeFastTable[i].address);
                }
            };
            static R5900Context original, twin;
            uint32_t runs = 0u, wrong = 0u;
            g_takeOvers = 0u;
            for (uint32_t i = 0u; i < eeFastTableCount; ++i)
            {
                for (uint32_t seed = 0u; seed < 8u; ++seed)
                {
                    machine->randomize(i * 100u + seed);
                    g_takeOverOneIn = 0u;
                    use(false);
                    const bool finished = machine->run(original, eeFastTable[i].address);
                    const std::vector<uint8_t> expected = machine->memory();
                    use(true);
                    // Undisturbed, and with the scheduler taking over at some of the calls and loops.
                    for (const uint32_t oneIn : {0u, 3u, 10u})
                    {
                        g_takeOverOneIn = oneIn;
                        g_takeOver.seed(seed);
                        std::string what = finished && machine->run(twin, eeFastTable[i].address) ? difference(original, twin) : "it does not come back";
                        if (what.empty() && machine->memory() != expected)
                            what = "the memory differs";
                        ++runs;
                        if (!what.empty() && ++wrong <= 10u)
                        {
                            char text[200];
                            std::snprintf(text, sizeof(text), "function %06x, seed %u, taken over 1 in %u: %s", eeFastTable[i].address, seed, oneIn, what.c_str());
                            t.IsTrue(false, text);
                        }
                    }
                }
            }
            g_takeOverOneIn = 0u;
            reset_ps2_test_function_table();
            t.Equals(wrong, 0u, "every run should end like the original");
            t.IsTrue(eeFastTableCount >= 80u, "the tool should manage every one of these functions");
            t.IsTrue(runs != 0u && g_takeOvers > 200u, "the scheduler should have taken over many times");
        });
#endif
    });
}
