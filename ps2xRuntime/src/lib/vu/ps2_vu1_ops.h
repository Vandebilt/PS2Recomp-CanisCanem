#ifndef PS2_VU1_OPS_H
#define PS2_VU1_OPS_H

// Decodificacion constexpr de los pares de la VU1 y ejecutor FMAC de punto flotante (VU1FmacOps, el unico
// "friend" de VU1Interpreter). Vive en un encabezado para que los programas generados (ver
// tools/vu1gen.py) puedan evaluar en tiempo de compilacion el par decodificado de cada instruccion y
// el compilador lo pliegue en el cuerpo del par.

#include "ps2_vu1_detail.h"

#include <array>
#include <bit>
#include <cstdint>

#if defined(PS2X_VU1_FAST_FMAC)
namespace vu1ops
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

namespace vu1ops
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

using namespace vu1ops;
#endif

struct VU1FmacOps
{
    using InstructionUsage = VU1Interpreter::InstructionUsage;
    using DecodedInstructionPair = VU1Interpreter::DecodedInstructionPair;
    using VfAccess = VU1Interpreter::VfAccess;
    static constexpr uint32_t kFmacLatency = VU1Interpreter::kFmacLatency;
    static constexpr VU1Interpreter::Pipeline PipelineNone = VU1Interpreter::PipelineNone;
    static constexpr VU1Interpreter::Pipeline PipelineFmac = VU1Interpreter::PipelineFmac;
    static constexpr VU1Interpreter::Pipeline PipelineLsu = VU1Interpreter::PipelineLsu;
    static constexpr VU1Interpreter::Pipeline PipelineFdiv = VU1Interpreter::PipelineFdiv;
    static constexpr VU1Interpreter::Pipeline PipelineEfu = VU1Interpreter::PipelineEfu;
    static constexpr VU1Interpreter::Pipeline PipelineIalu = VU1Interpreter::PipelineIalu;
    static constexpr VU1Interpreter::Pipeline PipelineBranch = VU1Interpreter::PipelineBranch;
    static constexpr VU1Interpreter::Pipeline PipelineXgkick = VU1Interpreter::PipelineXgkick;

    static constexpr uint8_t laneForComponent(uint32_t component)
    {
        return static_cast<uint8_t>(1u << (3u - component));
    }

    // ------------------------------------------------------------------ decodificacion (constexpr)
static constexpr void addVfRead(InstructionUsage &usage, uint8_t reg, uint8_t lanes)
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

static constexpr void addVfWrite(InstructionUsage &usage, uint8_t reg, uint8_t lanes)
{
    if (reg == 0u || lanes == 0u)
        return;
    if (usage.vfWrite.reg == 0u)
        usage.vfWrite = {reg, lanes};
    else if (usage.vfWrite.reg == reg)
        usage.vfWrite.lanes |= lanes;
}

static constexpr uint8_t vfReadLanes(const InstructionUsage &usage, uint8_t reg)
{
    for (uint32_t index = 0; index < usage.vfReadCount; ++index)
    {
        if (usage.vfRead[index].reg == reg)
            return usage.vfRead[index].lanes;
    }
    return 0u;
}


    // Sets the lanes of VF register `reg` selected by `lanes` (x in bit 3 ... w in bit 0) in a register board.
    static constexpr void addVfLanesToBoard(std::array<uint64_t, 3> &board, uint8_t reg, uint8_t lanes)
    {
        uint32_t nibble = 0u;
        for (uint32_t component = 0; component < 4u; ++component)
        {
            if ((lanes & laneForComponent(component)) != 0u)
                nibble |= 1u << component;
        }
        board[reg >> 4] |= static_cast<uint64_t>(nibble) << ((reg & 15u) * 4u);
    }

// Merges the register reads and writes of both halves of a pair into the lane boards the scheduler tests.
static constexpr void summarizeHazards(DecodedInstructionPair &decoded)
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


static constexpr InstructionUsage decodeUpperUsage(uint32_t upper)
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

static constexpr InstructionUsage decodeLowerUsage(uint32_t lower, bool vu0)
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
        if (vu0)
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
        if (vu0)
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
        if (vu0)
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
        if (vu0)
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

static constexpr DecodedInstructionPair decodePair(uint32_t lower, uint32_t upper, bool vu0)
{
    DecodedInstructionPair decoded;
    decoded.lower = lower;
    decoded.upper = upper;
    decoded.iBit = (decoded.upper & 0x80000000u) != 0u;
    decoded.eBit = (decoded.upper & 0x40000000u) != 0u;
    decoded.mBit = (decoded.upper & 0x20000000u) != 0u;
    decoded.dBit = (decoded.upper & 0x10000000u) != 0u;
    decoded.tBit = (decoded.upper & 0x08000000u) != 0u;
    decoded.upperUsage = decodeUpperUsage(decoded.upper);
    if (!decoded.iBit)
        decoded.lowerUsage = decodeLowerUsage(decoded.lower, vu0);

    if ((decoded.lowerUsage.viWrite & 0xFFFEu) != 0u)
    {
        decoded.viWriteReg = static_cast<uint8_t>(std::countr_zero(static_cast<uint32_t>(decoded.lowerUsage.viWrite) & 0xFFFEu));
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
    classify(decoded);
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


    // Common lower instructions (loads and stores, the integer ALU, simple branches and the flag reads), forced
    // inline so that a pair whose lower word is a constant folds to the one case that applies. Returns true when
    // `instr` was one of them and has been executed; execLower handles everything else.
    static PS2X_VU1_FORCEINLINE bool lowerHot(VU1Interpreter &vu, uint32_t instr, uint8_t *vuData, uint32_t dataSize)
    {
        const uint32_t pcMask = vu.microAddressMask();
        switch ((instr >> 25) & 0x7Fu)
        {
        case 0x00: // LQ (Load Quadword from VU data memory)
        {
            uint8_t it = FT(instr);  // VF destination
            uint8_t is = VIS(instr); // VI base
            uint8_t dest = (instr >> 21) & 0xF;
            int16_t imm = IMM11(instr);
            uint32_t addr = ((uint32_t)(int32_t)(vu.m_state.vi[is] + imm)) * 16u;
            addr &= (dataSize - 1);
            if (addr + 16 <= dataSize)
            {
                float tmp[4];
                std::memcpy(tmp, vuData + addr, 16);
                vu.applyDest(vu.m_state.vf[it], tmp, dest);
            }
            return true;
        }
        case 0x01: // SQ (Store Quadword to VU data memory)
        {
            uint8_t is = FS(instr);  // VF source
            uint8_t it = VIT(instr); // VI base
            uint8_t dest = (instr >> 21) & 0xF;
            int16_t imm = IMM11(instr);
            uint32_t addr = ((uint32_t)(int32_t)(vu.m_state.vi[it] + imm)) * 16u;
            addr &= (dataSize - 1);
            if (addr + 16 <= dataSize)
                vuStoreMasked(vuData + addr, vu.m_state.vf[is], dest);
            return true;
        }
        case 0x08: // IADDIU
        {
            uint8_t it = VIT(instr);
            uint8_t is = VIS(instr);
            int16_t imm = (int16_t)(instr & 0x7FF) | ((instr >> 10) & 0x7800);
            if (it != 0)
                vu.m_state.vi[it] = (int16_t)(vu.m_state.vi[is] + imm);
            return true;
        }
        case 0x09: // ISUBIU
        {
            uint8_t it = VIT(instr);
            uint8_t is = VIS(instr);
            int16_t imm = (int16_t)(instr & 0x7FF) | ((instr >> 10) & 0x7800);
            if (it != 0)
                vu.m_state.vi[it] = (int16_t)(vu.m_state.vi[is] - imm);
            return true;
        }
        case 0x10: // FCEQ
        {
            uint32_t imm24 = instr & 0xFFFFFF;
            if (1 != 0)
                vu.m_state.vi[1] = ((vu.m_state.clip & 0xFFFFFF) == imm24) ? 1 : 0;
            return true;
        }
        case 0x12: // FCAND
        {
            uint32_t imm24 = instr & 0xFFFFFF;
            if (1 != 0)
                vu.m_state.vi[1] = ((vu.m_state.clip & imm24) != 0) ? 1 : 0;
            return true;
        }
        case 0x13: // FCOR
        {
            uint32_t imm24 = instr & 0xFFFFFF;
            if (1 != 0)
                vu.m_state.vi[1] = ((vu.m_state.clip | imm24) == 0xFFFFFF) ? 1 : 0;
            return true;
        }
        case 0x14: // FSEQ
        {
            const uint8_t it = VIT(instr);
            const uint16_t imm12 = static_cast<uint16_t>((((instr >> 21) & 0x1u) << 11) | (instr & 0x7FFu));
            if (it != 0)
                vu.m_state.vi[it] = ((vu.m_state.status & 0xFFFu) == imm12) ? 1 : 0;
            return true;
        }
        case 0x16: // FSAND
        {
            const uint8_t it = VIT(instr);
            const uint16_t imm12 = static_cast<uint16_t>((((instr >> 21) & 0x1u) << 11) | (instr & 0x7FFu));
            if (it != 0)
                vu.m_state.vi[it] = static_cast<int32_t>((vu.m_state.status & 0xFFFu) & imm12);
            return true;
        }
        case 0x17: // FSOR
        {
            const uint8_t it = VIT(instr);
            const uint16_t imm12 = static_cast<uint16_t>((((instr >> 21) & 0x1u) << 11) | (instr & 0x7FFu));
            if (it != 0)
                vu.m_state.vi[it] = static_cast<int32_t>((vu.m_state.status & 0xFFFu) | imm12);
            return true;
        }
        case 0x18: // FMEQ
        {
            uint8_t it = VIT(instr);
            uint8_t is = VIS(instr);
            if (it != 0)
                vu.m_state.vi[it] = ((vu.m_state.mac & 0xFFFF) == (uint32_t)(uint16_t)vu.m_state.vi[is]) ? 1 : 0;
            return true;
        }
        case 0x1A: // FMAND
        {
            uint8_t it = VIT(instr);
            uint8_t is = VIS(instr);
            if (it != 0)
                vu.m_state.vi[it] = (int32_t)(vu.m_state.mac & (uint32_t)(uint16_t)vu.m_state.vi[is]);
            return true;
        }
        case 0x1B: // FMOR
        {
            uint8_t it = VIT(instr);
            uint8_t is = VIS(instr);
            if (it != 0)
                vu.m_state.vi[it] = (int32_t)(vu.m_state.mac | (uint32_t)(uint16_t)vu.m_state.vi[is]);
            return true;
        }
        case 0x1C: // FCGET
        {
            const uint8_t it = VIT(instr);
            if (it != 0)
                vu.m_state.vi[it] = static_cast<int32_t>(vu.m_state.clip & 0x0FFFu);
            return true;
        }
        case 0x20: // B (unconditional branch)
        {
            int16_t imm = IMM11(instr);
            uint32_t target = (vu.m_state.pc + 8 + imm * 8) & pcMask;
            vu.m_state.branchPending = true;
            vu.m_state.branchTarget = target;
            vu.m_state.branchDelay = 1;
            return true;
        }
        case 0x28: // IBEQ
        {
            uint8_t it = VIT(instr);
            uint8_t is = VIS(instr);
            int16_t imm = IMM11(instr);
            if ((int16_t)vu.readBranchVi(is) == (int16_t)vu.readBranchVi(it))
            {
                uint32_t target = (vu.m_state.pc + 8 + imm * 8) & pcMask;
                vu.m_state.branchPending = true;
                vu.m_state.branchTarget = target;
                vu.m_state.branchDelay = 1;
            }
            return true;
        }
        case 0x29: // IBNE
        {
            uint8_t it = VIT(instr);
            uint8_t is = VIS(instr);
            int16_t imm = IMM11(instr);
            if ((int16_t)vu.readBranchVi(is) != (int16_t)vu.readBranchVi(it))
            {
                uint32_t target = (vu.m_state.pc + 8 + imm * 8) & pcMask;
                vu.m_state.branchPending = true;
                vu.m_state.branchTarget = target;
                vu.m_state.branchDelay = 1;
            }
            return true;
        }
        case 0x2C: // IBLTZ
        {
            uint8_t is = VIS(instr);
            int16_t imm = IMM11(instr);
            if ((int16_t)vu.readBranchVi(is) < 0)
            {
                uint32_t target = (vu.m_state.pc + 8 + imm * 8) & pcMask;
                vu.m_state.branchPending = true;
                vu.m_state.branchTarget = target;
                vu.m_state.branchDelay = 1;
            }
            return true;
        }
        case 0x2D: // IBGTZ
        {
            uint8_t is = VIS(instr);
            int16_t imm = IMM11(instr);
            if ((int16_t)vu.readBranchVi(is) > 0)
            {
                uint32_t target = (vu.m_state.pc + 8 + imm * 8) & pcMask;
                vu.m_state.branchPending = true;
                vu.m_state.branchTarget = target;
                vu.m_state.branchDelay = 1;
            }
            return true;
        }
        case 0x2E: // IBLEZ
        {
            uint8_t is = VIS(instr);
            int16_t imm = IMM11(instr);
            if ((int16_t)vu.readBranchVi(is) <= 0)
            {
                uint32_t target = (vu.m_state.pc + 8 + imm * 8) & pcMask;
                vu.m_state.branchPending = true;
                vu.m_state.branchTarget = target;
                vu.m_state.branchDelay = 1;
            }
            return true;
        }
        case 0x2F: // IBGEZ
        {
            uint8_t is = VIS(instr);
            int16_t imm = IMM11(instr);
            if ((int16_t)vu.readBranchVi(is) >= 0)
            {
                uint32_t target = (vu.m_state.pc + 8 + imm * 8) & pcMask;
                vu.m_state.branchPending = true;
                vu.m_state.branchTarget = target;
                vu.m_state.branchDelay = 1;
            }
            return true;
        }

        case 0x40:
        {
            const uint8_t funct = instr & 0x3Fu;
            const uint8_t vfT = FT(instr);
            const uint8_t vfS = FS(instr);
            const uint8_t viT = VIT(instr);
            const uint8_t viS = VIS(instr);
            const uint8_t viD = VID(instr);
            const uint8_t dest = (instr >> 21) & 0xF;

            switch (funct)
            {
            case 0x30: // IADD
                if (viD != 0)
                    vu.m_state.vi[viD] = (int16_t)(vu.m_state.vi[viS] + vu.m_state.vi[viT]);
                return true;
            case 0x31: // ISUB
                if (viD != 0)
                    vu.m_state.vi[viD] = (int16_t)(vu.m_state.vi[viS] - vu.m_state.vi[viT]);
                return true;
            case 0x32: // IADDI
            {
                int16_t imm5 = (int16_t)((int32_t)((instr >> 6) & 0x1F) << 27 >> 27);
                if (viT != 0)
                    vu.m_state.vi[viT] = (int16_t)(vu.m_state.vi[viS] + imm5);
                return true;
            }
            case 0x34: // IAND
                if (viD != 0)
                    vu.m_state.vi[viD] = vu.m_state.vi[viS] & vu.m_state.vi[viT];
                return true;
            case 0x35: // IOR
                if (viD != 0)
                    vu.m_state.vi[viD] = vu.m_state.vi[viS] | vu.m_state.vi[viT];
                return true;

            case 0x3C:
            case 0x3D:
            case 0x3E:
            case 0x3F:
            {
                // Dobie decodes this as (instr & 3) | ((instr >> 4) & 0x7C).
                const uint8_t funct2 = (uint8_t)((instr & 0x3u) | ((instr >> 4) & 0x7Cu));
                switch (funct2)
                {
                case 0x30: // MOVE
                {
                    float tmp[4];
                    std::memcpy(tmp, vu.m_state.vf[vfS], 16);
                    vu.applyDest(vu.m_state.vf[vfT], tmp, dest);
                    return true;
                }
                case 0x31: // MR32 (rotate right by 32 bits = shift xyzw -> yzwx)
                {
                    float tmp[4] = {vu.m_state.vf[vfS][1], vu.m_state.vf[vfS][2], vu.m_state.vf[vfS][3], vu.m_state.vf[vfS][0]};
                    vu.applyDest(vu.m_state.vf[vfT], tmp, dest);
                    return true;
                }
                case 0x34: // LQI (Load Quadword, post-increment)
                {
                    uint32_t addr = ((uint32_t)(uint16_t)vu.m_state.vi[viS]) * 16u;
                    addr &= (dataSize - 1);
                    if (addr + 16 <= dataSize)
                    {
                        float tmp[4];
                        std::memcpy(tmp, vuData + addr, 16);
                        vu.applyDest(vu.m_state.vf[vfT], tmp, dest);
                    }
                    if (viS != 0)
                        vu.m_state.vi[viS] = (int16_t)(vu.m_state.vi[viS] + 1);
                    return true;
                }
                case 0x35: // SQI (Store Quadword, post-increment)
                {
                    uint32_t addr = ((uint32_t)(uint16_t)vu.m_state.vi[viT]) * 16u;
                    addr &= (dataSize - 1);
                    if (addr + 16 <= dataSize)
                        vuStoreMasked(vuData + addr, vu.m_state.vf[vfS], dest);
                    if (viT != 0)
                        vu.m_state.vi[viT] = (int16_t)(vu.m_state.vi[viT] + 1);
                    return true;
                }
                case 0x36: // LQD (Load Quadword, pre-decrement)
                {
                    if (viS != 0)
                        vu.m_state.vi[viS] = (int16_t)(vu.m_state.vi[viS] - 1);
                    uint32_t addr = ((uint32_t)(uint16_t)vu.m_state.vi[viS]) * 16u;
                    addr &= (dataSize - 1);
                    if (addr + 16 <= dataSize)
                    {
                        float tmp[4];
                        std::memcpy(tmp, vuData + addr, 16);
                        vu.applyDest(vu.m_state.vf[vfT], tmp, dest);
                    }
                    return true;
                }
                case 0x37: // SQD (Store Quadword, pre-decrement)
                {
                    if (viT != 0)
                        vu.m_state.vi[viT] = (int16_t)(vu.m_state.vi[viT] - 1);
                    uint32_t addr = ((uint32_t)(uint16_t)vu.m_state.vi[viT]) * 16u;
                    addr &= (dataSize - 1);
                    if (addr + 16 <= dataSize)
                        vuStoreMasked(vuData + addr, vu.m_state.vf[vfS], dest);
                    return true;
                }
                default:
                    return false;
                }
            }
            default:
                return false;
            }
        }
        default:
            return false;
        }
    }

    enum class PairStatus : uint8_t
    {
        Issued,       // the pair issued; the next one may follow
        ProgramEnded, // the pair issued and ended the program
        NotIssued,    // the pair cannot issue before endCycle (nothing changed but the cycle counter)
        Stopped,      // a reserved encoding stopped the run
        Boundary      // generated code only: the pair issued but the chain of pairs of the block ends here
    };

    static constexpr uint32_t kProgramCodeSize = 0x4000u; // VU1 micro memory, the size generated programs are made for
    static constexpr uint32_t kProgramDataSize = 0x4000u; // VU1 data memory

    // What a generated block needs besides the interpreter: the VU data memory of the run, the GS / memory sinks and
    // the cycle at which the run has to hand back to the dispatcher.
    struct BlockCtx
    {
        uint8_t *vuData;
        GS *gs;
        PS2Memory *memory;
        uint64_t endCycle;
    };

    template <bool kSpecialized>
    static PS2X_VU1_FORCEINLINE bool lowerHotDispatch(VU1Interpreter &vu, uint32_t instr, uint8_t *vuData, uint32_t dataSize)
    {
        if constexpr (kSpecialized)
            return lowerHot(vu, instr, vuData, dataSize);
        else
            return vu.execLowerHot(instr, vuData, dataSize);
    }

    // One iteration of the pair loop, shared by the interpreter (kSpecialized false, `decoded` read from the decode
    // cache) and by generated programs (kSpecialized true, `decoded` a constexpr object the compiler folds). Issues
    // the pair at vu.m_state.pc, advances the PC and the cycle counter.
    template <bool kPipelined, bool kSpecialized>
    static PS2X_VU1_FORCEINLINE PairStatus issue(VU1Interpreter &vu, const DecodedInstructionPair &decoded, uint8_t *vuData,
                                                 uint32_t dataSize, uint32_t codeSize, GS &gs, PS2Memory *memory,
                                                 uint64_t endCycle, uint64_t pipelinedWindowStart)
    {
        (void)pipelinedWindowStart; // only the pipelined instantiation looks at it
        if (decoded.reserved)
        {
            vu.reportReservedInstruction(decoded.upperUsage.reserved, decoded.upperUsage.reserved ? decoded.upper : decoded.lower);
            return PairStatus::Stopped;
        }

        // Most pairs read registers whose writes already landed, which two mask tests prove; only the
        // others pay for the exact readiness computation.
        if (decoded.needsSpecialReadyCheck || vu.registersBlock(decoded))
        {
            uint64_t readyCycle = vu.calculatePairReadyCycle(decoded);
            while (readyCycle > vu.m_cycle)
            {
                if (readyCycle >= endCycle)
                {
                    // The pair cannot issue before this loop ends: either the budget runs out first or, ahead of
                    // the pipelined-write window, the window begins first (its loop then issues the pair).
                    if constexpr (kPipelined)
                        vu.advanceTo(endCycle);
                    return PairStatus::NotIssued;
                }
                vu.advanceTo(readyCycle);
                readyCycle = vu.calculatePairReadyCycle(decoded);
            }
        }

        const uint8_t writtenVi = decoded.viWriteReg;
        int32_t oldVi = 0;
        if (writtenVi != 0u)
            oldVi = vu.m_state.vi[writtenVi];

        // MAC/status/clip events that became visible are applied lazily; an instruction that reads those
        // flags needs them up to date.
        if (decoded.readsFlags)
            vu.syncFlags(vu.m_cycle);

        // Outside the pipelined-write window the VF and ACC results are stored by the instructions
        // themselves and the register boards record when each of them becomes visible to a reader (see
        // vu.m_registerWriteHorizon). Inside it the old values are kept here so the results can be queued.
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
            const bool pipelinedWrites = vu.m_cycle >= pipelinedWindowStart;
            upperWrite = decoded.upperUsage.vfWrite;
            lowerWrite = decoded.lowerUsage.vfWrite;
            hasUpperWrite = pipelinedWrites && upperWrite.reg != 0u;
            hasDistinctLowerWrite =
                pipelinedWrites && lowerWrite.reg != 0u && decoded.suppressedLowerVf != lowerWrite.reg &&
                (upperWrite.reg == 0u || lowerWrite.reg != upperWrite.reg);
            hasAccWrite = pipelinedWrites && decoded.upperUsage.accWrite != 0u;
            if (hasUpperWrite)
                std::memcpy(oldUpperVf, vu.m_state.vf[upperWrite.reg], sizeof(oldUpperVf));
            if (hasDistinctLowerWrite)
                std::memcpy(oldLowerVf, vu.m_state.vf[lowerWrite.reg], sizeof(oldLowerVf));
            if (hasAccWrite)
                std::memcpy(oldAcc, vu.m_state.acc, sizeof(oldAcc));
        }

        // Both halves read the register file as it was before the pair: a lower instruction that reads (or
        // writes) the VF register the upper half writes sees the old contents (the shadow register).
        const bool iBit = decoded.iBit;
        const uint8_t shadowReg = (iBit || decoded.lowerNop) ? 0u : decoded.upperVfShadowReg;
        float oldVf[4];
        if (shadowReg != 0u)
            std::memcpy(oldVf, vu.m_state.vf[shadowReg], sizeof(oldVf));
        if (!decoded.upperNop)
        {
            // Plain FMACs go through the decoded fast executor, everything else through the general one. The FMAC
            // executor is expanded right here: as a function of its own it would save and restore the
            // non-volatile XMM registers (xmm6-xmm15 in the Windows x64 convention) on every pair.
#if defined(PS2X_VU1_FAST_FMAC)
            if (decoded.fmacValid)
                execute(vu, decoded);
            else
#endif
                vu.execUpper(decoded.upper);
        }
        if (iBit)
        {
            float immediate = 0.0f;
            std::memcpy(&immediate, &decoded.lower, sizeof(immediate));
            vu.m_state.i = vu.normalizeOperand(immediate);
        }
        else
        {
            float upperVf[4];
            if (shadowReg != 0u)
            {
                std::memcpy(upperVf, vu.m_state.vf[shadowReg], sizeof(upperVf));
                std::memcpy(vu.m_state.vf[shadowReg], oldVf, sizeof(oldVf));
            }
            if (!decoded.lowerNop && !lowerHotDispatch<kSpecialized>(vu, decoded.lower, vuData, dataSize))
                vu.execLower(decoded.lower, vuData, dataSize, gs, memory, decoded.upper);
            if (shadowReg != 0u)
                std::memcpy(vu.m_state.vf[shadowReg], upperVf, sizeof(upperVf));
        }

        vu.m_viBranchBackupValid = false;

        if constexpr (kPipelined)
        {
            if (hasUpperWrite)
            {
                float newUpperVf[4];
                std::memcpy(newUpperVf, vu.m_state.vf[upperWrite.reg], sizeof(newUpperVf));
                std::memcpy(vu.m_state.vf[upperWrite.reg], oldUpperVf, sizeof(oldUpperVf));
                const uint32_t latency =
                    decoded.upperUsage.vfLatency != 0u
                        ? decoded.upperUsage.vfLatency
                        : decoded.upperUsage.latency;
                vu.queueVfWrite(upperWrite.reg, upperWrite.lanes, newUpperVf, latency);
            }
            if (hasDistinctLowerWrite)
            {
                float newLowerVf[4];
                std::memcpy(newLowerVf, vu.m_state.vf[lowerWrite.reg], sizeof(newLowerVf));
                std::memcpy(vu.m_state.vf[lowerWrite.reg], oldLowerVf, sizeof(oldLowerVf));
                const uint32_t latency = decoded.lowerUsage.vfLatency != 0u
                                             ? decoded.lowerUsage.vfLatency
                                             : decoded.lowerUsage.latency;
                vu.queueVfWrite(lowerWrite.reg, lowerWrite.lanes, newLowerVf, latency);
            }
            if (hasAccWrite)
            {
                float newAcc[4];
                std::memcpy(newAcc, vu.m_state.acc, sizeof(newAcc));
                std::memcpy(vu.m_state.acc, oldAcc, sizeof(oldAcc));
                // ACC is forwarded to the next upper instruction. Its arithmetic
                // flags still use the normal four-cycle FMAC timeline.
                vu.queueAccWrite(decoded.upperUsage.accWrite, newAcc,
                              VU1Interpreter::kAccForwardLatency);
            }
        }
        if (writtenVi != 0u)
        {
            if (decoded.viWriteLatency == 1u)
            {
                // Visible from the next cycle on, which is before anything can read it: stored at issue.
                // VI registers are 16 bits wide (the write pipeline truncates and sign-extends them). A
                // longer write to the same register still in flight (an ILW) is superseded.
                vu.m_state.vi[writtenVi] = static_cast<int16_t>(vu.m_state.vi[writtenVi]);
                if (vu.m_viWriteValidMask != 0u)
                    vu.m_viLatestWrite[writtenVi] = ++vu.m_nextWriteSequence;
            }
            else
            {
                const int32_t newVi = vu.m_state.vi[writtenVi];
                vu.m_state.vi[writtenVi] = oldVi;
                vu.queueViWrite(writtenVi, newVi, decoded.viWriteLatency);
            }
        }

        if (decoded.writesVf)
            vu.noteRegisterWriteVisibleAt(vu.m_cycle + kFmacLatency);
        if (decoded.viClearMask != 0u)
        {
            // A one-cycle VI write supersedes an older load still in flight to the same register.
            const uint64_t keep = ~static_cast<uint64_t>(decoded.viClearMask);
            vu.m_writeSlots[0][2] &= keep;
            vu.m_writeSlots[1][2] &= keep;
            vu.m_writeSlots[2][2] &= keep;
            vu.m_writeSlots[3][2] &= keep;
        }
        if (writtenVi != 0u && decoded.lowerUsage.delaysNextBranchRead)
            vu.recordViWriteForBranch(writtenVi, oldVi);

#ifdef PS2X_VU1_HAS_SSE2
        _mm_storeu_ps(vu.m_state.vf[0], _mm_set_ps(1.0f, 0.0f, 0.0f, 0.0f));
#else
        vu.m_state.vf[0][0] = 0.0f;
        vu.m_state.vf[0][1] = 0.0f;
        vu.m_state.vf[0][2] = 0.0f;
        vu.m_state.vf[0][3] = 1.0f;
#endif
        vu.m_state.vi[0] = 0;

        uint32_t nextPc = vu.m_state.pc + 8u;
        if (nextPc >= codeSize)
            nextPc = 0u;
        vu.m_state.pc = nextPc;

        if (vu.m_state.branchPending)
        {
            if (vu.m_state.branchDelay == 0u)
            {
                vu.m_state.pc = vu.m_state.branchTarget & vu.microAddressMask();
                vu.m_state.branchPending = false;
            }
            else
            {
                --vu.m_state.branchDelay;
            }
        }

        bool programEnded = false;
        if (decoded.endOrHaltBit || vu.m_state.ebit || vu.m_state.haltAfterDelaySlot)
        {
            const bool dHalt = decoded.dBit && vu.m_state.dBitEnabled;
            const bool tHalt = decoded.tBit && vu.m_state.tBitEnabled;
            const bool haltBit = dHalt || tHalt;
            const bool haltBranch = haltBit && decoded.lowerUsage.pipeline == PipelineBranch;

            if (vu.m_state.haltAfterDelaySlot)
            {
                vu.m_state.stoppedByD = vu.m_pendingHaltD;
                vu.m_state.stoppedByT = vu.m_pendingHaltT;
                programEnded = true;
            }
            else if (vu.m_state.ebit)
                programEnded = true;
            else if (haltBit && !haltBranch)
            {
                vu.m_state.stoppedByD = dHalt;
                vu.m_state.stoppedByT = tHalt;
                programEnded = true;
            }
            else if (decoded.eBit)
                vu.m_state.ebit = true;
            else if (haltBranch)
            {
                vu.m_state.haltAfterDelaySlot = true;
                vu.m_pendingHaltD = dHalt;
                vu.m_pendingHaltT = tHalt;
            }
        }

        vu.advancePairCycle(decoded.writeLanes);
        return programEnded ? PairStatus::ProgramEnded : PairStatus::Issued;
    }

#if defined(PS2X_VU1_FAST_FMAC)
    using FmacOp = VU1Interpreter::FmacOp;

    struct FmacOut
    {
        __m128 res;
        uint32_t zeros;       // lane bits (x = 1) of the enabled lanes whose result is zero
        uint32_t negative;    // same for the negative ones
        uint32_t extraSticky; // sticky bits of an accumulate's product
    };

    static PS2X_VU1_FORCEINLINE uint32_t fmacMac(const FmacOut &out)
    {
        return static_cast<uint32_t>(kReverseNibble[out.zeros]) | (static_cast<uint32_t>(kReverseNibble[out.negative]) << 4);
    }

    // The arithmetic of an FMAC. False when some lane needs the exact (long double) path.
    static PS2X_VU1_FORCEINLINE bool fmacCompute(FmacOp op, __m128 vsv, __m128 bv, const float *accRaw, uint8_t dest,
                                                 FmacOut &out)
    {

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
        out.res = res;
        out.zeros = zeros;
        out.negative = negative;
        out.extraSticky = extraSticky;
        return true;
    }

    static PS2X_VU1_FORCEINLINE bool fast(VU1Interpreter &vu, FmacOp op, float *dst, __m128 vsv, __m128 bv,
                                          const float *accRaw, uint8_t dest)
    {
        FmacOut out;
        if (!vu.m_floatFmacOk || !fmacCompute(op, vsv, bv, accRaw, dest, out))
            return false;
        vu.pushFmacFlags(dest, fmacMac(out), (out.zeros != 0u ? 1u : 0u) | (out.negative != 0u ? 2u : 0u), out.extraSticky);
        vuStoreMaskedReg(dst != nullptr ? dst : vu.m_state.acc, out.res, dest);
        return true;
    }

    // Fills in the fmac* fields of a decoded pair when its upper half is a plain FMAC.
    static constexpr void classify(VU1Interpreter::DecodedInstructionPair &decoded)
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

    static PS2X_VU1_FORCEINLINE __m128 fmacLeft(const VU1Interpreter &vu, const VU1Interpreter::DecodedInstructionPair &decoded)
    {
        return vuNormalizeFour(_mm_loadu_ps(vu.m_state.vf[decoded.fmacFs]));
    }

    static PS2X_VU1_FORCEINLINE __m128 fmacRight(const VU1Interpreter &vu, const VU1Interpreter::DecodedInstructionPair &decoded)
    {
        const VU1State &state = vu.m_state;
        switch (decoded.fmacSrc)
        {
        case VU1Interpreter::kFmacSrcQ:
            return _mm_set1_ps(vuNormalizeScalar(state.q));
        case VU1Interpreter::kFmacSrcI:
            return _mm_set1_ps(vuNormalizeScalar(state.i));
        case VU1Interpreter::kFmacSrcVector:
            return vuNormalizeFour(_mm_loadu_ps(state.vf[decoded.fmacFt]));
        default:
            return _mm_set1_ps(vuNormalizeScalar(state.vf[decoded.fmacFt][decoded.fmacSrc]));
        }
    }

    static PS2X_VU1_FORCEINLINE void execute(VU1Interpreter &vu, const VU1Interpreter::DecodedInstructionPair &decoded)
    {
        const VU1State &state = vu.m_state;
        const __m128 vsv = fmacLeft(vu, decoded);
        const __m128 bv = fmacRight(vu, decoded);
        float *dst = decoded.fmacToAcc ? vu.m_state.acc : vu.m_state.vf[decoded.fmacFd];
        if (!fast(vu, static_cast<FmacOp>(decoded.fmacOp), dst, vsv, bv, state.acc, decoded.fmacDest))
            vu.execUpper(decoded.upper);
    }

    // ------------------------------------------------------------------ generated programs (tools/vu1gen.py)
    // The decoded form of a pair of constant words, evaluated by the compiler.
    template <uint32_t Upper, uint32_t Lower>
    struct PairConst
    {
        static constexpr DecodedInstructionPair value = decodePair(Lower, Upper, false);
    };

    // The pair at micro address Pc, issued exactly as the interpreter loop would. Returns Issued while the chain of
    // pairs of the block may go on with the pair at Pc + 8; anything else ends the block (see runCompiled).
    template <uint32_t Pc, uint32_t Upper, uint32_t Lower>
    static PS2X_VU1_FORCEINLINE PairStatus pair(VU1Interpreter &vu, const BlockCtx &c)
    {
        // The dispatcher (first pair) and the epilogue below (the others) guarantee it; storing the constant lets the
        // compiler fold everything that derives from the PC (branch targets, the next PC).
        vu.m_state.pc = Pc;
        const PairStatus status = issue<false, true>(vu, PairConst<Upper, Lower>::value, c.vuData, kProgramDataSize,
                                                     kProgramCodeSize, *c.gs, c.memory, c.endCycle, c.endCycle);
        if (status != PairStatus::Issued)
            return status;
        // The loop conditions of the interpreter, plus "the next pair is the one that follows in the block".
        if (vu.m_cycle >= c.endCycle || vu.m_stopRequested || vu.m_state.pc != Pc + 8u)
            return PairStatus::Boundary;
        return PairStatus::Issued;
    }

#include "ps2_vu1_fast.inc"

    // Runs a program whose code is `program` (same micro memory): the non-pipelined phase of VU1Interpreter::run.
    static bool runCompiled(VU1Interpreter &vu, const struct VU1CompiledProgram &program, const uint8_t *vuCode, uint32_t codeSize,
                            uint8_t *vuData, uint32_t dataSize, GS &gs, PS2Memory *memory, uint64_t endCycle,
                            uint64_t pipelinedWindowStart);
#endif
};

// A microprogram translated ahead of time: one function per block leader (micro address / 8); nullptr elsewhere.
struct VU1CompiledProgram
{
    using BlockFn = VU1FmacOps::PairStatus (*)(VU1Interpreter &, const VU1FmacOps::BlockCtx &);
    static constexpr uint32_t kBlockCount = VU1FmacOps::kProgramCodeSize / 8u;
    uint64_t codeHash; // vu1CodeHash of the 16 KB micro memory image the program was generated from
    const char *name;
    BlockFn blocks[kBlockCount];
};

void vu1RegisterCompiledProgram(const VU1CompiledProgram *program);
uint64_t vu1CodeHash(const uint8_t *code, uint32_t size);

#if defined(PS2X_VU1_FAST_FMAC)
inline bool VU1FmacOps::runCompiled(VU1Interpreter &vu, const VU1CompiledProgram &program, const uint8_t *vuCode,
                                    uint32_t codeSize, uint8_t *vuData, uint32_t dataSize, GS &gs, PS2Memory *memory,
                                    uint64_t endCycle, uint64_t pipelinedWindowStart)
{
    const BlockCtx ctx{vuData, &gs, memory, endCycle};
    while (vu.m_cycle < endCycle && !vu.m_stopRequested)
    {
        const uint32_t pc = vu.m_state.pc;
        if (pc + 8u > codeSize)
            break;
        const VU1CompiledProgram::BlockFn block = (pc & 7u) == 0u ? program.blocks[pc >> 3] : nullptr;
        if (block != nullptr)
        {
            const PairStatus status = block(vu, ctx);
            if (status == PairStatus::ProgramEnded)
                return true;
            if (status == PairStatus::NotIssued || status == PairStatus::Stopped)
                return false;
            continue;
        }

        // Not the start of a generated block (a resume point, an entry the capture never used, a computed jump):
        // interpret pairs until the PC reaches one.
        for (;;)
        {
            const DecodedInstructionPair &decoded =
                vu.getDecodedInstructionPairForPc(vuCode, codeSize, memory, vu.m_state.pc);
            const PairStatus status = issue<false, false>(vu, decoded, vuData, dataSize, codeSize, gs, memory, endCycle,
                                                          pipelinedWindowStart);
            if (status == PairStatus::ProgramEnded)
                return true;
            if (status != PairStatus::Issued)
                return false;
            const uint32_t next = vu.m_state.pc;
            if (vu.m_cycle >= endCycle || vu.m_stopRequested || next + 8u > codeSize ||
                ((next & 7u) == 0u && program.blocks[next >> 3] != nullptr))
                break;
        }
    }
    return false;
}
#endif

// The member the interpreter loop calls: not forced inline, so the loop keeps calling one function for the lower half.
inline bool VU1Interpreter::execLowerHot(uint32_t instr, uint8_t *vuData, uint32_t dataSize)
{
    return VU1FmacOps::lowerHot(*this, instr, vuData, dataSize);
}

#endif
