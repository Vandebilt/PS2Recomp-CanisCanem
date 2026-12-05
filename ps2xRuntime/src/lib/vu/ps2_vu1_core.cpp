#include "runtime/ps2_vu1.h"
#include "runtime/gs/ps2_gif_arbiter.h"
#include "runtime/gs/gs_frontend.h"
#include "runtime/ps2_memory.h"
#include "ps2_vu1_detail.h"

#include <algorithm>
#include <cfenv>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <limits>
#include <ps2_log.h>

#if defined(_MSC_VER)
#include <intrin.h>
#endif

namespace
{
    constexpr uint8_t laneForComponent(uint32_t component)
    {
        return static_cast<uint8_t>(1u << (3u - component));
    }

    // Index of the lowest set bit; `value` must be non-zero.
    inline uint32_t lowestSetBit(uint32_t value)
    {
#if defined(_MSC_VER)
        unsigned long index = 0;
        _BitScanForward(&index, value);
        return static_cast<uint32_t>(index);
#else
        return static_cast<uint32_t>(__builtin_ctz(value));
#endif
    }

    // Index of the first free slot of a pipeline with `slotCount` entries, or -1 when it is full.
    inline int firstFreeSlot(uint32_t validMask, uint32_t slotCount)
    {
        const uint32_t freeMask = ~validMask & ((1u << slotCount) - 1u);
        return freeMask != 0u ? static_cast<int>(lowestSetBit(freeMask)) : -1;
    }
}

void VU1Interpreter::addVfRead(InstructionUsage &usage, uint8_t reg, uint8_t lanes)
{
    if (lanes == 0u)
        return;
    for (uint32_t index = 0; index < usage.vfReadCount; ++index)
    {
        if (usage.vfRead[index].reg == reg)
        {
            usage.vfRead[index].lanes |= lanes;
            return;
        }
    }
    if (usage.vfReadCount < usage.vfRead.size())
        usage.vfRead[usage.vfReadCount++] = {reg, lanes};
}

void VU1Interpreter::addVfWrite(InstructionUsage &usage, uint8_t reg, uint8_t lanes)
{
    if (reg == 0u || lanes == 0u)
        return;
    if (usage.vfWrite.reg == 0u)
        usage.vfWrite = {reg, lanes};
    else if (usage.vfWrite.reg == reg)
        usage.vfWrite.lanes |= lanes;
}

uint8_t VU1Interpreter::vfReadLanes(const InstructionUsage &usage, uint8_t reg)
{
    for (uint32_t index = 0; index < usage.vfReadCount; ++index)
    {
        if (usage.vfRead[index].reg == reg)
            return usage.vfRead[index].lanes;
    }
    return 0u;
}

VU1Interpreter::VU1Interpreter(Unit unit)
    : m_unit(unit)
{
    reset();
}

void VU1Interpreter::resetScheduler()
{
    m_flagHead = 0u;
    m_flagTail = 0u;
    m_nextEvent = ~0ull;
    m_fdiv = {};
    m_efu = {};
    m_vfWritePipeline = {};
    m_viWritePipeline = {};
    m_accWritePipeline = {};
    m_vfWriteValidMask = 0u;
    m_viWriteValidMask = 0u;
    m_accWriteValidMask = 0u;
    m_efuValidMask = 0u;
    m_calendar = {};
    m_registerWriteHorizon = 0;
    resetXgkick();
    m_writeSlots = {};
    m_vfLatestWrite = {};
    m_viLatestWrite = {};
    m_accLatestWrite = {};
    m_nextWriteSequence = 0;
    m_efuResourceReady = 0;
    m_workingClip = m_state.clip;
    m_viBranchBackupValue = 0;
    m_viBranchBackupReg = 0;
    m_viBranchBackupValid = false;
    m_stopRequested = false;
    m_pendingHaltD = false;
    m_pendingHaltT = false;
}

// Returns the XGKICK transfer to its idle state. The 64 KB packet buffer is deliberately left alone:
// only the bytes already copied for the active transfer are ever read, so clearing it on every
// MSCAL/XGKICK was pure memset traffic.
void VU1Interpreter::resetXgkick()
{
    m_xgkick.sourceAddress = 0u;
    m_xgkick.totalBytes = 0u;
    m_xgkick.copiedBytes = 0u;
    m_xgkick.currentTagEnd = 0u;
    m_xgkick.cycleCredit = 0u;
    m_xgkick.issueCycle = 0u;
    m_xgkick.active = false;
    m_xgkick.currentTagEop = false;
}

// Bucket in which an entry becoming visible at `readyCycle` is registered. Entries are committed at
// the first cycle boundary at or after their ready cycle, so a zero-latency write is committed one
// boundary after it was queued, exactly as the in-flight scan this calendar replaced did.
VU1Interpreter::CalendarBucket &VU1Interpreter::calendarBucket(uint64_t readyCycle)
{
    const uint64_t earliest = m_cycle + 1u;
    const uint64_t visible = readyCycle > earliest ? readyCycle : earliest;
    noteEventAt(visible);
    return m_calendar[static_cast<uint32_t>(visible & (kCalendarSize - 1u))];
}

// Registers that something in the write pipelines becomes visible at `cycle` (see m_nextEvent).
void VU1Interpreter::noteEventAt(uint64_t cycle)
{
    if (cycle < m_nextEvent)
        m_nextEvent = cycle;
}

// Recomputes m_nextEvent from the entries that are still in flight; called after a commit, which is the
// only time entries leave the pipelines.
void VU1Interpreter::recomputeNextEvent()
{
    uint64_t next = ~0ull;
    if (m_fdiv.valid && m_fdiv.readyCycle < next)
        next = m_fdiv.readyCycle;
    for (uint32_t mask = m_efuValidMask; mask != 0u; mask &= mask - 1u)
        next = std::min(next, m_efu[lowestSetBit(mask)].readyCycle);
    for (uint32_t mask = m_vfWriteValidMask; mask != 0u; mask &= mask - 1u)
        next = std::min(next, m_vfWritePipeline[lowestSetBit(mask)].readyCycle);
    for (uint32_t mask = m_viWriteValidMask; mask != 0u; mask &= mask - 1u)
        next = std::min(next, m_viWritePipeline[lowestSetBit(mask)].readyCycle);
    for (uint32_t mask = m_accWriteValidMask; mask != 0u; mask &= mask - 1u)
        next = std::min(next, m_accWritePipeline[lowestSetBit(mask)].readyCycle);
    m_nextEvent = next;
}

void VU1Interpreter::reset()
{
    std::memset(&m_state, 0, sizeof(m_state));
    m_state.vf[0][3] = 1.0f;
    m_state.q = 1.0f;
    m_state.r = 0x3F800000u;
    m_cycle = 0;
    resetScheduler();
}

float VU1Interpreter::normalizeResult(float value, uint32_t &laneFlags) const
{
    uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    const uint32_t sign = bits & 0x80000000u;
    const uint32_t magnitude = bits & 0x7FFFFFFFu;
    const uint32_t exponent = (bits >> 23) & 0xFFu;

    laneFlags = sign != 0u ? 0x2u : 0u;
    if (magnitude == 0u)
    {
        laneFlags |= 0x1u;
    }
    else if (exponent == 0u)
    {
        laneFlags |= 0x5u;
        bits = sign;
    }
    else if (exponent == 0xFFu)
    {
        laneFlags |= 0x8u;
        bits = sign | 0x7F7FFFFFu;
    }

    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

uint8_t VU1Interpreter::normalizeFmacExactResult(float &value,
                                                  long double exactResult) const
{
    const bool negative = std::signbit(exactResult);
    const long double magnitude = std::fabs(exactResult);
    const long double maximum = static_cast<long double>(std::numeric_limits<float>::max());
    const long double minimum = static_cast<long double>(std::numeric_limits<float>::min());
    uint8_t flags = negative ? 0x2u : 0u;

    uint32_t bits = negative ? 0x80000000u : 0u;
    if (magnitude == 0.0L)
    {
        flags |= 0x1u;
        std::memcpy(&value, &bits, sizeof(value));
    }
    else if (magnitude > maximum)
    {
        flags |= 0x8u;
        bits |= 0x7F7FFFFFu;
        std::memcpy(&value, &bits, sizeof(value));
    }
    else if (magnitude < minimum)
    {
        flags |= 0x5u;
        std::memcpy(&value, &bits, sizeof(value));
    }

    return flags;
}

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

void VU1Interpreter::applyFlagEvent(const FlagEvent &event)
{
    if (event.writesMac)
        m_state.mac = event.mac;
    if (event.writesStatus)
    {
        const uint32_t current = event.status & 0xFu;
        m_state.status = (m_state.status & 0xFF0u) | current | ((current | event.extraSticky) << 6);
    }
    if (event.writesSticky)
        m_state.status = (m_state.status & 0x03Fu) | (event.status & 0xFC0u);
    if (event.writesClip)
        m_state.clip = event.clip;
}

// Applies, in issue order, every flag event that is visible at `cycle`.
void VU1Interpreter::syncFlags(uint64_t cycle)
{
    while (m_flagHead != m_flagTail)
    {
        const FlagEvent &event = m_flagRing[m_flagHead & (kFlagRingSize - 1u)];
        if (event.readyCycle > cycle)
            break;
        applyFlagEvent(event);
        ++m_flagHead;
    }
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

void VU1Interpreter::updateFmacFlags(const uint8_t laneFlags[4], uint8_t dest,
                                     uint32_t extraSticky)
{
    if (dest == 0u)
        return;

    // Lane flags are Z=1, S=2, U=4, O=8. MAC holds one nibble per flag kind (Z, S, U, O from the
    // lowest nibble up) with a bit per lane inside it, so each enabled lane contributes its flag bits
    // shifted into the matching nibble. The multiplications keep this free of data-dependent branches.
    uint32_t mac = 0u;
    uint32_t status = 0u;
    for (uint32_t component = 0; component < 4u; ++component)
    {
        const uint32_t lane = 1u << (3u - component);
        const uint32_t flags = static_cast<uint32_t>(laneFlags[component]) & (0u - ((dest >> (3u - component)) & 1u));
        mac |= (flags & 0x1u) * lane;
        mac |= ((flags >> 1) & 0x1u) * (lane << 4);
        mac |= ((flags >> 2) & 0x1u) * (lane << 8);
        mac |= ((flags >> 3) & 0x1u) * (lane << 12);
        status |= flags;
    }
    pushFmacFlags(dest, mac, status, extraSticky);
}

// Finishes an FMAC instruction. `result` holds the float result computed with the VU rounding
// mode, `exact` the same operation evaluated in extended precision (used to classify zero,
// overflow, underflow and sign), and `product` the product term of MADD/MSUB-style operations
// (its Z/S/U/O conditions accumulate into the sticky flags). Only lanes enabled in `dest` are
// classified, flagged and written; `dst == nullptr` selects ACC.
void VU1Interpreter::finishFmac(float *dst, float result[4], const long double exact[4],
                                const long double product[4], uint8_t dest, bool productSum)
{
    uint8_t laneFlags[4] = {0u, 0u, 0u, 0u};
    uint32_t extraSticky = 0u;
    for (uint32_t component = 0; component < 4u; ++component)
    {
        if ((dest & laneForComponent(component)) == 0u)
            continue;

        laneFlags[component] = normalizeFmacExactResult(result[component], exact[component]);
        if (productSum)
        {
            float scratch = 0.0f;
            extraSticky |= normalizeFmacExactResult(scratch, product[component]) & 0xFu;
        }
    }
    updateFmacFlags(laneFlags, dest, extraSticky);
    applyDest(dst != nullptr ? dst : m_state.acc, result, dest);
}

#if defined(PS2X_VU1_FAST_FMAC)
namespace
{
    // Bit c of the result is set when lane c of (lo = lanes 0-1, hi = lanes 2-3) holds a magnitude
    // inside [FLT_MIN, FLT_MAX], i.e. neither a zero, an underflow nor an overflow condition.
    inline uint32_t vuInRangeMask(__m128d lo, __m128d hi)
    {
        const __m128d absMask = _mm_castsi128_pd(_mm_set1_epi64x(0x7FFFFFFFFFFFFFFFll));
        const __m128d minValue = _mm_set1_pd(static_cast<double>(FLT_MIN));
        const __m128d maxValue = _mm_set1_pd(static_cast<double>(FLT_MAX));
        const __m128d absLo = _mm_and_pd(lo, absMask);
        const __m128d absHi = _mm_and_pd(hi, absMask);
        const __m128d okLo = _mm_and_pd(_mm_cmpge_pd(absLo, minValue), _mm_cmple_pd(absLo, maxValue));
        const __m128d okHi = _mm_and_pd(_mm_cmpge_pd(absHi, minValue), _mm_cmple_pd(absHi, maxValue));
        return static_cast<uint32_t>(_mm_movemask_pd(okLo)) | (static_cast<uint32_t>(_mm_movemask_pd(okHi)) << 2);
    }

    // Bit c of the result is the sign of lane c.
    inline uint32_t vuSignMask(__m128d lo, __m128d hi)
    {
        return static_cast<uint32_t>(_mm_movemask_pd(lo)) | (static_cast<uint32_t>(_mm_movemask_pd(hi)) << 2);
    }

    // The DEST nibble puts x in bit 3 and w in bit 0; the lane masks above put component 0 in bit 0.
    // The mapping is a 4-bit reversal, so one table serves both directions.
    constexpr uint8_t kReverseNibble[16] = {0x0, 0x8, 0x4, 0xC, 0x2, 0xA, 0x6, 0xE,
                                            0x1, 0x9, 0x5, 0xD, 0x3, 0xB, 0x7, 0xF};
}
#endif

#if defined(PS2X_VU1_FAST_FMAC)
namespace
{
    // |x| as integer bits, for the range tests below.
    inline __m128i vuAbsBits(__m128 value)
    {
        return _mm_and_si128(_mm_castps_si128(value), _mm_set1_epi32(0x7FFFFFFF));
    }

    // Lanes holding a normal float below FLT_MAX: FLT_MIN <= |x| < FLT_MAX.
    inline __m128i vuNormalFloatMask(__m128i absBits)
    {
        return _mm_and_si128(_mm_cmpgt_epi32(absBits, _mm_set1_epi32(0x007FFFFF)),
                             _mm_cmplt_epi32(absBits, _mm_set1_epi32(0x7F7FFFFF)));
    }

    inline uint32_t vuLaneBits(__m128i mask)
    {
        return static_cast<uint32_t>(_mm_movemask_ps(_mm_castsi128_ps(mask)));
    }

    struct FmacEntry
    {
        uint8_t op;
        uint8_t src;
    };
    constexpr uint8_t kFmacNone = 0xFFu;
    constexpr uint8_t kFmacSourceQ = 4u;      // VU1Interpreter::kFmacSrcQ
    constexpr uint8_t kFmacSourceI = 5u;      // VU1Interpreter::kFmacSrcI
    constexpr uint8_t kFmacSourceVector = 6u; // VU1Interpreter::kFmacSrcVector

    // FMAC operation selected by the opcode (direct group) or the special selector (the *A forms use the same
    // numbers as the plain ones): FmacOp numbers are Add 0, Sub 1, Mul 2, Madd 3, Msub 4.
    constexpr std::array<FmacEntry, 0x2E> makeFmacTable()
    {
        std::array<FmacEntry, 0x2E> table{};
        for (auto &entry : table)
            entry = {kFmacNone, 0u};
        for (uint8_t bc = 0; bc < 4u; ++bc)
        {
            table[0x00u + bc] = {0u, bc};
            table[0x04u + bc] = {1u, bc};
            table[0x08u + bc] = {3u, bc};
            table[0x0Cu + bc] = {4u, bc};
            table[0x18u + bc] = {2u, bc};
        }
        table[0x1C] = {2u, kFmacSourceQ};
        table[0x1E] = {2u, kFmacSourceI};
        table[0x20] = {0u, kFmacSourceQ};
        table[0x21] = {3u, kFmacSourceQ};
        table[0x22] = {0u, kFmacSourceI};
        table[0x23] = {3u, kFmacSourceI};
        table[0x24] = {1u, kFmacSourceQ};
        table[0x25] = {4u, kFmacSourceQ};
        table[0x26] = {1u, kFmacSourceI};
        table[0x27] = {4u, kFmacSourceI};
        table[0x28] = {0u, kFmacSourceVector};
        table[0x29] = {3u, kFmacSourceVector};
        table[0x2A] = {2u, kFmacSourceVector};
        table[0x2C] = {1u, kFmacSourceVector};
        table[0x2D] = {4u, kFmacSourceVector};
        return table;
    }
    constexpr std::array<FmacEntry, 0x2E> kFmacTable = makeFmacTable();
}

// Float-domain FMAC execution.
//
// The reference evaluation classifies every enabled lane from an "exact" double-precision value E: a zero, an
// underflow (|E| < FLT_MIN) or an overflow (|E| > FLT_MAX) sets Z/U/O flags and rewrites the lane, anything
// else keeps the float result r and only sets S for a negative lane. Operands are normalised (no denormals, no
// Inf/NaN) and the run truncates, so for ADD/SUB/MUL r = RTZ(E) and the class can be read off r:
//  - r normal (FLT_MIN <= |r| < FLT_MAX): E lies in [|r|, |r| + ulp) and is in range too, with the sign of r.
//  - r zero: E is zero for ADD/SUB (a nonzero sum of two floats is a multiple of 2^-149 and cannot truncate to
//    zero) and for MUL when an operand is zero (otherwise the product underflowed).
//  - anything else (denormal, FLT_MAX, ...) takes the exact path.
// MADD/MSUB evaluate acc +- RTZ(vs * b), which differs from E = acc +- exact(vs * b) by less than 2^-23 of the
// float product P. The lane is accepted when P is a normal float (or exactly zero because an operand is) and
// the result is at least 2 FLT_MIN, below 2^127 and not more than 2^20 times smaller than P: E then has the
// class and sign of r. A zero product leaves the result equal to ACC, which is zero or normal. The Z and S
// conditions of the product feed the sticky status bits.
// The function either handles the whole operation or returns false before changing anything.
struct VU1FmacOps
{
    using FmacOp = VU1Interpreter::FmacOp;

    static PS2X_VU1_FORCEINLINE bool fast(VU1Interpreter &vu, FmacOp op, float *dst, __m128 vsv, __m128 bv,
                                          const float *accRaw, uint8_t dest)
    {
        if (!vu.m_floatFmacOk)
            return false;

        const bool accumulate = op == FmacOp::Madd || op == FmacOp::Msub;
        const __m128 zero = _mm_setzero_ps();
        __m128 accv = zero;
        __m128 product = zero;
        __m128 res;
        switch (op)
        {
        case FmacOp::Add:
            res = _mm_add_ps(vsv, bv);
            break;
        case FmacOp::Sub:
            res = _mm_sub_ps(vsv, bv);
            break;
        case FmacOp::Mul:
            res = _mm_mul_ps(vsv, bv);
            break;
        case FmacOp::Madd:
            accv = vuNormalizeFour(_mm_loadu_ps(accRaw));
            product = _mm_mul_ps(vsv, bv);
            res = _mm_add_ps(accv, product);
            break;
        default:
            accv = vuNormalizeFour(_mm_loadu_ps(accRaw));
            product = _mm_mul_ps(vsv, bv);
            res = _mm_sub_ps(accv, product);
            break;
        }

        const uint32_t enabled = kReverseNibble[dest & 0xFu];
        const __m128i absR = vuAbsBits(res);
        __m128i laneOk;
        __m128i zeroLane;
        __m128i prodZero = _mm_setzero_si128();
        if (!accumulate)
        {
            __m128i resultZero = _mm_cmpeq_epi32(absR, _mm_setzero_si128());
            if (op == FmacOp::Mul)
            {
                // A zero product of nonzero operands is an underflow, not a zero.
                resultZero = _mm_and_si128(resultZero, _mm_castps_si128(_mm_or_ps(_mm_cmpeq_ps(vsv, zero), _mm_cmpeq_ps(bv, zero))));
            }
            zeroLane = resultZero;
            laneOk = _mm_or_si128(vuNormalFloatMask(absR), resultZero);
        }
        else
        {
            prodZero = _mm_castps_si128(_mm_or_ps(_mm_cmpeq_ps(vsv, zero), _mm_cmpeq_ps(bv, zero)));
            const __m128i accZero = _mm_castps_si128(_mm_cmpeq_ps(accv, zero));
            const __m128i absP = vuAbsBits(product);
            const __m128i margin = _mm_and_si128(_mm_cmpgt_epi32(absR, _mm_set1_epi32(0x00FFFFFF)),
                                                 _mm_cmplt_epi32(absR, _mm_set1_epi32(0x7F000000)));
            const __m128i shallow = _mm_cmpgt_epi32(_mm_add_epi32(_mm_srli_epi32(absR, 23), _mm_set1_epi32(21)),
                                                    _mm_srli_epi32(absP, 23));
            const __m128i viaProduct = _mm_and_si128(_mm_and_si128(vuNormalFloatMask(absP), margin), shallow);
            zeroLane = _mm_and_si128(prodZero, accZero);
            laneOk = _mm_or_si128(_mm_or_si128(viaProduct, _mm_andnot_si128(accZero, prodZero)), zeroLane);
        }
        if ((vuLaneBits(laneOk) & enabled) != enabled)
            return false;

        const uint32_t negative = static_cast<uint32_t>(_mm_movemask_ps(res)) & enabled;
        const uint32_t zeros = vuLaneBits(zeroLane) & enabled;
        uint32_t extraSticky = 0u;
        if (accumulate)
        {
            extraSticky = ((vuLaneBits(prodZero) & enabled) != 0u ? 1u : 0u) |
                          ((static_cast<uint32_t>(_mm_movemask_ps(product)) & enabled) != 0u ? 2u : 0u);
        }
        vu.pushFmacFlags(dest,
                         static_cast<uint32_t>(kReverseNibble[zeros]) | (static_cast<uint32_t>(kReverseNibble[negative]) << 4),
                         (zeros != 0u ? 1u : 0u) | (negative != 0u ? 2u : 0u),
                         extraSticky);
        vuStoreMaskedReg(dst != nullptr ? dst : vu.m_state.acc, res, dest);
        return true;
    }

    // Fills in the fmac* fields of a decoded pair when its upper half is a plain FMAC.
    static void classify(VU1Interpreter::DecodedInstructionPair &decoded)
    {
        const uint32_t instr = decoded.upper;
        const uint32_t op = instr & 0x3Fu;
        uint32_t index;
        bool toAcc;
        if (op < 0x2Eu)
        {
            index = op;
            toAcc = false;
        }
        else if (op >= 0x3Cu)
        {
            index = (instr & 0x3u) | ((instr >> 4) & 0x7Cu);
            toAcc = true;
            if (index >= kFmacTable.size())
                return;
        }
        else
        {
            return;
        }
        const FmacEntry entry = kFmacTable[index];
        if (entry.op == kFmacNone)
            return;
        decoded.fmacValid = true;
        decoded.fmacToAcc = toAcc;
        decoded.fmacOp = entry.op;
        decoded.fmacSrc = entry.src;
        decoded.fmacFs = FS(instr);
        decoded.fmacFt = FT(instr);
        decoded.fmacFd = FD(instr);
        decoded.fmacDest = DEST(instr);
    }

    static PS2X_VU1_FORCEINLINE void execute(VU1Interpreter &vu, const VU1Interpreter::DecodedInstructionPair &decoded)
    {
        const VU1State &state = vu.m_state;
        const __m128 vsv = vuNormalizeFour(_mm_loadu_ps(state.vf[decoded.fmacFs]));
        __m128 bv;
        switch (decoded.fmacSrc)
        {
        case VU1Interpreter::kFmacSrcQ:
            bv = _mm_set1_ps(vuNormalizeScalar(state.q));
            break;
        case VU1Interpreter::kFmacSrcI:
            bv = _mm_set1_ps(vuNormalizeScalar(state.i));
            break;
        case VU1Interpreter::kFmacSrcVector:
            bv = vuNormalizeFour(_mm_loadu_ps(state.vf[decoded.fmacFt]));
            break;
        default:
            bv = _mm_set1_ps(vuNormalizeScalar(state.vf[decoded.fmacFt][decoded.fmacSrc]));
            break;
        }
        float *dst = decoded.fmacToAcc ? vu.m_state.acc : vu.m_state.vf[decoded.fmacFd];
        if (!fast(vu, static_cast<FmacOp>(decoded.fmacOp), dst, vsv, bv, state.acc, decoded.fmacDest))
            vu.execUpper(decoded.upper);
    }
};
#endif

// Lane-wise FMAC operation: vs and b are already normalized, b[c * bStride] is the second operand of
// lane c (bStride 0 broadcasts a single value such as a bc lane, Q or I). `acc` is the raw ACC and
// is normalized here when the operation reads it.
void VU1Interpreter::execFmac(FmacOp op, float *dst, const float *vs, const float *acc,
                              const float *b, uint32_t bStride, uint8_t dest)
{
#if defined(PS2X_VU1_FAST_FMAC)
    // Vector evaluation: the float result and the double-precision "exact" value of every lane are
    // computed together; when no enabled lane hits a zero/underflow/overflow condition the flags are
    // just the signs and the scalar classification is skipped. Anything else takes the scalar path.
    const __m128 vsv = _mm_loadu_ps(vs);
    const __m128 bv = bStride == 0u ? _mm_set1_ps(b[0]) : _mm_loadu_ps(b);
    if (VU1FmacOps::fast(*this, op, dst, vsv, bv, acc, dest))
        return;
    const __m128d vsLo = _mm_cvtps_pd(vsv);
    const __m128d vsHi = _mm_cvtps_pd(_mm_movehl_ps(vsv, vsv));
    const __m128d bLo = _mm_cvtps_pd(bv);
    const __m128d bHi = _mm_cvtps_pd(_mm_movehl_ps(bv, bv));
    __m128 res;
    __m128d exLo;
    __m128d exHi;
    __m128d prLo = _mm_setzero_pd();
    __m128d prHi = _mm_setzero_pd();
    bool productSum = false;
    switch (op)
    {
    case FmacOp::Add:
        res = _mm_add_ps(vsv, bv);
        exLo = _mm_add_pd(vsLo, bLo);
        exHi = _mm_add_pd(vsHi, bHi);
        break;
    case FmacOp::Sub:
        res = _mm_sub_ps(vsv, bv);
        exLo = _mm_sub_pd(vsLo, bLo);
        exHi = _mm_sub_pd(vsHi, bHi);
        break;
    case FmacOp::Mul:
        res = _mm_mul_ps(vsv, bv);
        exLo = _mm_mul_pd(vsLo, bLo);
        exHi = _mm_mul_pd(vsHi, bHi);
        break;
    case FmacOp::Madd:
    default:
    {
        const __m128 accv = vuNormalizeFour(_mm_loadu_ps(acc));
        prLo = _mm_mul_pd(vsLo, bLo);
        prHi = _mm_mul_pd(vsHi, bHi);
        productSum = true;
        if (op == FmacOp::Msub)
        {
            res = _mm_sub_ps(accv, _mm_mul_ps(vsv, bv));
            exLo = _mm_sub_pd(_mm_cvtps_pd(accv), prLo);
            exHi = _mm_sub_pd(_mm_cvtps_pd(_mm_movehl_ps(accv, accv)), prHi);
        }
        else
        {
            res = _mm_add_ps(accv, _mm_mul_ps(vsv, bv));
            exLo = _mm_add_pd(_mm_cvtps_pd(accv), prLo);
            exHi = _mm_add_pd(_mm_cvtps_pd(_mm_movehl_ps(accv, accv)), prHi);
        }
        break;
    }
    }

    float result[4];
    _mm_storeu_ps(result, res);
    const uint32_t enabled = kReverseNibble[dest & 0xFu];
    uint32_t inRange = vuInRangeMask(exLo, exHi);
    if (productSum)
        inRange &= vuInRangeMask(prLo, prHi);
    if ((inRange & enabled) == enabled)
    {
        // Only sign flags can be set here: MAC's sign nibble is the lane-reversed sign mask and the
        // status register gets S when any enabled lane is negative.
        const uint32_t negative = vuSignMask(exLo, exHi) & enabled;
        const uint32_t mac = static_cast<uint32_t>(kReverseNibble[negative]) << 4;
        const uint32_t status = negative != 0u ? 0x2u : 0u;
        const uint32_t extraSticky = (productSum && (vuSignMask(prLo, prHi) & enabled) != 0u) ? 0x2u : 0u;
        pushFmacFlags(dest, mac, status, extraSticky);
        applyDest(dst != nullptr ? dst : m_state.acc, result, dest);
        return;
    }

    double exactD[4];
    double productD[4];
    _mm_storeu_pd(exactD, exLo);
    _mm_storeu_pd(exactD + 2, exHi);
    _mm_storeu_pd(productD, prLo);
    _mm_storeu_pd(productD + 2, prHi);
    long double exact[4];
    long double product[4];
    for (uint32_t c = 0; c < 4u; ++c)
    {
        exact[c] = exactD[c];
        product[c] = productD[c];
    }
    finishFmac(dst, result, exact, product, dest, productSum);
#else
    float result[4];
    long double exact[4];
    long double product[4] = {0.0L, 0.0L, 0.0L, 0.0L};
    switch (op)
    {
    case FmacOp::Add:
        for (uint32_t c = 0; c < 4u; ++c)
        {
            const float bv = b[c * bStride];
            result[c] = vs[c] + bv;
            exact[c] = static_cast<long double>(vs[c]) + static_cast<long double>(bv);
        }
        break;
    case FmacOp::Sub:
        for (uint32_t c = 0; c < 4u; ++c)
        {
            const float bv = b[c * bStride];
            result[c] = vs[c] - bv;
            exact[c] = static_cast<long double>(vs[c]) - static_cast<long double>(bv);
        }
        break;
    case FmacOp::Mul:
        for (uint32_t c = 0; c < 4u; ++c)
        {
            const float bv = b[c * bStride];
            result[c] = vs[c] * bv;
            exact[c] = static_cast<long double>(vs[c]) * static_cast<long double>(bv);
        }
        break;
    case FmacOp::Madd:
        for (uint32_t c = 0; c < 4u; ++c)
        {
            const float bv = b[c * bStride];
            const float a = normalizeOperand(acc[c]);
            result[c] = a + vs[c] * bv;
            product[c] = static_cast<long double>(vs[c]) * static_cast<long double>(bv);
            exact[c] = static_cast<long double>(a) + product[c];
        }
        break;
    case FmacOp::Msub:
        for (uint32_t c = 0; c < 4u; ++c)
        {
            const float bv = b[c * bStride];
            const float a = normalizeOperand(acc[c]);
            result[c] = a - vs[c] * bv;
            product[c] = static_cast<long double>(vs[c]) * static_cast<long double>(bv);
            exact[c] = static_cast<long double>(a) - product[c];
        }
        break;
    }
    finishFmac(dst, result, exact, product, dest, op == FmacOp::Madd || op == FmacOp::Msub);
#endif
}

// OPMSUB (accumulate) and OPMULA: cross product of the xyz components; w is forced to zero.
void VU1Interpreter::execFmacCross(bool accumulate, float *dst, const float *vs, const float *vt,
                                   const float *acc, uint8_t dest)
{
    static constexpr uint8_t kLeft[4] = {1u, 2u, 0u, 3u};
    static constexpr uint8_t kRight[4] = {2u, 0u, 1u, 3u};
    float result[4];
    long double exact[4];
    long double product[4];
    for (uint32_t c = 0; c < 3u; ++c)
    {
        const float left = vs[kLeft[c]];
        const float right = vt[kRight[c]];
        product[c] = static_cast<long double>(left) * static_cast<long double>(right);
        if (accumulate)
        {
            const float a = normalizeOperand(acc[c]);
            result[c] = a - left * right;
            exact[c] = static_cast<long double>(a) - product[c];
        }
        else
        {
            result[c] = left * right;
            exact[c] = product[c];
        }
    }
    result[3] = 0.0f;
    exact[3] = 0.0L;
    // The sticky product flags of OPMSUB also cover the (otherwise unused) w product.
    product[3] = static_cast<long double>(vs[3]) * static_cast<long double>(vt[3]);
    finishFmac(dst, result, exact, product, dest, accumulate);
}

void VU1Interpreter::queueFsset(uint16_t immediate)
{
    // The events issued this cycle are the newest ones. An FSSET issuing together with a status-writing
    // instruction replaces that instruction's status update.
    for (uint32_t cursor = m_flagTail; cursor != m_flagHead; --cursor)
    {
        FlagEvent &event = m_flagRing[(cursor - 1u) & (kFlagRingSize - 1u)];
        if (event.readyCycle != m_cycle + kFmacLatency)
            break;
        event.writesStatus = false;
    }

    FlagEvent &event = newFlagEvent();
    event.mac = 0u;
    event.status = static_cast<uint32_t>(immediate) & 0xFC0u;
    event.clip = 0u;
    event.extraSticky = 0u;
    event.writesMac = false;
    event.writesStatus = false;
    event.writesSticky = true;
    event.writesClip = false;
}

void VU1Interpreter::queueClip(uint32_t clip)
{
    m_workingClip = ((m_workingClip << 6) | (clip & 0x3Fu)) & 0xFFFFFFu;
    FlagEvent &event = newFlagEvent();
    event.mac = 0u;
    event.status = 0u;
    event.clip = m_workingClip;
    event.extraSticky = 0u;
    event.writesMac = false;
    event.writesStatus = false;
    event.writesSticky = false;
    event.writesClip = true;
}

void VU1Interpreter::queueFcset(uint32_t clip)
{
    m_workingClip = clip & 0xFFFFFFu;
    for (uint32_t cursor = m_flagTail; cursor != m_flagHead; --cursor)
    {
        FlagEvent &event = m_flagRing[(cursor - 1u) & (kFlagRingSize - 1u)];
        if (event.readyCycle != m_cycle + kFmacLatency)
            break;
        event.writesClip = false;
    }
    FlagEvent &event = newFlagEvent();
    event.mac = 0u;
    event.status = 0u;
    event.clip = m_workingClip;
    event.extraSticky = 0u;
    event.writesMac = false;
    event.writesStatus = false;
    event.writesSticky = false;
    event.writesClip = true;
}

void VU1Interpreter::queueQ(float value, uint32_t latency, uint32_t statusDi)
{
    uint32_t ignoredFlags = 0u;
    value = normalizeResult(value, ignoredFlags);
    m_fdiv.valid = true;
    m_fdiv.readyCycle = m_cycle + latency;
    m_fdiv.value = value;
    m_fdiv.statusDi = statusDi & 0x30u;
    noteEventAt(m_fdiv.readyCycle);
}

void VU1Interpreter::queueP(float value, uint32_t latency)
{
    uint32_t ignoredFlags = 0u;
    value = normalizeResult(value, ignoredFlags);
    const int slot = firstFreeSlot(m_efuValidMask, static_cast<uint32_t>(m_efu.size()));
    if (slot >= 0)
    {
        m_efuValidMask |= 1u << slot;
        ScalarPipelineEntry &entry = m_efu[static_cast<uint32_t>(slot)];
        entry.valid = true;
        entry.readyCycle = m_cycle + latency;
        entry.value = value;
        // EFU throughput is one cycle shorter than result visibility.
        m_efuResourceReady = m_cycle + (latency > 0u ? latency - 1u : 0u);
        noteEventAt(entry.readyCycle);
        return;
    }
    reportReservedInstruction(false, 0xFFFFFFF9u);
}

void VU1Interpreter::queueVfWrite(uint8_t reg, uint8_t laneMask,
                                  const float value[4], uint32_t latency)
{
    if (reg == 0u || laneMask == 0u)
        return;
    const int slot = firstFreeSlot(m_vfWriteValidMask, kMaxPendingVfWrites);
    if (slot >= 0 && latency < kCalendarSize - 1u)
    {
        m_vfWriteValidMask |= 1u << slot;
        PendingVfWrite &write = m_vfWritePipeline[static_cast<uint32_t>(slot)];
        write.valid = true;
        write.readyCycle = m_cycle + latency;
        write.sequence = ++m_nextWriteSequence;
        write.reg = reg;
        write.laneMask = laneMask;
        std::memcpy(write.value.data(), value, sizeof(float) * 4u);
        // Bit n of a lane mask is component 3 - n (bit 3 is x, bit 0 is w).
        for (uint32_t lanes = laneMask & 0xFu; lanes != 0u; lanes &= lanes - 1u)
            m_vfLatestWrite[reg][3u - lowestSetBit(lanes)] = write.sequence;
        calendarBucket(write.readyCycle).vf |= static_cast<uint16_t>(1u << slot);
        return;
    }
    reportReservedInstruction(false, 0xFFFFFFF7u);
}

void VU1Interpreter::queueViWrite(uint8_t reg, int32_t value, uint32_t latency)
{
    if (reg == 0u)
        return;
    const int slot = firstFreeSlot(m_viWriteValidMask, kMaxPendingViWrites);
    if (slot >= 0 && latency < kCalendarSize - 1u)
    {
        m_viWriteValidMask |= 1u << slot;
        PendingViWrite &write = m_viWritePipeline[static_cast<uint32_t>(slot)];
        write.valid = true;
        write.readyCycle = m_cycle + latency;
        write.sequence = ++m_nextWriteSequence;
        write.reg = reg;
        write.value = value;
        m_viLatestWrite[reg] = write.sequence;
        calendarBucket(write.readyCycle).vi |= static_cast<uint8_t>(1u << slot);
        return;
    }
    reportReservedInstruction(false, 0xFFFFFFF6u);
}

void VU1Interpreter::queueAccWrite(uint8_t laneMask, const float value[4], uint32_t latency)
{
    if (laneMask == 0u)
        return;
    const int slot = firstFreeSlot(m_accWriteValidMask, kMaxPendingAccWrites);
    if (slot >= 0 && latency < kCalendarSize - 1u)
    {
        m_accWriteValidMask |= 1u << slot;
        PendingAccWrite &write = m_accWritePipeline[static_cast<uint32_t>(slot)];
        write.valid = true;
        write.readyCycle = m_cycle + latency;
        write.sequence = ++m_nextWriteSequence;
        write.laneMask = laneMask;
        std::memcpy(write.value.data(), value, sizeof(float) * 4u);
        for (uint32_t lanes = laneMask & 0xFu; lanes != 0u; lanes &= lanes - 1u)
            m_accLatestWrite[3u - lowestSetBit(lanes)] = write.sequence;
        calendarBucket(write.readyCycle).acc |= static_cast<uint8_t>(1u << slot);
        return;
    }
    reportReservedInstruction(true, 0xFFFFFFF5u);
}

// Stores every VF/ACC result still held in the write pipelines into the register file now (the same
// values the per-cycle commits would store later, with the same latest-write-wins rule) and empties the
// pipelines. Used when a run starts outside the pipelined-write window, where results are stored at issue.
void VU1Interpreter::drainPipelinedRegisterWrites()
{
    for (uint32_t mask = m_vfWriteValidMask; mask != 0u; mask &= mask - 1u)
    {
        const PendingVfWrite &write = m_vfWritePipeline[lowestSetBit(mask)];
        for (uint32_t lanes = write.laneMask & 0xFu; lanes != 0u; lanes &= lanes - 1u)
        {
            const uint32_t component = 3u - lowestSetBit(lanes);
            if (m_vfLatestWrite[write.reg][component] == write.sequence)
                m_state.vf[write.reg][component] = write.value[component];
        }
        noteRegisterWriteVisibleAt(write.readyCycle > m_cycle ? write.readyCycle : m_cycle + 1u);
    }
    for (uint32_t mask = m_accWriteValidMask; mask != 0u; mask &= mask - 1u)
    {
        const PendingAccWrite &write = m_accWritePipeline[lowestSetBit(mask)];
        for (uint32_t lanes = write.laneMask & 0xFu; lanes != 0u; lanes &= lanes - 1u)
        {
            const uint32_t component = 3u - lowestSetBit(lanes);
            if (m_accLatestWrite[component] == write.sequence)
                m_state.acc[component] = write.value[component];
        }
        noteRegisterWriteVisibleAt(write.readyCycle > m_cycle ? write.readyCycle : m_cycle + 1u);
    }
    m_vfWriteValidMask = 0u;
    m_accWriteValidMask = 0u;
    for (CalendarBucket &bucket : m_calendar)
    {
        bucket.vf = 0u;
        bucket.acc = 0u;
    }
    recomputeNextEvent();
}

void VU1Interpreter::commitReadyPipelines()
{
    // MAC/status/clip events are applied lazily (see syncFlags), VI writes of one cycle and stores happen at
    // issue; what is left to commit here are the divide and EFU results and the longer VF/VI/ACC writes,
    // which are registered in the calendar when they are queued so only the due entries are visited.
    CalendarBucket &bucket = m_calendar[static_cast<uint32_t>(m_cycle & (kCalendarSize - 1u))];

    if (m_fdiv.valid && m_fdiv.readyCycle <= m_cycle)
    {
        // A divide result also writes the status register, after the flag events that became visible
        // before (or together with) it.
        syncFlags(m_cycle);
        m_state.q = m_fdiv.value;
        const uint32_t currentDi = m_fdiv.statusDi & 0x30u;
        m_state.status = (m_state.status & 0xFCFu) | currentDi | (currentDi << 6);
        m_fdiv = {};
    }

    for (uint32_t mask = m_efuValidMask; mask != 0u; mask &= mask - 1u)
    {
        const uint32_t slot = lowestSetBit(mask);
        ScalarPipelineEntry &entry = m_efu[slot];
        if (entry.readyCycle <= m_cycle)
        {
            m_state.p = entry.value;
            entry = {};
            m_efuValidMask &= ~(1u << slot);
        }
    }

    for (uint32_t mask = bucket.vf; mask != 0u; mask &= mask - 1u)
    {
        const uint32_t slot = lowestSetBit(mask);
        const PendingVfWrite &write = m_vfWritePipeline[slot];
        // A lane keeps the value of the latest queued write only (write-after-write ordering).
        for (uint32_t lanes = write.laneMask & 0xFu; lanes != 0u; lanes &= lanes - 1u)
        {
            const uint32_t component = 3u - lowestSetBit(lanes);
            if (m_vfLatestWrite[write.reg][component] == write.sequence)
                m_state.vf[write.reg][component] = write.value[component];
        }
        m_vfWriteValidMask &= ~(1u << slot);
    }
    bucket.vf = 0u;

    for (uint32_t mask = bucket.vi; mask != 0u; mask &= mask - 1u)
    {
        const uint32_t slot = lowestSetBit(mask);
        const PendingViWrite &write = m_viWritePipeline[slot];
        if (m_viLatestWrite[write.reg] == write.sequence)
            m_state.vi[write.reg] = static_cast<int16_t>(write.value);
        m_viWriteValidMask &= ~(1u << slot);
    }
    bucket.vi = 0u;

    for (uint32_t mask = bucket.acc; mask != 0u; mask &= mask - 1u)
    {
        const uint32_t slot = lowestSetBit(mask);
        const PendingAccWrite &write = m_accWritePipeline[slot];
        for (uint32_t lanes = write.laneMask & 0xFu; lanes != 0u; lanes &= lanes - 1u)
        {
            const uint32_t component = 3u - lowestSetBit(lanes);
            if (m_accLatestWrite[component] == write.sequence)
                m_state.acc[component] = write.value[component];
        }
        m_accWriteValidMask &= ~(1u << slot);
    }
    bucket.acc = 0u;

    recomputeNextEvent();
}

void VU1Interpreter::progressXgkick()
{
    if (!m_xgkick.active || !m_activeVuData || m_activeVuDataSize == 0u)
        return;

    ++m_xgkick.cycleCredit;
    while (m_xgkick.active && m_xgkick.cycleCredit >= 2u)
    {
        m_xgkick.cycleCredit -= 2u;
        if (m_xgkick.copiedBytes > XgkickPipeline::kBufferSize - 16u)
        {
            reportReservedInstruction(false, 0xFFFFFFFBu);
            m_xgkick.active = false;
            return;
        }

        const uint32_t qwordOffset = m_xgkick.copiedBytes;
        const uint32_t firstSource = (m_xgkick.sourceAddress + m_xgkick.copiedBytes) % m_activeVuDataSize;
        if (firstSource + 16u <= m_activeVuDataSize)
        {
            std::memcpy(m_xgkick.packet.data() + m_xgkick.copiedBytes, m_activeVuData + firstSource, 16u);
        }
        else
        {
            // The qword straddles the end of VU memory and wraps around.
            for (uint32_t i = 0; i < 16u; ++i)
            {
                const uint32_t source = (m_xgkick.sourceAddress + m_xgkick.copiedBytes + i) % m_activeVuDataSize;
                m_xgkick.packet[m_xgkick.copiedBytes + i] = m_activeVuData[source];
            }
        }
        m_xgkick.copiedBytes += 16u;

        if (m_xgkick.currentTagEnd == 0u)
        {
            uint64_t tagLo = 0;
            std::memcpy(&tagLo, m_xgkick.packet.data() + qwordOffset, sizeof(tagLo));
            const uint32_t nloop = static_cast<uint32_t>(tagLo & 0x7FFFu);
            const uint32_t format = static_cast<uint32_t>((tagLo >> 58) & 0x3u);
            uint32_t nreg = static_cast<uint32_t>((tagLo >> 60) & 0xFu);
            if (nreg == 0u)
                nreg = 16u;

            uint64_t tagBytes = 16u;
            if (format == 0u)
                tagBytes += static_cast<uint64_t>(nloop) * nreg * 16u;
            else if (format == 1u)
                tagBytes += ((static_cast<uint64_t>(nloop) * nreg + 1u) & ~1ull) * 8u;
            else if (format == 2u || format == 3u) // FLG=3 ("disabled" in the GS manual) behaves exactly like IMAGE: NLOOP qwords of image data.
                tagBytes += static_cast<uint64_t>(nloop) * 16u;
            else
            {
                reportReservedInstruction(false, 0xFFFFFFF8u);
                m_xgkick.active = false;
                return;
            }

            if (tagBytes > XgkickPipeline::kBufferSize - qwordOffset)
            {
                reportReservedInstruction(false, 0xFFFFFFFBu);
                m_xgkick.active = false;
                return;
            }
            m_xgkick.currentTagEnd = qwordOffset + static_cast<uint32_t>(tagBytes);
            m_xgkick.currentTagEop = ((tagLo >> 15) & 1u) != 0u;
            if (m_xgkick.currentTagEop)
                m_xgkick.totalBytes = m_xgkick.currentTagEnd;
        }

        if (m_xgkick.copiedBytes >= m_xgkick.currentTagEnd)
        {
            if (m_xgkick.currentTagEop)
                finishXgkick();
            else
            {
                // The next transferred qword is another GIFtag.
                m_xgkick.currentTagEnd = 0u;
                m_xgkick.currentTagEop = false;
            }
        }
    }
}

void VU1Interpreter::finishXgkick()
{
    if (!m_xgkick.active)
        return;

    if (m_activeMemory)
        m_activeMemory->submitGifPacket(GifPathId::Path1, m_xgkick.packet.data(), m_xgkick.totalBytes);
    else if (m_activeGs)
        m_activeGs->processGIFPacket(m_xgkick.packet.data(), m_xgkick.totalBytes);
    m_xgkick.active = false;
}

void VU1Interpreter::startXgkick(uint32_t qwordAddress)
{
    if (m_unit != Unit::VU1 || !m_activeVuData || m_activeVuDataSize < 16u)
        return;

    const uint32_t sourceAddress = (qwordAddress * 16u) % m_activeVuDataSize;
    resetXgkick();
    m_xgkick.active = true;
    m_xgkick.sourceAddress = sourceAddress;
    m_xgkick.cycleCredit = 1u; // XGKICK's issue cycle counts toward PATH1.
    m_xgkick.issueCycle = m_cycle;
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

void VU1Interpreter::advanceOneCycle()
{
    // run() publishes the cycle count in m_state.cycles when it returns.
    m_writeSlots[m_cycle & 3u] = {}; // nothing issued in this cycle
    ++m_cycle;
    afterCycleAdvance();
}

// Advances past the cycle in which a pair issued, recording the register writes that pair started.
PS2X_VU1_FORCEINLINE void VU1Interpreter::advancePairCycle(const std::array<uint64_t, 3> &issuedWrites)
{
    m_writeSlots[m_cycle & 3u] = issuedWrites;
    ++m_cycle;
    afterCycleAdvance();
}

void VU1Interpreter::advanceTo(uint64_t targetCycle)
{
    while (m_cycle < targetCycle)
        advanceOneCycle();
}

bool VU1Interpreter::pipelinesPending() const
{
    if (m_fdiv.valid || m_xgkick.active || m_cycle < m_registerWriteHorizon)
        return true;
    if (m_flagHead != m_flagTail && m_flagRing[(m_flagTail - 1u) & (kFlagRingSize - 1u)].readyCycle > m_cycle)
        return true;
    return (m_efuValidMask | m_vfWriteValidMask | m_viWriteValidMask | m_accWriteValidMask) != 0u;
}

void VU1Interpreter::flushPipelines()
{
    while (pipelinesPending())
        advanceOneCycle();
}

namespace
{
    // Sets the lanes of VF register `reg` selected by `lanes` (x in bit 3 ... w in bit 0) in a register board.
    inline void addVfLanesToBoard(std::array<uint64_t, 3> &board, uint8_t reg, uint8_t lanes)
    {
        uint32_t nibble = 0u;
        for (uint32_t component = 0; component < 4u; ++component)
        {
            if ((lanes & laneForComponent(component)) != 0u)
                nibble |= 1u << component;
        }
        board[reg >> 4] |= static_cast<uint64_t>(nibble) << ((reg & 15u) * 4u);
    }
}

// Merges the register reads and writes of both halves of a pair into the lane boards the scheduler tests.
void VU1Interpreter::summarizeHazards(DecodedInstructionPair &decoded)
{
    const InstructionUsage *usages[2] = {
        &decoded.upperUsage,
        &decoded.lowerUsage};
    decoded.readLanes = {};
    decoded.writeLanes = {};
    decoded.viClearMask = 0;
    decoded.writesVf = false;
    decoded.needsSpecialReadyCheck = false;
    for (const InstructionUsage *usage : usages)
    {
        for (uint32_t index = 0; index < usage->vfReadCount; ++index)
        {
            const VfAccess &access = usage->vfRead[index];
            // VF00 is never written, so it never has a write in flight.
            if (access.reg == 0u || (access.lanes & 0xFu) == 0u)
                continue;
            addVfLanesToBoard(decoded.readLanes, access.reg, access.lanes);
        }
        decoded.readLanes[2] |= static_cast<uint64_t>(usage->viRead & 0xFFFEu);
    }

    // Every VF write has the FMAC latency (the FMAC operations, loads, moves and register reads); the lower
    // half's write is dropped when the upper half writes the same register.
    const VfAccess upperWrite = decoded.upperUsage.vfWrite;
    if (upperWrite.reg != 0u && (upperWrite.lanes & 0xFu) != 0u)
    {
        addVfLanesToBoard(decoded.writeLanes, upperWrite.reg, upperWrite.lanes);
        decoded.writesVf = true;
    }
    const VfAccess lowerWrite = decoded.lowerUsage.vfWrite;
    if (lowerWrite.reg != 0u && decoded.suppressedLowerVf != lowerWrite.reg && (lowerWrite.lanes & 0xFu) != 0u)
    {
        addVfLanesToBoard(decoded.writeLanes, lowerWrite.reg, lowerWrite.lanes);
        decoded.writesVf = true;
    }
    // VI writes either complete before the next pair issues (latency 1) or are the four-cycle loads.
    if (decoded.viWriteReg != 0u)
    {
        if (decoded.viWriteLatency > 1u)
            decoded.writeLanes[2] |= 1ull << decoded.viWriteReg;
        else
            decoded.viClearMask = static_cast<uint16_t>(1u << decoded.viWriteReg);
    }

    // Conditions calculatePairReadyCycle derives from pipeline occupancy rather than register readiness.
    const InstructionUsage &lower = decoded.lowerUsage;
    if (lower.pipeline == PipelineFdiv || lower.pipeline == PipelineEfu || lower.pipeline == PipelineXgkick ||
        lower.waitQ || lower.waitP)
    {
        decoded.needsSpecialReadyCheck = true;
    }
}

// True when a register the pair reads has a write in flight.
bool VU1Interpreter::registersBlock(const DecodedInstructionPair &decoded) const
{
    const uint32_t cycle = static_cast<uint32_t>(m_cycle);
    const std::array<uint64_t, 3> &issuedLast = m_writeSlots[(cycle - 1u) & 3u];
    const std::array<uint64_t, 3> &issuedTwoAgo = m_writeSlots[(cycle - 2u) & 3u];
    const std::array<uint64_t, 3> &issuedThreeAgo = m_writeSlots[(cycle - 3u) & 3u];
    return ((decoded.readLanes[0] & (issuedLast[0] | issuedTwoAgo[0] | issuedThreeAgo[0])) |
            (decoded.readLanes[1] & (issuedLast[1] | issuedTwoAgo[1] | issuedThreeAgo[1])) |
            (decoded.readLanes[2] & (issuedLast[2] | issuedTwoAgo[2] | issuedThreeAgo[2]))) != 0u;
}

uint64_t VU1Interpreter::calculatePairReadyCycle(const DecodedInstructionPair &decoded) const
{
    uint64_t ready = m_cycle;

    // Register operands: wait for the slowest write in flight to a lane the pair reads.
    uint32_t wait = 0u;
    const uint32_t cycle = static_cast<uint32_t>(m_cycle);
    const std::array<uint64_t, 3> &issuedLast = m_writeSlots[(cycle - 1u) & 3u];     // 3 cycles left
    const std::array<uint64_t, 3> &issuedTwoAgo = m_writeSlots[(cycle - 2u) & 3u];   // 2 cycles left
    const std::array<uint64_t, 3> &issuedThreeAgo = m_writeSlots[(cycle - 3u) & 3u]; // 1 cycle left
    for (uint32_t word = 0; word < 3u; ++word)
    {
        const uint64_t read = decoded.readLanes[word];
        if ((read & issuedLast[word]) != 0u)
            wait = 3u;
        else if ((read & issuedTwoAgo[word]) != 0u)
            wait = std::max(wait, 2u);
        else if ((read & issuedThreeAgo[word]) != 0u)
            wait = std::max(wait, 1u);
    }
    ready += wait;

    if (decoded.lowerUsage.pipeline == PipelineFdiv && m_fdiv.valid)
        ready = std::max(ready, m_fdiv.readyCycle);
    if (decoded.lowerUsage.pipeline == PipelineEfu)
        ready = std::max(ready, m_efuResourceReady);
    if (decoded.lowerUsage.waitQ && m_fdiv.valid)
        ready = std::max(ready, m_fdiv.readyCycle);
    if (decoded.lowerUsage.waitP)
    {
        for (uint32_t mask = m_efuValidMask; mask != 0u; mask &= mask - 1u)
            ready = std::max(ready, m_efu[lowestSetBit(mask)].readyCycle);
    }
    if (decoded.lowerUsage.pipeline == PipelineXgkick && m_xgkick.active)
        ready = std::max(ready, m_cycle + 1u);
    return ready;
}

void VU1Interpreter::noteRegisterWriteVisibleAt(uint64_t cycle)
{
    if (cycle > m_registerWriteHorizon)
        m_registerWriteHorizon = cycle;
}

VU1Interpreter::InstructionUsage VU1Interpreter::decodeUpperUsage(uint32_t upper) const
{
    InstructionUsage usage;
    usage.pipeline = PipelineFmac;
    usage.latency = kFmacLatency;

    const uint8_t op = static_cast<uint8_t>(upper & 0x3Fu);
    const uint8_t dest = DEST(upper);
    const uint8_t fs = FS(upper);
    const uint8_t ft = FT(upper);
    const uint8_t fd = FD(upper);

    if (op == 0x2Eu)
    {
        // OPMSUB: the dest field only selects the result lanes. The cross product itself reads the xyz
        // lanes of fs, ft and ACC, and the w lanes of fs and ft feed the sticky product flags.
        addVfRead(usage, fs, 0xFu);
        addVfRead(usage, ft, 0xFu);
        addVfWrite(usage, fd, dest);
        usage.accRead = 0xEu;
        return usage;
    }

    if (op <= 0x2Fu)
    {
        addVfRead(usage, fs, dest);
        addVfWrite(usage, fd, dest);
        if (op <= 0x1Bu)
            addVfRead(usage, ft, laneForComponent(op & 3u));
        else if (op >= 0x28u)
            addVfRead(usage, ft, dest);
        if (op == 0x08u || op == 0x09u || op == 0x0Au || op == 0x0Bu ||
            op == 0x0Cu || op == 0x0Du || op == 0x0Eu || op == 0x0Fu ||
            op == 0x21u || op == 0x23u || op == 0x25u || op == 0x27u ||
            op == 0x29u || op == 0x2Du)
        {
            usage.accRead = dest;
        }
        return usage;
    }

    if (op >= 0x3Cu)
    {
        const uint8_t special = static_cast<uint8_t>((upper & 3u) | ((upper >> 4) & 0x7Cu));
        const bool writesAcc =
            special <= 0x0Fu ||
            (special >= 0x18u && special <= 0x1Cu) ||
            special == 0x1Eu ||
            (special >= 0x20u && special <= 0x2Au) ||
            (special >= 0x2Cu && special <= 0x2Eu);
        if (writesAcc)
        {
            if (special == 0x2Eu)
            {
                // OPMULA: reads fs and ft like OPMSUB (see above); its result goes to the dest lanes of ACC.
                addVfRead(usage, fs, 0xFu);
                addVfRead(usage, ft, 0xFu);
            }
            else
            {
                addVfRead(usage, fs, dest);
                if (special <= 0x1Bu)
                    addVfRead(usage, ft, laneForComponent(special & 3u));
                else if ((special >= 0x28u && special <= 0x2Du))
                    addVfRead(usage, ft, dest);
            }
            usage.accWrite = dest;
            if ((special >= 0x08u && special <= 0x0Fu) ||
                special == 0x21u || special == 0x23u || special == 0x25u ||
                special == 0x27u || special == 0x29u || special == 0x2Du)
            {
                usage.accRead = dest;
            }
        }
        else if (special >= 0x10u && special <= 0x17u)
        {
            addVfRead(usage, fs, dest);
            addVfWrite(usage, ft, dest);
        }
        else if (special == 0x1Du)
        {
            addVfRead(usage, fs, dest);
            addVfWrite(usage, ft, dest);
        }
        else if (special == 0x1Fu)
        {
            addVfRead(usage, fs, 0xEu);
            addVfRead(usage, ft, 0x1u);
            usage.writesClip = true;
        }
        else if (special != 0x2Fu && special != 0x30u)
        {
            usage.reserved = true;
        }
        return usage;
    }

    usage.reserved = true;
    return usage;
}

VU1Interpreter::InstructionUsage VU1Interpreter::decodeLowerUsage(uint32_t lower) const
{
    InstructionUsage usage;
    if (lower == 0u || lower == 0x8000033Cu)
        return usage;

    const uint8_t opHi = static_cast<uint8_t>((lower >> 25) & 0x7Fu);
    const uint8_t vfT = FT(lower);
    const uint8_t vfS = FS(lower);
    const uint8_t viT = VIT(lower);
    const uint8_t viS = VIS(lower);
    const uint8_t viD = VID(lower);
    const uint8_t dest = DEST(lower);
    auto readVi = [&](uint8_t reg)
    {
        if (reg != 0u)
            usage.viRead |= static_cast<uint16_t>(1u << reg);
    };
    auto writeVi = [&](uint8_t reg)
    {
        if (reg != 0u)
            usage.viWrite |= static_cast<uint16_t>(1u << reg);
    };

    switch (opHi)
    {
    case 0x00:
        usage.pipeline = PipelineLsu;
        usage.latency = 4u;
        readVi(viS);
        addVfWrite(usage, vfT, dest);
        return usage;
    case 0x01:
        usage.pipeline = PipelineLsu;
        usage.latency = 1u;
        readVi(viT);
        addVfRead(usage, vfS, dest);
        return usage;
    case 0x04:
        usage.pipeline = PipelineLsu;
        usage.latency = 4u;
        readVi(viS);
        writeVi(viT);
        return usage;
    case 0x05:
        usage.pipeline = PipelineLsu;
        usage.latency = 1u;
        readVi(viS);
        readVi(viT);
        return usage;
    case 0x08:
    case 0x09:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        usage.delaysNextBranchRead = true;
        readVi(viS);
        writeVi(viT);
        return usage;
    case 0x10:
    case 0x12:
    case 0x13:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        usage.readsClip = true;
        writeVi(1u);
        return usage;
    case 0x11:
        usage.pipeline = PipelineFmac;
        usage.latency = kFmacLatency;
        usage.writesClip = true;
        return usage;
    case 0x14:
    case 0x16:
    case 0x17:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        writeVi(viT);
        return usage;
    case 0x15:
        usage.pipeline = PipelineFmac;
        usage.latency = kFmacLatency;
        return usage;
    case 0x18:
    case 0x1A:
    case 0x1B:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        readVi(viS);
        writeVi(viT);
        return usage;
    case 0x1C:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        usage.readsClip = true;
        writeVi(viT);
        return usage;
    case 0x20:
        usage.pipeline = PipelineBranch;
        return usage;
    case 0x21:
        usage.pipeline = PipelineBranch;
        usage.latency = 1u;
        writeVi(viT);
        return usage;
    case 0x24:
        usage.pipeline = PipelineBranch;
        readVi(viS);
        return usage;
    case 0x25:
        usage.pipeline = PipelineBranch;
        usage.latency = 1u;
        readVi(viS);
        writeVi(viT);
        return usage;
    case 0x28:
    case 0x29:
        usage.pipeline = PipelineBranch;
        readVi(viS);
        readVi(viT);
        return usage;
    case 0x2C:
    case 0x2D:
    case 0x2E:
    case 0x2F:
        usage.pipeline = PipelineBranch;
        readVi(viS);
        return usage;
    case 0x40:
        break;
    default:
        usage.reserved = true;
        return usage;
    }

    const uint8_t direct = static_cast<uint8_t>(lower & 0x3Fu);
    if (direct == 0x30u || direct == 0x31u || direct == 0x34u || direct == 0x35u)
    {
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        usage.delaysNextBranchRead = true;
        readVi(viS);
        readVi(viT);
        writeVi(viD);
        return usage;
    }
    if (direct == 0x32u)
    {
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        usage.delaysNextBranchRead = true;
        readVi(viS);
        writeVi(viT);
        return usage;
    }
    if (direct < 0x3Cu)
    {
        usage.reserved = true;
        return usage;
    }

    const uint8_t special = static_cast<uint8_t>((lower & 3u) | ((lower >> 4) & 0x7Cu));
    switch (special)
    {
    case 0x30:
    case 0x31:
        usage.pipeline = PipelineFmac;
        usage.latency = 4u;
        addVfRead(usage, vfS, special == 0x31u ? 0xFu : dest);
        addVfWrite(usage, vfT, dest);
        break;
    case 0x34:
    case 0x36:
        usage.pipeline = PipelineLsu;
        usage.latency = 4u;
        usage.viLatency = 1u;
        usage.delaysNextBranchRead = true;
        readVi(viS);
        writeVi(viS);
        addVfWrite(usage, vfT, dest);
        break;
    case 0x35:
    case 0x37:
        usage.pipeline = PipelineLsu;
        usage.latency = 1u;
        usage.delaysNextBranchRead = true;
        readVi(viT);
        writeVi(viT);
        addVfRead(usage, vfS, dest);
        break;
    case 0x38:
        usage.pipeline = PipelineFdiv;
        usage.latency = 7u;
        addVfRead(usage, vfS, laneForComponent((lower >> 21) & 3u));
        addVfRead(usage, vfT, laneForComponent((lower >> 23) & 3u));
        break;
    case 0x39:
        usage.pipeline = PipelineFdiv;
        usage.latency = 7u;
        addVfRead(usage, vfT, laneForComponent((lower >> 23) & 3u));
        break;
    case 0x3A:
        usage.pipeline = PipelineFdiv;
        usage.latency = 13u;
        addVfRead(usage, vfS, laneForComponent((lower >> 21) & 3u));
        addVfRead(usage, vfT, laneForComponent((lower >> 23) & 3u));
        break;
    case 0x3B:
        usage.pipeline = PipelineFdiv;
        usage.waitQ = true;
        break;
    case 0x3C:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        usage.delaysNextBranchRead = true;
        addVfRead(usage, vfS, laneForComponent((lower >> 21) & 3u));
        writeVi(viT);
        break;
    case 0x3D:
        usage.pipeline = PipelineFmac;
        usage.latency = 4u;
        readVi(viS);
        addVfWrite(usage, vfT, dest);
        break;
    case 0x3E:
        usage.pipeline = PipelineLsu;
        usage.latency = 4u;
        readVi(viS);
        writeVi(viT);
        break;
    case 0x3F:
        usage.pipeline = PipelineLsu;
        usage.latency = 1u;
        readVi(viS);
        readVi(viT);
        break;
    case 0x40:
    case 0x41:
        usage.pipeline = PipelineFmac;
        usage.latency = 4u;
        addVfWrite(usage, vfT, dest);
        break;
    case 0x42:
    case 0x43:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        addVfRead(usage, vfS, laneForComponent((lower >> 21) & 3u));
        break;
    case 0x64:
        if (m_unit == Unit::VU0)
        {
            usage.reserved = true;
            break;
        }
        usage.pipeline = PipelineFmac;
        usage.latency = 4u;
        addVfWrite(usage, vfT, dest);
        break;
    case 0x68:
    case 0x69:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        writeVi(viT);
        break;
    case 0x6C:
        if (m_unit == Unit::VU0)
        {
            usage.reserved = true;
            break;
        }
        usage.pipeline = PipelineXgkick;
        usage.latency = 2u;
        readVi(viS);
        break;
    case 0x70:
    case 0x71:
    case 0x72:
    case 0x73:
    case 0x74:
    case 0x75:
    case 0x76:
    case 0x77:
    case 0x78:
    case 0x79:
    case 0x7A:
    case 0x7C:
    case 0x7D:
        if (m_unit == Unit::VU0)
        {
            usage.reserved = true;
            break;
        }
        usage.pipeline = PipelineEfu;
        switch (special)
        {
        case 0x70:
            usage.latency = 11u;
            break;
        case 0x71:
        case 0x72:
        case 0x77:
            usage.latency = 18u;
            break;
        case 0x73:
            usage.latency = 24u;
            break;
        case 0x74:
        case 0x75:
        case 0x7C:
            usage.latency = 54u;
            break;
        case 0x76:
        case 0x78:
        case 0x7A:
            usage.latency = 12u;
            break;
        case 0x79:
            usage.latency = 29u;
            break;
        case 0x7D:
            usage.latency = 44u;
            break;
        default:
            break;
        }
        if (special >= 0x70u && special <= 0x73u)
            addVfRead(usage, vfS, 0xEu);
        else if (special == 0x74u)
            addVfRead(usage, vfS, 0xCu);
        else if (special == 0x75u)
            addVfRead(usage, vfS, 0xAu);
        else if (special == 0x76u)
            addVfRead(usage, vfS, 0xFu);
        else
            addVfRead(usage, vfS, laneForComponent((lower >> 21) & 3u));
        break;
    case 0x7B:
        if (m_unit == Unit::VU0)
        {
            usage.reserved = true;
            break;
        }
        usage.pipeline = PipelineEfu;
        usage.waitP = true;
        break;
    default:
        usage.reserved = true;
        break;
    }
    return usage;
}

VU1Interpreter::DecodedInstructionPair VU1Interpreter::decodeInstructionPair(const uint8_t *vuCode, uint32_t pc) const
{
    DecodedInstructionPair decoded;
    std::memcpy(&decoded.lower, vuCode + pc, sizeof(decoded.lower));
    std::memcpy(&decoded.upper, vuCode + pc + sizeof(decoded.lower), sizeof(decoded.upper));
    decoded.iBit = (decoded.upper & 0x80000000u) != 0u;
    decoded.eBit = (decoded.upper & 0x40000000u) != 0u;
    decoded.mBit = (decoded.upper & 0x20000000u) != 0u;
    decoded.dBit = (decoded.upper & 0x10000000u) != 0u;
    decoded.tBit = (decoded.upper & 0x08000000u) != 0u;
    decoded.upperUsage = decodeUpperUsage(decoded.upper);
    if (!decoded.iBit)
        decoded.lowerUsage = decodeLowerUsage(decoded.lower);

    if ((decoded.lowerUsage.viWrite & 0xFFFEu) != 0u)
    {
        decoded.viWriteReg = static_cast<uint8_t>(lowestSetBit(static_cast<uint32_t>(decoded.lowerUsage.viWrite) & 0xFFFEu));
        decoded.viWriteLatency = decoded.lowerUsage.viLatency != 0u ? decoded.lowerUsage.viLatency : decoded.lowerUsage.latency;
    }
    if (!decoded.iBit)
    {
        // FCEQ/FCAND/FCOR/FCGET, FSEQ/FSAND/FSOR, FMEQ/FMAND/FMOR read the clip, status or MAC flags.
        switch ((decoded.lower >> 25) & 0x7Fu)
        {
        case 0x10:
        case 0x12:
        case 0x13:
        case 0x14:
        case 0x16:
        case 0x17:
        case 0x18:
        case 0x1A:
        case 0x1B:
        case 0x1C:
            decoded.readsFlags = true;
            break;
        default:
            break;
        }
    }

    const uint8_t upperWriteReg = decoded.upperUsage.vfWrite.reg;
    if (upperWriteReg != 0u && (vfReadLanes(decoded.lowerUsage, upperWriteReg) != 0u || decoded.lowerUsage.vfWrite.reg == upperWriteReg))
    {
        decoded.upperVfShadowReg = upperWriteReg;
        if (decoded.lowerUsage.vfWrite.reg == upperWriteReg)
            decoded.suppressedLowerVf = upperWriteReg;
    }
    summarizeHazards(decoded);
#if defined(PS2X_VU1_FAST_FMAC)
    VU1FmacOps::classify(decoded);
#endif
    decoded.reserved = decoded.upperUsage.reserved || decoded.lowerUsage.reserved;
    decoded.endOrHaltBit = decoded.eBit || decoded.dBit || decoded.tBit;
    {
        // Upper NOP: special group (opcode 0x3C-0x3F), selector 0x2F or 0x30.
        const uint32_t upperOp = decoded.upper & 0x3Fu;
        const uint32_t selector = (decoded.upper & 0x3u) | ((decoded.upper >> 4) & 0x7Cu);
        decoded.upperNop = upperOp >= 0x3Cu && (selector == 0x2Fu || selector == 0x30u);
    }
    decoded.lowerNop = !decoded.iBit && (decoded.lower == 0x00000000u || decoded.lower == 0x8000033Cu);
    return decoded;
}

void VU1Interpreter::rebuildDecodedCodeCache(const uint8_t *vuCode, uint32_t codeSize,
                                             const PS2Memory *memory, uint64_t generation)
{
    const uint32_t pairCount = std::min<uint32_t>(codeSize / 8u, kMaxDecodedPairs);
    for (uint32_t i = 0; i < pairCount; ++i)
        m_decodedCodeCache[i] = decodeInstructionPair(vuCode, i * 8u);

    m_cachedVuCode = vuCode;
    m_cachedMemory = memory;
    m_cachedCodeSize = codeSize;
    m_cachedCodeGeneration = generation;
    m_decodedCodeCacheValid = true;
}

const VU1Interpreter::DecodedInstructionPair &VU1Interpreter::getDecodedInstructionPairForPc(
    const uint8_t *vuCode, uint32_t codeSize, PS2Memory *memory, uint32_t pc)
{
    // The returned reference is only valid until the next call (it either points into the decode
    // cache or at m_fetchedPair).
    if ((pc & 7u) != 0u)
    {
        m_fetchedPair = decodeInstructionPair(vuCode, pc);
        return m_fetchedPair;
    }

    const bool trackedVu1Code = memory != nullptr &&
                                ((m_unit == Unit::VU1 && vuCode == memory->getVU1Code()) ||
                                 (m_unit == Unit::VU0 && vuCode == memory->getVU0Code()));
    if (!trackedVu1Code)
    {
        m_fetchedPair = decodeInstructionPair(vuCode, pc);
        return m_fetchedPair;
    }

    const uint64_t generation = m_unit == Unit::VU1 ? memory->getVU1CodeGeneration() : memory->getVU0CodeGeneration();
    if (!m_decodedCodeCacheValid ||
        m_cachedVuCode != vuCode ||
        m_cachedMemory != memory ||
        m_cachedCodeSize != codeSize ||
        m_cachedCodeGeneration != generation)
    {
        rebuildDecodedCodeCache(vuCode, codeSize, memory, generation);
    }
    const uint32_t pairIndex = pc / 8u;
    if (pairIndex >= kMaxDecodedPairs)
    {
        m_fetchedPair = decodeInstructionPair(vuCode, pc);
        return m_fetchedPair;
    }
    return m_decodedCodeCache[pairIndex];
}

void VU1Interpreter::reportReservedInstruction(bool upper, uint32_t instruction)
{
    RUNTIME_ERROR(
        "[VU" << (m_unit == Unit::VU1 ? "1" : "0")
              << " reserved " << (upper ? "upper" : "lower")
              << "] cycle=" << m_cycle
              << " pc=0x" << std::hex << m_state.pc
              << " instruction=0x" << instruction
              << std::dec << '\n');
    m_stopRequested = true;
}

void VU1Interpreter::execute(uint8_t *vuCode, uint32_t codeSize,
                             uint8_t *vuData, uint32_t dataSize,
                             GS &gs, PS2Memory *memory,
                             uint32_t startPC, uint32_t top, uint32_t itop,
                             uint32_t maxCycles)
{
    resetScheduler();
    m_state.pc = startPC & microAddressMask();
    m_state.ebit = false;
    m_state.haltAfterDelaySlot = false;
    m_state.stoppedByD = false;
    m_state.stoppedByT = false;
    m_state.top = top;
    m_state.itop = itop;
    m_state.branchPending = false;
    m_state.branchTarget = 0;
    m_state.branchDelay = 0;
    m_state.vf[0][0] = 0.0f;
    m_state.vf[0][1] = 0.0f;
    m_state.vf[0][2] = 0.0f;
    m_state.vf[0][3] = 1.0f;
    run(vuCode, codeSize, vuData, dataSize, gs, memory, maxCycles);
}

void VU1Interpreter::resume(uint8_t *vuCode, uint32_t codeSize,
                            uint8_t *vuData, uint32_t dataSize,
                            GS &gs, PS2Memory *memory,
                            uint32_t top, uint32_t itop, uint32_t maxCycles)
{
    m_state.top = top;
    m_state.itop = itop;
    m_state.stoppedByD = false;
    m_state.stoppedByT = false;
    run(vuCode, codeSize, vuData, dataSize, gs, memory, maxCycles);
}

template <bool kPipelined>
bool VU1Interpreter::runPairs(const uint8_t *vuCode, uint32_t codeSize, uint8_t *vuData, uint32_t dataSize,
                              GS &gs, PS2Memory *memory, bool useDecodeCache, uint32_t cachedCodeLimit,
                              uint64_t endCycle, uint64_t pipelinedWindowStart)
{
    (void)pipelinedWindowStart; // only the pipelined instantiation looks at it

    while (m_cycle < endCycle && !m_stopRequested)
    {
        if (m_state.pc + 8u > codeSize)
            break;

        const uint32_t fetchPc = m_state.pc;
        const DecodedInstructionPair &decoded =
            (useDecodeCache && (fetchPc & 7u) == 0u && fetchPc + 8u <= cachedCodeLimit)
                ? m_decodedCodeCache[fetchPc >> 3]
                : getDecodedInstructionPairForPc(vuCode, codeSize, memory, fetchPc);
        if (decoded.reserved)
        {
            reportReservedInstruction(decoded.upperUsage.reserved, decoded.upperUsage.reserved ? decoded.upper : decoded.lower);
            break;
        }

        // Most pairs read registers whose writes already landed, which two mask tests prove; only the
        // others pay for the exact readiness computation.
        if (decoded.needsSpecialReadyCheck || registersBlock(decoded))
        {
            uint64_t readyCycle = calculatePairReadyCycle(decoded);
            while (readyCycle > m_cycle)
            {
                if (readyCycle >= endCycle)
                {
                    // The pair cannot issue before this loop ends: either the budget runs out first or, ahead of
                    // the pipelined-write window, the window begins first (its loop then issues the pair).
                    if constexpr (kPipelined)
                        advanceTo(endCycle);
                    return false;
                }
                advanceTo(readyCycle);
                readyCycle = calculatePairReadyCycle(decoded);
            }
        }

        const uint8_t writtenVi = decoded.viWriteReg;
        int32_t oldVi = 0;
        if (writtenVi != 0u)
            oldVi = m_state.vi[writtenVi];

        // MAC/status/clip events that became visible are applied lazily; an instruction that reads those
        // flags needs them up to date.
        if (decoded.readsFlags)
            syncFlags(m_cycle);

        // Outside the pipelined-write window the VF and ACC results are stored by the instructions
        // themselves and the register boards record when each of them becomes visible to a reader (see
        // m_registerWriteHorizon). Inside it the old values are kept here so the results can be queued.
        bool hasUpperWrite = false;
        bool hasDistinctLowerWrite = false;
        bool hasAccWrite = false;
        VfAccess upperWrite{};
        VfAccess lowerWrite{};
        float oldUpperVf[4];
        float oldLowerVf[4];
        float oldAcc[4];
        if constexpr (kPipelined)
        {
            const bool pipelinedWrites = m_cycle >= pipelinedWindowStart;
            upperWrite = decoded.upperUsage.vfWrite;
            lowerWrite = decoded.lowerUsage.vfWrite;
            hasUpperWrite = pipelinedWrites && upperWrite.reg != 0u;
            hasDistinctLowerWrite =
                pipelinedWrites && lowerWrite.reg != 0u && decoded.suppressedLowerVf != lowerWrite.reg &&
                (upperWrite.reg == 0u || lowerWrite.reg != upperWrite.reg);
            hasAccWrite = pipelinedWrites && decoded.upperUsage.accWrite != 0u;
            if (hasUpperWrite)
                std::memcpy(oldUpperVf, m_state.vf[upperWrite.reg], sizeof(oldUpperVf));
            if (hasDistinctLowerWrite)
                std::memcpy(oldLowerVf, m_state.vf[lowerWrite.reg], sizeof(oldLowerVf));
            if (hasAccWrite)
                std::memcpy(oldAcc, m_state.acc, sizeof(oldAcc));
        }

        // Both halves read the register file as it was before the pair: a lower instruction that reads (or
        // writes) the VF register the upper half writes sees the old contents (the shadow register).
        const bool iBit = decoded.iBit;
        const uint8_t shadowReg = (iBit || decoded.lowerNop) ? 0u : decoded.upperVfShadowReg;
        float oldVf[4];
        if (shadowReg != 0u)
            std::memcpy(oldVf, m_state.vf[shadowReg], sizeof(oldVf));
        if (!decoded.upperNop)
        {
            // Plain FMACs go through the decoded fast executor, everything else through the general one. The FMAC
            // executor is expanded right here: as a function of its own it would save and restore the
            // non-volatile XMM registers (xmm6-xmm15 in the Windows x64 convention) on every pair.
#if defined(PS2X_VU1_FAST_FMAC)
            if (decoded.fmacValid)
                VU1FmacOps::execute(*this, decoded);
            else
#endif
                execUpper(decoded.upper);
        }
        if (iBit)
        {
            float immediate = 0.0f;
            std::memcpy(&immediate, &decoded.lower, sizeof(immediate));
            m_state.i = normalizeOperand(immediate);
        }
        else
        {
            float upperVf[4];
            if (shadowReg != 0u)
            {
                std::memcpy(upperVf, m_state.vf[shadowReg], sizeof(upperVf));
                std::memcpy(m_state.vf[shadowReg], oldVf, sizeof(oldVf));
            }
            if (!decoded.lowerNop && !execLowerHot(decoded.lower, vuData, dataSize))
                execLower(decoded.lower, vuData, dataSize, gs, memory, decoded.upper);
            if (shadowReg != 0u)
                std::memcpy(m_state.vf[shadowReg], upperVf, sizeof(upperVf));
        }

        m_viBranchBackupValid = false;

        if constexpr (kPipelined)
        {
            if (hasUpperWrite)
            {
                float newUpperVf[4];
                std::memcpy(newUpperVf, m_state.vf[upperWrite.reg], sizeof(newUpperVf));
                std::memcpy(m_state.vf[upperWrite.reg], oldUpperVf, sizeof(oldUpperVf));
                const uint32_t latency =
                    decoded.upperUsage.vfLatency != 0u
                        ? decoded.upperUsage.vfLatency
                        : decoded.upperUsage.latency;
                queueVfWrite(upperWrite.reg, upperWrite.lanes, newUpperVf, latency);
            }
            if (hasDistinctLowerWrite)
            {
                float newLowerVf[4];
                std::memcpy(newLowerVf, m_state.vf[lowerWrite.reg], sizeof(newLowerVf));
                std::memcpy(m_state.vf[lowerWrite.reg], oldLowerVf, sizeof(oldLowerVf));
                const uint32_t latency = decoded.lowerUsage.vfLatency != 0u
                                             ? decoded.lowerUsage.vfLatency
                                             : decoded.lowerUsage.latency;
                queueVfWrite(lowerWrite.reg, lowerWrite.lanes, newLowerVf, latency);
            }
            if (hasAccWrite)
            {
                float newAcc[4];
                std::memcpy(newAcc, m_state.acc, sizeof(newAcc));
                std::memcpy(m_state.acc, oldAcc, sizeof(oldAcc));
                // ACC is forwarded to the next upper instruction. Its arithmetic
                // flags still use the normal four-cycle FMAC timeline.
                queueAccWrite(decoded.upperUsage.accWrite, newAcc,
                              kAccForwardLatency);
            }
        }
        if (writtenVi != 0u)
        {
            if (decoded.viWriteLatency == 1u)
            {
                // Visible from the next cycle on, which is before anything can read it: stored at issue.
                // VI registers are 16 bits wide (the write pipeline truncates and sign-extends them). A
                // longer write to the same register still in flight (an ILW) is superseded.
                m_state.vi[writtenVi] = static_cast<int16_t>(m_state.vi[writtenVi]);
                if (m_viWriteValidMask != 0u)
                    m_viLatestWrite[writtenVi] = ++m_nextWriteSequence;
            }
            else
            {
                const int32_t newVi = m_state.vi[writtenVi];
                m_state.vi[writtenVi] = oldVi;
                queueViWrite(writtenVi, newVi, decoded.viWriteLatency);
            }
        }

        if (decoded.writesVf)
            noteRegisterWriteVisibleAt(m_cycle + kFmacLatency);
        if (decoded.viClearMask != 0u)
        {
            // A one-cycle VI write supersedes an older load still in flight to the same register.
            const uint64_t keep = ~static_cast<uint64_t>(decoded.viClearMask);
            m_writeSlots[0][2] &= keep;
            m_writeSlots[1][2] &= keep;
            m_writeSlots[2][2] &= keep;
            m_writeSlots[3][2] &= keep;
        }
        if (writtenVi != 0u && decoded.lowerUsage.delaysNextBranchRead)
            recordViWriteForBranch(writtenVi, oldVi);

#ifdef PS2X_VU1_HAS_SSE2
        _mm_storeu_ps(m_state.vf[0], _mm_set_ps(1.0f, 0.0f, 0.0f, 0.0f));
#else
        m_state.vf[0][0] = 0.0f;
        m_state.vf[0][1] = 0.0f;
        m_state.vf[0][2] = 0.0f;
        m_state.vf[0][3] = 1.0f;
#endif
        m_state.vi[0] = 0;

        uint32_t nextPc = m_state.pc + 8u;
        if (nextPc >= codeSize)
            nextPc = 0u;
        m_state.pc = nextPc;

        if (m_state.branchPending)
        {
            if (m_state.branchDelay == 0u)
            {
                m_state.pc = m_state.branchTarget & microAddressMask();
                m_state.branchPending = false;
            }
            else
            {
                --m_state.branchDelay;
            }
        }

        bool programEnded = false;
        if (decoded.endOrHaltBit || m_state.ebit || m_state.haltAfterDelaySlot)
        {
            const bool dHalt = decoded.dBit && m_state.dBitEnabled;
            const bool tHalt = decoded.tBit && m_state.tBitEnabled;
            const bool haltBit = dHalt || tHalt;
            const bool haltBranch = haltBit && decoded.lowerUsage.pipeline == PipelineBranch;

            if (m_state.haltAfterDelaySlot)
            {
                m_state.stoppedByD = m_pendingHaltD;
                m_state.stoppedByT = m_pendingHaltT;
                programEnded = true;
            }
            else if (m_state.ebit)
                programEnded = true;
            else if (haltBit && !haltBranch)
            {
                m_state.stoppedByD = dHalt;
                m_state.stoppedByT = tHalt;
                programEnded = true;
            }
            else if (decoded.eBit)
                m_state.ebit = true;
            else if (haltBranch)
            {
                m_state.haltAfterDelaySlot = true;
                m_pendingHaltD = dHalt;
                m_pendingHaltT = tHalt;
            }
        }

        advancePairCycle(decoded.writeLanes);
        if (programEnded)
            return true;
    }
    return false;
}

void VU1Interpreter::run(uint8_t *vuCode, uint32_t codeSize,
                         uint8_t *vuData, uint32_t dataSize,
                         GS &gs, PS2Memory *memory, uint32_t maxCycles)
{
    m_activeVuData = vuData;
    m_activeVuDataSize = dataSize;
    m_activeGs = &gs;
    m_activeMemory = memory;

    const int previousRoundingMode = std::fegetround();
    const bool useVuRounding = std::fesetround(FE_TOWARDZERO) == 0;
#if defined(PS2X_VU1_FAST_FMAC)
    // The float-domain FMAC classification needs truncating arithmetic and denormals kept (no FTZ/DAZ).
    m_floatFmacOk = useVuRounding && (_mm_getcsr() & 0x8040u) == 0u;
#endif
    const uint64_t budgetEnd = m_cycle + maxCycles;
    bool programEnded = false;
    // Every cycle boundary (advanceOneCycle) already commits the pipelines that became ready, so a
    // single commit on entry is enough to start from a consistent state.
    if (m_cycle >= m_nextEvent)
        commitReadyPipelines();

    // VF/ACC results are held in the write pipelines only in the last kPipelinedWriteWindow cycles of the
    // budget (so a run that stops on its budget leaves exactly the visible results in the register file);
    // earlier pairs store them at issue. Results a previous budget-limited slice left in the pipelines are
    // stored now when this run starts outside the window, so the two kinds never coexist.
    const uint64_t pipelinedWindowStart = budgetEnd > m_pipelinedWriteWindow ? budgetEnd - m_pipelinedWriteWindow : 0u;
    if (m_cycle < pipelinedWindowStart && (m_vfWriteValidMask | m_accWriteValidMask) != 0u)
        drainPipelinedRegisterWrites();

    // Validate the decode cache once per run instead of once per pair: VU code memory cannot change while
    // this synchronous run executes (only the EE thread writes it, between runs).
    bool useDecodeCache = false;
    if (codeSize >= 8u)
    {
        const DecodedInstructionPair &firstPair = getDecodedInstructionPairForPc(vuCode, codeSize, memory, 0u);
        useDecodeCache = &firstPair == &m_decodedCodeCache[0];
    }
    const uint32_t cachedCodeLimit = std::min<uint32_t>(codeSize, kMaxDecodedPairs * 8u);

    // Before the pipelined-write window the results are stored at issue; inside it they are held back.
    if (m_cycle < pipelinedWindowStart)
    {
        programEnded = runPairs<false>(vuCode, codeSize, vuData, dataSize, gs, memory, useDecodeCache,
                                       cachedCodeLimit, pipelinedWindowStart, pipelinedWindowStart);
    }
    if (!programEnded && !m_stopRequested && m_cycle < budgetEnd)
    {
        programEnded = runPairs<true>(vuCode, codeSize, vuData, dataSize, gs, memory, useDecodeCache,
                                      cachedCodeLimit, budgetEnd, pipelinedWindowStart);
    }

    if (programEnded)
    {
        flushPipelines();
        m_state.ebit = false;
        m_state.haltAfterDelaySlot = false;
        m_pendingHaltD = false;
        m_pendingHaltT = false;
    }
    // Flag events that became visible are applied lazily; the state a run leaves behind has to show them.
    syncFlags(m_cycle);
    m_state.cycles = m_cycle;
    if (useVuRounding && previousRoundingMode != -1)
        std::fesetround(previousRoundingMode);
}
