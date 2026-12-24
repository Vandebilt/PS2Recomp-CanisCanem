#ifndef PS2_VU1_DETAIL_H
#define PS2_VU1_DETAIL_H

#include "runtime/ps2_vu1.h"

#include <cfloat>
#include <cstdint>
#include <cstring>

#if defined(__SSE2__) || defined(_M_X64) || defined(_M_AMD64) || (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
#include <emmintrin.h>
#define PS2X_VU1_HAS_SSE2 1
// Every x86-64 PC of this century has SSE4.1 (MSVC lets its intrinsics be used without a /arch switch).
#if defined(__SSE4_1__) || defined(_M_X64) || defined(_M_AMD64)
#include <smmintrin.h>
#define PS2X_VU1_HAS_SSE41 1
#endif
#endif

#if defined(_MSC_VER)
#define PS2X_VU1_FORCEINLINE __forceinline
#else
#define PS2X_VU1_FORCEINLINE inline __attribute__((always_inline))
#endif

// The microprograms translated ahead of time (ps2_vu1_program.h) are SSE4.1 code.
#if defined(PS2X_VU1_HAS_SSE2) && (defined(_MSC_VER) || defined(__SSE4_1__))
#define PS2X_VU1_TRANSLATED 1
#endif

// The vectorised FMAC path classifies results in double precision. That only reproduces the
// reference evaluation where `long double` is a plain double (MSVC); elsewhere the scalar path runs.
#if defined(PS2X_VU1_HAS_SSE2) && (LDBL_MANT_DIG == DBL_MANT_DIG)
#define PS2X_VU1_FAST_FMAC 1
#endif

// Operand normalisation of the VU: a zero exponent flushes to a signed zero and an all-ones exponent clamps
// to the signed largest finite value. VU1Interpreter::normalizeOperand() is this function.
static PS2X_VU1_FORCEINLINE float vuNormalizeScalar(float value)
{
    uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    const uint32_t exponent = (bits >> 23) & 0xFFu;
    if (exponent == 0u)
        bits &= 0x80000000u;
    else if (exponent == 0xFFu)
        bits = (bits & 0x80000000u) | 0x7F7FFFFFu;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

#ifdef PS2X_VU1_HAS_SSE2
// Four-lane equivalent of VU1Interpreter::normalizeOperand(): a zero exponent flushes to a signed
// zero and an all-ones exponent clamps to the signed largest finite value.
static PS2X_VU1_FORCEINLINE __m128 vuNormalizeFour(__m128 value)
{
    // The magnitude (sign cleared) is a non-negative int32, so signed compares order it like the float:
    // below 0x00800000 the exponent is zero, above 0x7F7FFFFF it is all ones.
    const __m128i bits = _mm_castps_si128(value);
    const __m128i magnitude = _mm_and_si128(bits, _mm_set1_epi32(0x7FFFFFFF));
    const __m128i isZero = _mm_cmpgt_epi32(_mm_set1_epi32(0x00800000), magnitude);
#ifdef PS2X_VU1_HAS_SSE41
    // An unsigned minimum clamps the all-ones exponents in one step.
    __m128i normalized = _mm_andnot_si128(isZero, _mm_min_epu32(magnitude, _mm_set1_epi32(0x7F7FFFFF)));
    normalized = _mm_or_si128(normalized, _mm_and_si128(bits, _mm_set1_epi32(static_cast<int>(0x80000000u))));
    return _mm_castsi128_ps(normalized);
#else
    const __m128i isMax = _mm_cmpgt_epi32(magnitude, _mm_set1_epi32(0x7F7FFFFF));
    __m128i normalized = _mm_or_si128(_mm_andnot_si128(isMax, magnitude), _mm_and_si128(isMax, _mm_set1_epi32(0x7F7FFFFF)));
    normalized = _mm_andnot_si128(isZero, normalized);
    normalized = _mm_or_si128(normalized, _mm_and_si128(bits, _mm_set1_epi32(static_cast<int>(0x80000000u))));
    return _mm_castsi128_ps(normalized);
#endif
}
#endif

// DEST nibble -> word mask (bit 3 selects word 0 = x ... bit 0 selects word 3 = w), all ones in the
// selected words.
struct VuDestMasks
{
    uint32_t words[16][4];
};

constexpr VuDestMasks makeVuDestMasks()
{
    VuDestMasks table{};
    for (uint32_t dest = 0; dest < 16u; ++dest)
        for (uint32_t word = 0; word < 4u; ++word)
            table.words[dest][word] = ((dest >> (3u - word)) & 1u) != 0u ? 0xFFFFFFFFu : 0u;
    return table;
}

alignas(16) static constexpr VuDestMasks kVuDestMasks = makeVuDestMasks();

// Copies the words of the 16 bytes at `src` selected by the DEST nibble over the 16 bytes at `dst`
// (a masked quadword write); `dst` and `src` may not overlap partially.
static PS2X_VU1_FORCEINLINE void vuStoreMasked(void *dst, const void *src, uint8_t dest)
{
#ifdef PS2X_VU1_HAS_SSE2
    const __m128i mask = _mm_load_si128(reinterpret_cast<const __m128i *>(kVuDestMasks.words[dest & 0xFu]));
    const __m128i old = _mm_loadu_si128(static_cast<const __m128i *>(dst));
    const __m128i value = _mm_loadu_si128(static_cast<const __m128i *>(src));
    _mm_storeu_si128(static_cast<__m128i *>(dst),
                     _mm_or_si128(_mm_andnot_si128(mask, old), _mm_and_si128(mask, value)));
#else
    uint32_t words[4];
    std::memcpy(words, src, sizeof(words));
    uint8_t *out = static_cast<uint8_t *>(dst);
    for (uint32_t word = 0; word < 4u; ++word)
    {
        if (((dest >> (3u - word)) & 1u) != 0u)
            std::memcpy(out + word * 4u, &words[word], 4u);
    }
#endif
}

#ifdef PS2X_VU1_HAS_SSE2
// Register form of vuStoreMasked: the words of `value` selected by the DEST nibble replace those of the
// 16 bytes at `dst`.
static PS2X_VU1_FORCEINLINE void vuStoreMaskedReg(void *dst, __m128 value, uint8_t dest)
{
    const __m128i mask = _mm_load_si128(reinterpret_cast<const __m128i *>(kVuDestMasks.words[dest & 0xFu]));
    const __m128i old = _mm_loadu_si128(static_cast<const __m128i *>(dst));
    _mm_storeu_si128(static_cast<__m128i *>(dst),
                     _mm_or_si128(_mm_andnot_si128(mask, old), _mm_and_si128(mask, _mm_castps_si128(value))));
}

// vuStoreMaskedReg for a DEST nibble known at compile time: nothing, a plain store, or one blend.
template <uint8_t Dest>
static PS2X_VU1_FORCEINLINE void vuStoreMaskedConst(void *dst, __m128 value)
{
    constexpr uint8_t dest = Dest & 0xFu;
    if constexpr (dest == 0u)
    {
        static_cast<void>(dst);
        static_cast<void>(value);
    }
    else if constexpr (dest == 0xFu)
    {
        _mm_storeu_ps(static_cast<float *>(dst), value);
    }
#ifdef PS2X_VU1_HAS_SSE41
    else
    {
        // DEST bit 3 selects word 0 (x), which is bit 0 of the blend immediate.
        constexpr int select = ((dest >> 3) & 1) | (((dest >> 2) & 1) << 1) | (((dest >> 1) & 1) << 2) | ((dest & 1) << 3);
        float *target = static_cast<float *>(dst);
        _mm_storeu_ps(target, _mm_blend_ps(_mm_loadu_ps(target), value, select));
    }
#else
    else
    {
        vuStoreMaskedReg(dst, value, dest);
    }
#endif
}
#endif

// Instruction field extraction helpers
static constexpr uint8_t DEST(uint32_t i) { return (uint8_t)((i >> 21) & 0xF); }
static constexpr uint8_t FT(uint32_t i) { return (uint8_t)((i >> 16) & 0x1F); }
static constexpr uint8_t FS(uint32_t i) { return (uint8_t)((i >> 11) & 0x1F); }
static constexpr uint8_t FD(uint32_t i) { return (uint8_t)((i >> 6) & 0x1F); }
static constexpr uint8_t BC(uint32_t i) { return (uint8_t)(i & 0x3); }

// Lower instruction field helpers
static constexpr uint8_t LIT(uint32_t i) { return (uint8_t)((i >> 16) & 0x1F); }
static constexpr uint8_t LIS(uint32_t i) { return (uint8_t)((i >> 11) & 0x1F); }
static constexpr uint8_t LID(uint32_t i) { return (uint8_t)((i >> 6) & 0x1F); }
static constexpr uint8_t VIT(uint32_t i) { return (uint8_t)((i >> 16) & 0xF); }
static constexpr uint8_t VIS(uint32_t i) { return (uint8_t)((i >> 11) & 0xF); }
static constexpr uint8_t VID(uint32_t i) { return (uint8_t)((i >> 6) & 0xF); }
static constexpr int16_t IMM11(uint32_t i) { return (int16_t)(int32_t)((int32_t)(i << 21) >> 21); }
static constexpr int16_t IMM15(uint32_t i)
{
    uint32_t lo11 = i & 0x7FF;
    uint32_t hi4 = (i >> 21) & 0xF;
    uint32_t raw = (hi4 << 11) | lo11;
    return (int16_t)(int32_t)((int32_t)(raw << 17) >> 17);
}

// Small interpreter helpers defined here (not in ps2_vu1_core.cpp) so that every translation unit that
// executes instructions can inline them.
inline float VU1Interpreter::normalizeOperand(float value) const
{
    return vuNormalizeScalar(value);
}

inline float VU1Interpreter::broadcast(const float *vf, uint8_t bc)
{
    return normalizeOperand(vf[bc & 3u]);
}

inline uint32_t VU1Interpreter::microAddressMask() const
{
    return m_unit == Unit::VU1 ? 0x3FFFu : 0x0FFFu;
}

inline int32_t VU1Interpreter::readBranchVi(uint8_t reg) const
{
    if (reg == 0u)
        return 0;
    if (m_viBranchBackupValid &&
        m_viBranchBackupReg == reg)
    {
        return m_viBranchBackupValue;
    }
    return m_state.vi[reg];
}

inline void VU1Interpreter::recordViWriteForBranch(uint8_t reg, int32_t oldValue)
{
    if (reg == 0u)
        return;
    m_viBranchBackupValue = oldValue;
    m_viBranchBackupReg = reg;
    m_viBranchBackupValid = true;
}

inline void VU1Interpreter::applyDest(float *dst, const float *result, uint8_t dest)
{
    vuStoreMasked(dst, result, dest);
}

inline void VU1Interpreter::applyDestAcc(const float *result, uint8_t dest)
{
    applyDest(m_state.acc, result, dest);
}

// ---- Pair scheduler pieces defined here (not in ps2_vu1_core.cpp) so that generated programs can inline them.

// Appends a flag event that issues now and becomes visible kFmacLatency cycles later; the caller fills in
// the effect. A full ring is first drained of the events that already became visible.
PS2X_VU1_FORCEINLINE VU1Interpreter::FlagEvent &VU1Interpreter::newFlagEvent()
{
    if (m_flagTail - m_flagHead >= kFlagRingSize)
        syncFlags(m_cycle);
    FlagEvent &event = m_flagRing[m_flagTail & (kFlagRingSize - 1u)];
    ++m_flagTail;
    event.readyCycle = m_cycle + kFmacLatency;
    return event;
}

// Queues the MAC/status flag update of an FMAC operation (four-cycle FMAC timeline).
PS2X_VU1_FORCEINLINE void VU1Interpreter::pushFmacFlags(uint8_t dest, uint32_t mac, uint32_t status, uint32_t extraSticky)
{
    if (dest == 0u)
        return;

    FlagEvent &event = newFlagEvent();
    event.mac = mac;
    event.status = status;
    event.extraSticky = static_cast<uint8_t>(extraSticky);
    event.writesMac = true;
    event.writesStatus = true;
    event.writesSticky = false;
    event.writesClip = false;
}

PS2X_VU1_FORCEINLINE void VU1Interpreter::afterCycleAdvance()
{
    // Pipeline results become visible at the cycle boundary before PATH1 consumes its next qword from
    // VU memory. Most cycles have nothing due, which one comparison establishes.
    if (m_cycle >= m_nextEvent)
        commitReadyPipelines();
    if (m_xgkick.active)
        progressXgkick();
}

// Advances past the cycle in which a pair issued, recording the register writes that pair started.
PS2X_VU1_FORCEINLINE void VU1Interpreter::advancePairCycle(const std::array<uint64_t, 3> &issuedWrites)
{
    m_writeSlots[m_cycle & 3u] = issuedWrites;
    ++m_cycle;
    afterCycleAdvance();
}

// True when a register the pair reads has a write in flight. Forced inline: left to the heuristic, the compiler called it
// out of line from most pairs of the generated programs (10 % of the replay), where the read masks are constants.
PS2X_VU1_FORCEINLINE bool VU1Interpreter::registersBlock(const DecodedInstructionPair &decoded) const
{
    const uint32_t cycle = static_cast<uint32_t>(m_cycle);
    const std::array<uint64_t, 3> &issuedLast = m_writeSlots[(cycle - 1u) & 3u];
    const std::array<uint64_t, 3> &issuedTwoAgo = m_writeSlots[(cycle - 2u) & 3u];
    const std::array<uint64_t, 3> &issuedThreeAgo = m_writeSlots[(cycle - 3u) & 3u];
    return ((decoded.readLanes[0] & (issuedLast[0] | issuedTwoAgo[0] | issuedThreeAgo[0])) |
            (decoded.readLanes[1] & (issuedLast[1] | issuedTwoAgo[1] | issuedThreeAgo[1])) |
            (decoded.readLanes[2] & (issuedLast[2] | issuedTwoAgo[2] | issuedThreeAgo[2]))) != 0u;
}

inline void VU1Interpreter::noteRegisterWriteVisibleAt(uint64_t cycle)
{
    if (cycle > m_registerWriteHorizon)
        m_registerWriteHorizon = cycle;
}

#endif
