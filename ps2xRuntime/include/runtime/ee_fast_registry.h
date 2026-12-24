#ifndef PS2_EE_FAST_REGISTRY_H
#define PS2_EE_FAST_REGISTRY_H

#include "ps2_runtime.h"

#include <cstdint>
#include <vector>

// Fast twins of recompiled functions (tools/eefast.py): the same guest function with its registers in local variables. The
// original stays in the program, because a twin hands over to it when it cannot go on, and the scheduler resumes there.
struct EeFastFunction
{
    uint32_t address;
    PS2Runtime::RecompiledFunction original, twin;
    bool cut = false; // the original is only the first piece of the function; the recompiler did not know where it ends
};

// Called by the generated sources while the program starts; PS2Runtime::run() puts the twins in the function table.
// `plain`: functions without a twin that have nothing of the host in them (see ps2_ee_check.h).
void eeRegisterFastFunctions(const EeFastFunction *functions, uint32_t count, const uint32_t *plain = nullptr, uint32_t plainCount = 0u);

// Whether a function with a twin begins at an address: one bit for each word of the guest's code. A jump through a register may
// lead there, or to a label inside of the function it is in.
inline std::vector<uint64_t> g_eeTwinStarts;
inline void eeMarkTwinStart(uint32_t address)
{
    const size_t word = address >> 2;
    if (g_eeTwinStarts.size() <= word >> 6)
        g_eeTwinStarts.resize((word >> 6) + 1u);
    g_eeTwinStarts[word >> 6] |= uint64_t{1u} << (word & 63u);
}
inline bool eeTwinBeginsAt(uint32_t address)
{
    const size_t word = address >> 2;
    return (address & 3u) == 0u && (word >> 6) < g_eeTwinStarts.size() && (g_eeTwinStarts[word >> 6] >> (word & 63u) & 1u) != 0u;
}

// Nothing in a function without loops, kernel calls or unknown calls lets another thread go on, so a twin that calls the twin of
// one does not look whether it came back. When its original has to do the work after all (its stack is not in RDRAM, say), the
// clocks and the interrupts they bring wait until it is over.
namespace ee_hold
{
    // Only the thread of the EE uses these.
    inline uint32_t g_depth = 0u;
    inline uint64_t g_cycles = 0u; // what the clocks are owed

    // A function that ends by jumping to another one leaves, whatever happens to that one, at the address its own caller waits
    // for. When the other one did not come back (a kernel call that switched threads, for instance) this says so, and whoever
    // called the first one takes it down and leaves as well.
    inline bool g_left = false;

    struct Scope
    {
        Scope() { ++g_depth; }
        ~Scope() { --g_depth; }
        Scope(const Scope &) = delete;
        Scope &operator=(const Scope &) = delete;
    };
}

inline bool eeTailLeft()
{
    const bool left = ee_hold::g_left;
    ee_hold::g_left = false;
    return left;
}

inline void eeRunUninterrupted(PS2Runtime::RecompiledFunction original, uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    const ee_hold::Scope hold;
    original(rdram, ctx, runtime);
}

#endif // PS2_EE_FAST_REGISTRY_H
