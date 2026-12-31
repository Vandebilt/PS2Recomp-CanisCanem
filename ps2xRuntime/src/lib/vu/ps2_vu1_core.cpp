#include "runtime/ps2_vu1.h"
#include "runtime/gs/ps2_gif_arbiter.h"
#include "runtime/gs/gs_frontend.h"
#include "runtime/ps2_memory.h"
#include "ps2_vu1_detail.h"
#include "ps2_vu1_ops.h"
#include "ps2_vu1_program.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cfenv>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <limits>
#include <vector>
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
    VU1FmacOps::addVfRead(usage, reg, lanes);
}

void VU1Interpreter::addVfWrite(InstructionUsage &usage, uint8_t reg, uint8_t lanes)
{
    VU1FmacOps::addVfWrite(usage, reg, lanes);
}

uint8_t VU1Interpreter::vfReadLanes(const InstructionUsage &usage, uint8_t reg)
{
    return VU1FmacOps::vfReadLanes(usage, reg);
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
        prLo = _mm_mul_pd(vsLo, bLo); // classifies the product for the sticky flags
        prHi = _mm_mul_pd(vsHi, bHi);
        productSum = true;
        // The multiplier hands the adder a single-precision product: truncated, and zero when it underflows. The
        // result and its flags describe the sum of that value and ACC.
        const __m128 term = vuNormalizeFour(_mm_mul_ps(vsv, bv));
        const __m128d accLo = _mm_cvtps_pd(accv);
        const __m128d accHi = _mm_cvtps_pd(_mm_movehl_ps(accv, accv));
        const __m128d termLo = _mm_cvtps_pd(term);
        const __m128d termHi = _mm_cvtps_pd(_mm_movehl_ps(term, term));
        if (op == FmacOp::Msub)
        {
            res = _mm_sub_ps(accv, term);
            exLo = _mm_sub_pd(accLo, termLo);
            exHi = _mm_sub_pd(accHi, termHi);
        }
        else
        {
            res = _mm_add_ps(accv, term);
            exLo = _mm_add_pd(accLo, termLo);
            exHi = _mm_add_pd(accHi, termHi);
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
            const float term = normalizeOperand(vs[c] * bv);
            result[c] = a + term;
            product[c] = static_cast<long double>(vs[c]) * static_cast<long double>(bv);
            exact[c] = static_cast<long double>(a) + static_cast<long double>(term);
        }
        break;
    case FmacOp::Msub:
        for (uint32_t c = 0; c < 4u; ++c)
        {
            const float bv = b[c * bStride];
            const float a = normalizeOperand(acc[c]);
            const float term = normalizeOperand(vs[c] * bv);
            result[c] = a - term;
            product[c] = static_cast<long double>(vs[c]) * static_cast<long double>(bv);
            exact[c] = static_cast<long double>(a) - static_cast<long double>(term);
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
            const float term = normalizeOperand(left * right);
            result[c] = a - term;
            exact[c] = static_cast<long double>(a) - static_cast<long double>(term);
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

void VU1Interpreter::advanceOneCycle()
{
    // run() publishes the cycle count in m_state.cycles when it returns.
    m_writeSlots[m_cycle & 3u] = {}; // nothing issued in this cycle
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

void VU1Interpreter::summarizeHazards(DecodedInstructionPair &decoded)
{
    VU1FmacOps::summarizeHazards(decoded);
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

VU1Interpreter::InstructionUsage VU1Interpreter::decodeUpperUsage(uint32_t upper) const
{
    return VU1FmacOps::decodeUpperUsage(upper);
}

VU1Interpreter::InstructionUsage VU1Interpreter::decodeLowerUsage(uint32_t lower) const
{
    return VU1FmacOps::decodeLowerUsage(lower, m_unit == Unit::VU0);
}

VU1Interpreter::DecodedInstructionPair VU1Interpreter::decodeInstructionPair(const uint8_t *vuCode, uint32_t pc) const
{
    uint32_t lower = 0;
    uint32_t upper = 0;
    std::memcpy(&lower, vuCode + pc, sizeof(lower));
    std::memcpy(&upper, vuCode + pc + sizeof(lower), sizeof(upper));
    return VU1FmacOps::decodePair(lower, upper, m_unit == Unit::VU0);
}

// ---- Microprograms translated ahead of time (ps2_vu1_program.h, tools/vu1gen.py) -------------------------------------
// The generated sources define vu1RegisterGeneratedPrograms(); without them the weak default does nothing and every
// program runs in the interpreter. The programs whose code is in micro memory are looked up once per upload of microcode.
#if defined(_MSC_VER)
extern "C" void vu1RegisterGeneratedPrograms();
extern "C" void vu1RegisterGeneratedProgramsNone() {}
#pragma comment(linker, "/alternatename:vu1RegisterGeneratedPrograms=vu1RegisterGeneratedProgramsNone")
#else
extern "C" __attribute__((weak)) void vu1RegisterGeneratedPrograms();
#endif

uint64_t vu1CodeHash(const uint8_t *code, const VU1TranslatedProgram::Range *ranges, uint32_t count)
{
    uint64_t hash = 0x9E3779B97F4A7C15ull;
    for (uint32_t i = 0u; i < count; ++i)
    {
        for (uint32_t offset = ranges[i].begin; offset < ranges[i].end; offset += 8u)
        {
            uint64_t word = 0;
            std::memcpy(&word, code + offset, sizeof(word));
            hash = (hash ^ word) * 0xFF51AFD7ED558CCDull;
            hash ^= hash >> 32;
        }
    }
    return hash;
}

namespace
{
    // Those that are added do not move the others, which are pointed at.
    std::deque<VU1TranslatedProgram> &translatedPrograms()
    {
        static std::deque<VU1TranslatedProgram> programs;
        return programs;
    }

    // Programs present in the micro memory of each interpreter object. The association lives here (not in the class) so that
    // the public header does not depend on the generated code; there is one VU1 per PS2 and a handful in the tests.
    struct TranslatedSlot
    {
        const void *owner = nullptr;
        const uint8_t *code = nullptr;
        uint64_t generation = 0u;
        uint32_t count = 0u;
        std::array<const VU1TranslatedProgram *, 4> programs{};
        bool readsStatus = true;
    };

    // Whether an instruction anywhere in micro memory looks at the status register or sets it: FSEQ, FSSET, FSAND, FSOR.
    // PS2X_VU1_STRICT_STICKY is for the comparisons with the interpreter, which look at that register too.
    bool readsStatusRegister(const uint8_t *code, uint32_t codeSize)
    {
#if defined(PS2X_VU1_STRICT_STICKY)
        (void)code;
        (void)codeSize;
        return true;
#else
        for (uint32_t offset = 0u; offset + 8u <= codeSize; offset += 8u)
        {
            uint32_t words[2]; // lower, upper
            std::memcpy(words, code + offset, sizeof(words));
            if ((words[0] >> 27u) == (0x14u >> 2u) && (words[1] >> 31u) == 0u)
                return true;
        }
        return false;
#endif
    }
    std::array<TranslatedSlot, 8> g_translatedSlots{};
    // Interpreters on different threads (the tests have several) must not pick the same slot.
    std::atomic<uint32_t> g_translatedSlotCursor{0};

    // PS2X_VU1_COMPILED=0 runs everything in the interpreter; PS2X_VU1_COMPILED_LOG=1 reports the programs found, the micro
    // memory images that have none, and how the runs were executed.
    bool translatedProgramsEnabled()
    {
        static const bool enabled = []
        {
            const char *value = std::getenv("PS2X_VU1_COMPILED");
            return !(value != nullptr && value[0] == '0');
        }();
        return enabled;
    }

    bool translatedProgramsLogged()
    {
        static const bool logged = std::getenv("PS2X_VU1_COMPILED_LOG") != nullptr;
        return logged;
    }

    void ensureGeneratedProgramsRegistered()
    {
        static const bool registered = []
        {
#if defined(_MSC_VER)
            vu1RegisterGeneratedPrograms();
#else
            if (vu1RegisterGeneratedPrograms != nullptr)
                vu1RegisterGeneratedPrograms();
#endif
            return true;
        }();
        (void)registered;
    }

    // Each micro memory image is reported once.
    void logImage(const uint8_t *code, uint32_t codeSize, const TranslatedSlot &found)
    {
        static std::vector<uint64_t> seen;
        const VU1TranslatedProgram::Range all{0u, static_cast<uint16_t>(codeSize)};
        const uint64_t hash = vu1CodeHash(code, &all, 1u);
        if (std::find(seen.begin(), seen.end(), hash) != seen.end())
            return;
        seen.push_back(hash);
        std::fprintf(stderr, "[vu1-compiled] micro memory image %016llx:", static_cast<unsigned long long>(hash));
        for (uint32_t i = 0u; i < found.count; ++i)
            std::fprintf(stderr, " %s", found.programs[i]->name);
        std::fprintf(stderr, "%s\n", found.count == 0u ? " no translated program (interpreter)" : "");
    }

    // One word out of every seventeen of the micro memory.
    uint64_t glanceAt(const uint8_t *code)
    {
        uint64_t hash = 0x9E3779B97F4A7C15ull;
        for (uint32_t offset = 0u; offset < VU1FmacOps::kProgramCodeSize; offset += 17u * 8u)
        {
            uint64_t word = 0u;
            std::memcpy(&word, code + offset, sizeof(word));
            hash = (hash ^ word) * 0xFF51AFD7ED558CCDull;
            hash ^= hash >> 32;
        }
        return hash;
    }

    void attachTranslatedPrograms(const void *owner, const uint8_t *code, uint32_t codeSize, uint64_t generation)
    {
        ensureGeneratedProgramsRegistered();
        TranslatedSlot found{owner, code, generation, 0u, {}, true};
        if (codeSize == VU1FmacOps::kProgramCodeSize && translatedProgramsEnabled())
        {
            const auto holds = [code](const VU1TranslatedProgram &program) { return vu1CodeHash(code, program.code, program.codeRanges) == program.codeHash; };
            // The game changes of program dozens of times per picture. A few words of the memory say which one it was the last time that
            // it looked like this, and then only that one is read whole.
            struct Glance
            {
                uint64_t seen = 0u;
                const VU1TranslatedProgram *program = nullptr;
            };
            thread_local std::array<Glance, 64> t_glances;
            const uint64_t seen = glanceAt(code);
            Glance &glance = t_glances[seen % t_glances.size()];
            if (glance.program != nullptr && glance.seen == seen && holds(*glance.program))
                found.programs[found.count++] = glance.program;
            else
            {
                for (const VU1TranslatedProgram &program : translatedPrograms())
                {
                    if (found.count < found.programs.size() && holds(program))
                        found.programs[found.count++] = &program;
                }
                if (found.count == 1u)
                    glance = {seen, found.programs[0]};
            }
            found.readsStatus = found.count != 0u && readsStatusRegister(code, codeSize);
            if (translatedProgramsLogged())
                logImage(code, codeSize, found);
        }
        TranslatedSlot *slot = nullptr;
        for (TranslatedSlot &candidate : g_translatedSlots)
        {
            if (candidate.owner == owner)
            {
                slot = &candidate;
                break;
            }
        }
        if (slot == nullptr)
            slot = &g_translatedSlots[g_translatedSlotCursor.fetch_add(1u, std::memory_order_relaxed) % g_translatedSlots.size()];
        *slot = found;
    }

    // The program in micro memory that can start at `pc`.
    const VU1TranslatedProgram *findTranslatedProgram(const void *owner, const uint8_t *code, uint32_t codeSize, uint64_t generation, uint32_t pc, bool &readsStatus)
    {
        const auto current = [&]() -> const TranslatedSlot *
        {
            for (const TranslatedSlot &slot : g_translatedSlots)
            {
                if (slot.owner == owner)
                    return slot.code == code && slot.generation == generation ? &slot : nullptr;
            }
            return nullptr;
        };
        const TranslatedSlot *slot = current();
        if (slot == nullptr)
        {
            attachTranslatedPrograms(owner, code, codeSize, generation);
            slot = current();
        }
        readsStatus = slot == nullptr || slot->readsStatus;
        for (uint32_t i = 0u; slot != nullptr && i < slot->count; ++i)
        {
            const VU1TranslatedProgram &program = *slot->programs[i];
            if (std::find(program.entries, program.entries + program.entryCount, pc) != program.entries + program.entryCount)
                return &program;
        }
        return nullptr;
    }

    // How the runs of VU1 were executed. Interpreters on different threads (only the tests have them) may lose a count.
    VU1TranslatedCounters g_translatedCounters;

    void countRun(bool found, bool entered, bool ended)
    {
        VU1TranslatedCounters &c = g_translatedCounters;
        ++(!found ? c.missing : !entered ? c.refused : ended ? c.whole : c.left);
        const uint64_t runs = c.missing + c.refused + c.whole + c.left;
        if (runs % 100000u == 0u && translatedProgramsLogged())
            std::fprintf(stderr, "[vu1-compiled] of %llu runs: %llu translated, %llu left halfway, %llu refused (state), %llu without a translation\n",
                         static_cast<unsigned long long>(runs), static_cast<unsigned long long>(c.whole), static_cast<unsigned long long>(c.left),
                         static_cast<unsigned long long>(c.refused), static_cast<unsigned long long>(c.missing));
    }
}

const VU1TranslatedCounters &vu1TranslatedCounters()
{
    return g_translatedCounters;
}

void vu1RegisterTranslatedProgram(const VU1TranslatedProgram &program)
{
    translatedPrograms().push_back(program);
}

void VU1Interpreter::rebuildDecodedCodeCache(const uint8_t *vuCode, uint32_t codeSize,
                                             const PS2Memory *memory, uint64_t generation)
{
    const uint32_t pairCount = std::min<uint32_t>(codeSize / 8u, kMaxDecodedPairs);
    const bool anyDecoded = m_decodedCodeCacheValid && m_cachedCodeSize == codeSize;
    for (uint32_t i = 0; i < pairCount; ++i)
    {
        // An upload usually replaces a part of the memory. What a pair decodes to depends on its two words alone.
        uint32_t words[2];
        std::memcpy(words, vuCode + i * 8u, sizeof(words));
        if (!anyDecoded || m_decodedCodeCache[i].lower != words[0] || m_decodedCodeCache[i].upper != words[1])
            m_decodedCodeCache[i] = decodeInstructionPair(vuCode, i * 8u);
    }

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
        const VU1FmacOps::PairStatus status = VU1FmacOps::issue<kPipelined>(
            *this, decoded, vuData, dataSize, codeSize, gs, memory, endCycle, pipelinedWindowStart);
        if (status == VU1FmacOps::PairStatus::Issued)
            continue;
        return status == VU1FmacOps::PairStatus::ProgramEnded;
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
    // The float-domain FMAC classification needs truncating arithmetic and denormals kept (no FTZ/DAZ): it tells an
    // underflow from a zero by the value.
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

#if defined(PS2X_VU1_TRANSLATED)
    // A program translated ahead of time runs to its end, or hands the exact state back to the loops below.
    if (useVuRounding && m_unit == Unit::VU1 && memory != nullptr && vuCode == memory->getVU1Code() && dataSize == VU1FmacOps::kProgramDataSize)
    {
        bool readsStatus = true;
        const VU1TranslatedProgram *program = findTranslatedProgram(this, vuCode, codeSize, memory->getVU1CodeGeneration(), m_state.pc, readsStatus);
        const bool enter = program != nullptr && m_cycle + program->reach < pipelinedWindowStart && VU1Program::canEnter(*this, readsStatus);
        if (enter)
            programEnded = VU1Program::run(*this, *program, vuData, static_cast<uint32_t>(pipelinedWindowStart - m_cycle));
        countRun(program != nullptr, enter, programEnded);
    }
#endif

    // Validate the decode cache once per run instead of once per pair: VU code memory cannot change while this synchronous
    // run executes (only the thread that runs VIF1 writes it, between runs). Programs translated ahead of time never need it.
    bool useDecodeCache = false;
    if (!programEnded && codeSize >= 8u)
    {
        const DecodedInstructionPair &firstPair = getDecodedInstructionPairForPc(vuCode, codeSize, memory, 0u);
        useDecodeCache = &firstPair == &m_decodedCodeCache[0];
    }
    const uint32_t cachedCodeLimit = std::min<uint32_t>(codeSize, kMaxDecodedPairs * 8u);

    // Before the pipelined-write window the results are stored at issue; inside it they are held back.
    if (!programEnded && m_cycle < pipelinedWindowStart)
    {
        programEnded = runPairs<false>(vuCode, codeSize, vuData, dataSize, gs, memory, useDecodeCache, cachedCodeLimit,
                                       pipelinedWindowStart, pipelinedWindowStart);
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
