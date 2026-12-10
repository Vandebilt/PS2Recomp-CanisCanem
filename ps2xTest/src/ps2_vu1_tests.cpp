#include "MiniTest.h"
#include "runtime/gs/ps2_gif_arbiter.h"
#include "runtime/gs/gs_frontend.h"
#include "runtime/gs/ps2_gs_psmct32.h"
#include "runtime/ps2_memory.h"
#include "runtime/ps2_vu1.h"
// The pair-issue templates and the registry of translated microprograms are private to the runtime library; the
// translated-program test below writes a program the way tools/vu1gen.py does.
#include "../../ps2xRuntime/src/lib/vu/ps2_vu1_ops.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace
{
    constexpr uint32_t kVuUpperNop = 0x000002FFu;

    struct Vu1Fixture
    {
        PS2Memory mem;
        GS gs;
        uint8_t *code = nullptr;
        uint8_t *data = nullptr;

        bool initialize()
        {
            if (!mem.initialize())
                return false;
            gs.init(mem.getGSVRAM(), static_cast<uint32_t>(PS2_GS_VRAM_SIZE), &mem.gs());
            code = mem.getVU1Code();
            data = mem.getVU1Data();
            std::memset(code, 0, PS2_VU1_CODE_SIZE);
            std::memset(data, 0, PS2_VU1_DATA_SIZE);
            return code != nullptr && data != nullptr;
        }
    };

    uint32_t makeVifCmd(uint8_t opcode, uint8_t num, uint16_t imm)
    {
        return (static_cast<uint32_t>(opcode) << 24) |
               (static_cast<uint32_t>(num) << 16) |
               static_cast<uint32_t>(imm);
    }

    uint64_t makeGifTag(uint16_t nloop, uint8_t flg, uint8_t nreg, bool eop = true)
    {
        uint64_t tag = static_cast<uint64_t>(nloop & 0x7FFFu);
        if (eop)
            tag |= (1ull << 15);
        tag |= (static_cast<uint64_t>(flg & 0x3u) << 58);
        tag |= (static_cast<uint64_t>(nreg & 0xFu) << 60);
        return tag;
    }

    constexpr uint32_t makeVuLowerSpecial(uint8_t specialOp, uint8_t is, uint8_t it = 0u, uint8_t id = 0u, uint8_t dest = 0u)
    {
        return (0x40u << 25) |
               (static_cast<uint32_t>(dest & 0xFu) << 21) |
               (static_cast<uint32_t>(it & 0x1Fu) << 16) |
               (static_cast<uint32_t>(is & 0x1Fu) << 11) |
               (static_cast<uint32_t>(id & 0x1Fu) << 6) |
               (static_cast<uint32_t>(specialOp & 0x7Cu) << 4) |
               static_cast<uint32_t>(specialOp & 0x3u) |
               0x3Cu;
    }

    uint32_t makeVuLowerDirect(uint8_t funct, uint8_t is, uint8_t it = 0u, uint8_t id = 0u, uint8_t dest = 0u)
    {
        return (0x40u << 25) |
               (static_cast<uint32_t>(dest & 0xFu) << 21) |
               (static_cast<uint32_t>(it & 0x1Fu) << 16) |
               (static_cast<uint32_t>(is & 0x1Fu) << 11) |
               (static_cast<uint32_t>(id & 0x1Fu) << 6) |
               static_cast<uint32_t>(funct & 0x3Fu);
    }

    constexpr uint32_t makeVuUpper(uint8_t op, uint8_t dest, uint8_t ft, uint8_t fs, uint8_t fd)
    {
        return (static_cast<uint32_t>(dest & 0xFu) << 21) |
               (static_cast<uint32_t>(ft & 0x1Fu) << 16) |
               (static_cast<uint32_t>(fs & 0x1Fu) << 11) |
               (static_cast<uint32_t>(fd & 0x1Fu) << 6) |
               static_cast<uint32_t>(op & 0x3Fu);
    }

    constexpr uint32_t makeVuUpperSpecial(uint8_t specialOp, uint8_t dest, uint8_t ft, uint8_t fs)
    {
        return (static_cast<uint32_t>(dest & 0xFu) << 21) |
               (static_cast<uint32_t>(ft & 0x1Fu) << 16) |
               (static_cast<uint32_t>(fs & 0x1Fu) << 11) |
               (static_cast<uint32_t>(specialOp & 0x7Cu) << 4) |
               static_cast<uint32_t>(specialOp & 0x3u) |
               0x3Cu;
    }

    constexpr uint32_t makeVuFlagImmediate(uint8_t opcode, uint8_t targetVi, uint16_t immediate)
    {
        return (static_cast<uint32_t>(opcode & 0x7Fu) << 25) |
               (static_cast<uint32_t>((immediate >> 11) & 0x1u) << 21) |
               (static_cast<uint32_t>(targetVi & 0xFu) << 16) |
               static_cast<uint32_t>(immediate & 0x7FFu);
    }

    constexpr uint32_t makeVuFlagRegister(uint8_t opcode, uint8_t targetVi, uint8_t sourceVi)
    {
        return (static_cast<uint32_t>(opcode & 0x7Fu) << 25) |
               (static_cast<uint32_t>(targetVi & 0xFu) << 16) |
               (static_cast<uint32_t>(sourceVi & 0xFu) << 11);
    }

    constexpr uint32_t makeVuLq(uint8_t dest, uint8_t targetVf, uint8_t baseVi, int16_t imm)
    {
        return (static_cast<uint32_t>(dest & 0xFu) << 21) |
               (static_cast<uint32_t>(targetVf & 0x1Fu) << 16) |
               (static_cast<uint32_t>(baseVi & 0xFu) << 11) |
               (static_cast<uint32_t>(imm) & 0x7FFu);
    }

    constexpr uint32_t makeVuSq(uint8_t dest, uint8_t sourceVf, uint8_t baseVi, int16_t imm)
    {
        return (0x01u << 25) |
               (static_cast<uint32_t>(dest & 0xFu) << 21) |
               (static_cast<uint32_t>(baseVi & 0xFu) << 16) |
               (static_cast<uint32_t>(sourceVf & 0x1Fu) << 11) |
               (static_cast<uint32_t>(imm) & 0x7FFu);
    }

    constexpr uint32_t makeVuIaddiu(uint8_t it, uint8_t is, int16_t imm)
    {
        return (0x08u << 25) |
               (static_cast<uint32_t>(it & 0xFu) << 16) |
               (static_cast<uint32_t>(is & 0xFu) << 11) |
               (static_cast<uint32_t>(imm) & 0x7FFu);
    }

    constexpr uint32_t makeVuBranch(int16_t imm)
    {
        return (0x20u << 25) | (static_cast<uint32_t>(imm) & 0x7FFu);
    }

    uint32_t makeVuJr(uint8_t is)
    {
        return (0x24u << 25) |
               (static_cast<uint32_t>(is & 0xFu) << 11);
    }

    constexpr uint32_t makeVuIbne(uint8_t is, uint8_t it, int16_t imm)
    {
        return (0x29u << 25) |
               (static_cast<uint32_t>(it & 0xFu) << 16) |
               (static_cast<uint32_t>(is & 0xFu) << 11) |
               (static_cast<uint32_t>(imm) & 0x7FFu);
    }

    constexpr uint32_t makeVuIlw(uint8_t dest, uint8_t targetVi, uint8_t baseVi, int16_t imm)
    {
        return (0x04u << 25) |
               (static_cast<uint32_t>(dest & 0xFu) << 21) |
               (static_cast<uint32_t>(targetVi & 0xFu) << 16) |
               (static_cast<uint32_t>(baseVi & 0xFu) << 11) |
               (static_cast<uint32_t>(imm) & 0x7FFu);
    }

    constexpr uint32_t makeVuDiv(uint8_t fs, uint8_t ft, uint8_t fsf, uint8_t ftf)
    {
        return makeVuLowerSpecial(0x38u, fs, ft, 0u, static_cast<uint8_t>(((ftf & 0x3u) << 2) | (fsf & 0x3u)));
    }

    uint32_t makeVuSqrt(uint8_t ft, uint8_t ftf)
    {
        return makeVuLowerSpecial(0x39u, 0u, ft, 0u, static_cast<uint8_t>((ftf & 0x3u) << 2));
    }

    void writeVuInstructionPair(uint8_t *code, uint32_t pc, uint32_t lower, uint32_t upper)
    {
        std::memcpy(code + pc, &lower, sizeof(lower));
        std::memcpy(code + pc + sizeof(lower), &upper, sizeof(upper));
    }

    constexpr uint64_t packVuInstructionPair(uint32_t lower, uint32_t upper)
    {
        return static_cast<uint64_t>(lower) | (static_cast<uint64_t>(upper) << 32);
    }

    void writeTrackedVuInstructionPair(Vu1Fixture &fx, uint32_t pc, uint32_t lower, uint32_t upper)
    {
        fx.mem.write64(PS2_VU1_CODE_BASE + pc, packVuInstructionPair(lower, upper));
    }

    void appendU32(std::vector<uint8_t> &bytes, uint32_t value)
    {
        const uint8_t *src = reinterpret_cast<const uint8_t *>(&value);
        bytes.insert(bytes.end(), src, src + sizeof(value));
    }

    void uploadVu1Mpg(PS2Memory &mem, uint16_t instructionAddress, uint32_t lower, uint32_t upper)
    {
        std::vector<uint8_t> packet;
        appendU32(packet, makeVifCmd(0x4Au, 1u, instructionAddress));
        appendU32(packet, lower);
        appendU32(packet, upper);
        mem.processVIF1Data(packet.data(), static_cast<uint32_t>(packet.size()));
    }

    void writeVuQword(uint8_t *data, uint32_t qwordIndex, const float values[4])
    {
        std::memcpy(data + qwordIndex * 16u, values, sizeof(float) * 4u);
    }

    void readVuQword(const uint8_t *data, uint32_t qwordIndex, float values[4])
    {
        std::memcpy(values, data + qwordIndex * 16u, sizeof(float) * 4u);
    }

    // ---- Characterization ("golden master") fuzzing helpers --------------------------------
    // Deterministic random microprograms are run in short cycle slices and the architectural
    // state is hashed after every slice. Interpreter refactors/optimizations must keep the
    // checksum unchanged (the checksum is compiler/platform specific, so it is only compared
    // when PS2X_VU1_FUZZ_EXPECT is provided).
    struct VuFuzzRng
    {
        uint64_t state;
        explicit VuFuzzRng(uint64_t seed) : state(seed != 0u ? seed : 0x9E3779B97F4A7C15ull) {}
        uint64_t next()
        {
            state ^= state >> 12;
            state ^= state << 25;
            state ^= state >> 27;
            return state * 2685821657736338717ull;
        }
        uint32_t next32() { return static_cast<uint32_t>(next() >> 32); }
        uint32_t below(uint32_t limit) { return next32() % limit; }
    };

    uint32_t vuFuzzFloatBits(VuFuzzRng &rng)
    {
        const uint32_t sign = rng.below(2u) << 31;
        const uint32_t mantissa = rng.next32() & 0x007FFFFFu;
        switch (rng.below(12u))
        {
        case 0:
            return 0u;
        case 1:
            return 0x80000000u;
        case 2:
            return sign | (mantissa & rng.next32()); // denormal or zero
        case 3:
            return sign | 0x7F7FFFFFu; // largest finite value
        case 4:
            return sign | 0x00800000u; // smallest normal value
        case 5:
            return sign | 0x7F800000u | mantissa; // exponent 0xFF (inf/nan encodings)
        case 6:
            return sign | ((0xF0u + rng.below(15u)) << 23) | mantissa; // overflow candidates
        case 7:
            return sign | ((1u + rng.below(14u)) << 23) | mantissa; // underflow candidates
        default:
            return sign | ((110u + rng.below(34u)) << 23) | mantissa; // ordinary values
        }
    }

    uint32_t vuFuzzUpper(VuFuzzRng &rng)
    {
        const uint32_t fields = rng.next32();
        if (rng.below(100u) < 70u)
            return (fields & 0x01FFFFC0u) | rng.below(0x30u); // upper opcodes 0x00-0x2F
        static const uint8_t kSpecial[] = {
            0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F,
            0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18, 0x19, 0x1A, 0x1B, 0x1C, 0x1D, 0x1E, 0x1F,
            0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27, 0x28, 0x29, 0x2A, 0x2C, 0x2D, 0x2E, 0x2F};
        const uint32_t sub = kSpecial[rng.below(static_cast<uint32_t>(sizeof(kSpecial)))];
        return (fields & 0x01FFF800u) | ((sub & 0x7Cu) << 4) | (sub & 0x3u) | 0x3Cu;
    }

    uint32_t vuFuzzLower(VuFuzzRng &rng)
    {
        const uint32_t pick = rng.below(100u);
        const uint32_t fields = rng.next32();
        if (pick < 8u)
            return 0x8000033Cu; // lower NOP
        if (pick < 32u)
        {
            static const uint8_t kMain[] = {0x00, 0x01, 0x04, 0x05, 0x08, 0x09, 0x10, 0x11, 0x12, 0x13,
                                            0x14, 0x15, 0x16, 0x17, 0x18, 0x1A, 0x1B, 0x1C};
            return (static_cast<uint32_t>(kMain[rng.below(static_cast<uint32_t>(sizeof(kMain)))]) << 25) |
                   (fields & 0x01FFFFFFu);
        }
        if (pick < 48u)
        {
            static const uint8_t kInt[] = {0x30, 0x31, 0x32, 0x34, 0x35};
            return (0x40u << 25) | (fields & 0x01FFFFC0u) | kInt[rng.below(static_cast<uint32_t>(sizeof(kInt)))];
        }
        static const uint8_t kLowerSpecial[] = {
            0x30, 0x31, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3A, 0x3B, 0x3C, 0x3D, 0x3E, 0x3F,
            0x40, 0x41, 0x42, 0x43, 0x64, 0x68, 0x69, 0x70, 0x71, 0x72, 0x73, 0x74, 0x75, 0x76,
            0x77, 0x78, 0x79, 0x7A, 0x7B, 0x7C, 0x7D};
        const uint32_t sub = kLowerSpecial[rng.below(static_cast<uint32_t>(sizeof(kLowerSpecial)))];
        return (0x40u << 25) | (fields & 0x01FFF800u) | ((sub & 0x7Cu) << 4) | (sub & 0x3u) | 0x3Cu;
    }

    struct VuFuzzHash
    {
        uint64_t value = 1469598103934665603ull;
        void mix(const void *bytes, size_t size)
        {
            const uint8_t *p = static_cast<const uint8_t *>(bytes);
            for (size_t i = 0u; i < size; ++i)
            {
                value ^= p[i];
                value *= 1099511628211ull;
            }
        }
    };

    void vuFuzzHashState(VuFuzzHash &hash, const VU1State &s, const uint8_t *data)
    {
        hash.mix(s.vf, sizeof(s.vf));
        hash.mix(s.vi, sizeof(s.vi));
        hash.mix(s.acc, sizeof(s.acc));
        hash.mix(&s.q, sizeof(s.q));
        hash.mix(&s.p, sizeof(s.p));
        hash.mix(&s.i, sizeof(s.i));
        hash.mix(&s.r, sizeof(s.r));
        hash.mix(&s.pc, sizeof(s.pc));
        hash.mix(&s.mac, sizeof(s.mac));
        hash.mix(&s.clip, sizeof(s.clip));
        hash.mix(&s.status, sizeof(s.status));
        hash.mix(&s.cycles, sizeof(s.cycles));
        hash.mix(data, 256u * 16u);
    }

    // `singleSlice` runs the whole program in one large budget instead of short slices; `finalStateHash`
    // receives the hash of the state after the program finished, which every way of running must agree
    // on. `pipelinedWindow` >= 0 overrides VU1Interpreter::setPipelinedWriteWindow (0 stores every VF/ACC
    // result at issue, 0xFFFFFFFF keeps all of them in the write pipelines).
    constexpr uint32_t kVuFuzzPairs = 160u;

    // `truncateAt` >= 0 ends the program at that pair instead (used to bisect a divergence), and
    // `stateOut` / `dataOut` receive the final registers and data memory.
    //
    // `sliceScale` multiplies the length of every short slice (the random draws stay the same), so a
    // scale above 16 makes slices long enough to cross the pipelined-write window inside a run.
    uint64_t runVuFuzzProgram(uint64_t seed, bool *finishedNormally = nullptr, bool singleSlice = false,
                              uint64_t *finalStateHash = nullptr, int64_t pipelinedWindow = -1,
                              int32_t truncateAt = -1, VU1State *stateOut = nullptr,
                              std::vector<uint8_t> *dataOut = nullptr, uint32_t sliceScale = 1u)
    {
        Vu1Fixture fx;
        if (!fx.initialize())
            return 0u;

        VuFuzzRng rng(seed);
        constexpr uint32_t kPairs = kVuFuzzPairs;
        for (uint32_t pairIndex = 0u; pairIndex < kPairs; ++pairIndex)
        {
            uint32_t upper = vuFuzzUpper(rng);
            uint32_t lower = vuFuzzLower(rng);
            if (rng.below(100u) < 6u)
            {
                upper |= (1u << 31); // I bit: the lower word becomes the I-register immediate
                lower = vuFuzzFloatBits(rng);
            }
            writeVuInstructionPair(fx.code, pairIndex * 8u, lower, upper);
        }
        writeVuInstructionPair(fx.code, kPairs * 8u, 0x8000033Cu, kVuUpperNop | (1u << 30)); // E bit
        writeVuInstructionPair(fx.code, (kPairs + 1u) * 8u, 0x8000033Cu, kVuUpperNop);
        if (truncateAt >= 0 && static_cast<uint32_t>(truncateAt) < kPairs)
        {
            writeVuInstructionPair(fx.code, static_cast<uint32_t>(truncateAt) * 8u, 0x8000033Cu,
                                   kVuUpperNop | (1u << 30));
            writeVuInstructionPair(fx.code, (static_cast<uint32_t>(truncateAt) + 1u) * 8u, 0x8000033Cu,
                                   kVuUpperNop);
        }

        for (uint32_t qword = 0u; qword < 256u; ++qword)
        {
            uint32_t words[4];
            for (uint32_t lane = 0u; lane < 4u; ++lane)
                words[lane] = vuFuzzFloatBits(rng);
            std::memcpy(fx.data + qword * 16u, words, sizeof(words));
        }

        VU1Interpreter vu1;
        if (pipelinedWindow >= 0)
            vu1.setPipelinedWriteWindow(static_cast<uint32_t>(pipelinedWindow));
        VU1State &state = vu1.state();
        for (uint32_t reg = 1u; reg < 32u; ++reg)
        {
            for (uint32_t lane = 0u; lane < 4u; ++lane)
            {
                const uint32_t bits = vuFuzzFloatBits(rng);
                std::memcpy(&state.vf[reg][lane], &bits, sizeof(bits));
            }
        }
        for (uint32_t reg = 1u; reg < 16u; ++reg)
            state.vi[reg] = static_cast<int32_t>(rng.below(300u));
        for (uint32_t lane = 0u; lane < 4u; ++lane)
        {
            const uint32_t bits = vuFuzzFloatBits(rng);
            std::memcpy(&state.acc[lane], &bits, sizeof(bits));
        }
        {
            uint32_t qBits = vuFuzzFloatBits(rng);
            uint32_t iBits = vuFuzzFloatBits(rng);
            uint32_t pBits = vuFuzzFloatBits(rng);
            std::memcpy(&state.q, &qBits, sizeof(qBits));
            std::memcpy(&state.i, &iBits, sizeof(iBits));
            std::memcpy(&state.p, &pBits, sizeof(pBits));
            state.r = 0x3F800000u | (rng.next32() & 0x007FFFFFu);
        }

        VuFuzzHash hash;
        const uint32_t top = rng.below(0x200u);
        const uint32_t itop = rng.below(0x200u);
        if (singleSlice)
        {
            vu1.execute(fx.code, PS2_VU1_CODE_SIZE, fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem,
                        0u, top, itop, 20000u);
        }
        else
        {
            vu1.execute(fx.code, PS2_VU1_CODE_SIZE, fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem,
                        0u, top, itop, (1u + rng.below(6u)) * sliceScale);
            vuFuzzHashState(hash, vu1.state(), fx.data);
            for (uint32_t slice = 0u; slice < 90u; ++slice)
            {
                vu1.resume(fx.code, PS2_VU1_CODE_SIZE, fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem,
                           top, itop, (1u + rng.below(5u)) * sliceScale);
                vuFuzzHashState(hash, vu1.state(), fx.data);
            }
            vu1.resume(fx.code, PS2_VU1_CODE_SIZE, fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem,
                       top, itop, 4000u);
        }
        vuFuzzHashState(hash, vu1.state(), fx.data);
        if (finalStateHash != nullptr)
        {
            VuFuzzHash finalHash;
            vuFuzzHashState(finalHash, vu1.state(), fx.data);
            *finalStateHash = finalHash.value;
        }
        if (stateOut != nullptr)
            *stateOut = vu1.state();
        if (dataOut != nullptr)
            dataOut->assign(fx.data, fx.data + 256u * 16u);
        if (finishedNormally != nullptr)
            *finishedNormally = vu1.state().pc == (kPairs + 2u) * 8u;
        return hash.value;
    }

    // The (lower, upper) words runVuFuzzProgram generates for a seed.
    std::vector<std::pair<uint32_t, uint32_t>> vuFuzzProgramPairs(uint64_t seed)
    {
        std::vector<std::pair<uint32_t, uint32_t>> pairs;
        VuFuzzRng rng(seed);
        for (uint32_t pairIndex = 0u; pairIndex < kVuFuzzPairs; ++pairIndex)
        {
            uint32_t upper = vuFuzzUpper(rng);
            uint32_t lower = vuFuzzLower(rng);
            if (rng.below(100u) < 6u)
            {
                upper |= (1u << 31);
                lower = vuFuzzFloatBits(rng);
            }
            pairs.emplace_back(lower, upper);
        }
        return pairs;
    }

    // True when the final state of the program differs between the all-pipelined run and the run that
    // stores results at issue (`drainMode` false: one large slice) or that drains into the fast path
    // for the last resume (`drainMode` true: the default window with short slices).
    bool vuFuzzModesDiffer(uint64_t seed, bool drainMode, int32_t end)
    {
        uint64_t pipelined = 0u;
        uint64_t other = 0u;
        if (drainMode)
        {
            runVuFuzzProgram(seed, nullptr, false, &pipelined, 0xFFFFFFFFll, end);
            runVuFuzzProgram(seed, nullptr, false, &other, -1, end);
        }
        else
        {
            runVuFuzzProgram(seed, nullptr, true, &pipelined, 0xFFFFFFFFll, end);
            runVuFuzzProgram(seed, nullptr, true, &other, 0, end);
        }
        return pipelined != other;
    }

    // Short description of the instruction kinds of a pair ("U:2e" = upper opcode, "US:2e" = upper
    // special, "L:04" = lower main opcode, "LS:3c" = lower special) for the divergence survey.
    std::string vuFuzzPairKinds(uint32_t lower, uint32_t upper)
    {
        char text[64];
        const uint32_t upperOp = upper & 0x3Fu;
        const uint32_t upperSpecial = (upper & 3u) | ((upper >> 4) & 0x7Cu);
        const bool iBit = (upper & 0x80000000u) != 0u;
        const uint32_t lowerHigh = (lower >> 25) & 0x7Fu;
        const uint32_t lowerSpecial = (lower & 3u) | ((lower >> 4) & 0x7Cu);
        if (upperOp < 0x3Cu)
            std::snprintf(text, sizeof(text), "U:%02x", upperOp);
        else
            std::snprintf(text, sizeof(text), "US:%02x", upperSpecial);
        std::string kinds = text;
        if (iBit)
            return kinds + " I-bit";
        if (lowerHigh != 0x40u)
            std::snprintf(text, sizeof(text), " L:%02x", lowerHigh);
        else if ((lower & 0x3Fu) >= 0x3Cu)
            std::snprintf(text, sizeof(text), " LS:%02x", lowerSpecial);
        else
            std::snprintf(text, sizeof(text), " L40:%02x", lower & 0x3Fu);
        return kinds + text;
    }
}

#if defined(PS2X_VU1_FAST_FMAC)
namespace
{
    // A translated microprogram written by hand the way tools/vu1gen.py writes them: one function per block leader,
    // every pair a call to VU1FmacOps::pair with its words as constants. The program counts to three in a loop (the FMAC
    // results feed stores and the next FMAC, so the pair hazards stall) and then ends with the E bit.
    using SynthOps = VU1FmacOps;
    using SynthStatus = VU1FmacOps::PairStatus;
    using SynthCtx = VU1FmacOps::BlockCtx;

    constexpr uint32_t kSynthLowerNop = 0x8000033Cu;
    constexpr uint32_t kSynthLoadVf1 = makeVuLq(0xFu, 1u, 0u, 0);                          // LQ vf1, 0(vi0)
    constexpr uint32_t kSynthLoadVf2 = makeVuLq(0xFu, 2u, 0u, 1);                          // LQ vf2, 1(vi0)
    constexpr uint32_t kSynthSetLimit = makeVuIaddiu(2u, 0u, 3);                           // vi2 = 3
    constexpr uint32_t kSynthClearCounter = makeVuIaddiu(1u, 0u, 0);                       // vi1 = 0
    constexpr uint32_t kSynthBump = makeVuIaddiu(1u, 1u, 1);                               // vi1 += 1
    constexpr uint32_t kSynthAdd = makeVuUpper(0x28u, 0xFu, 2u, 1u, 3u);                   // ADD vf3, vf1, vf2
    constexpr uint32_t kSynthStoreSum = makeVuSq(0xFu, 3u, 1u, 4);                         // SQ vf3, 4(vi1)
    constexpr uint32_t kSynthMul = makeVuUpper(0x2Au, 0xFu, 1u, 3u, 4u);                   // MUL vf4, vf3, vf1
    constexpr uint32_t kSynthLoop = makeVuIbne(1u, 2u, -3);                                // IBNE vi1, vi2 -> 0x20
    constexpr uint32_t kSynthStoreProduct = makeVuSq(0xFu, 4u, 1u, 8);                     // SQ vf4, 8(vi1)
    constexpr uint32_t kSynthFinish = makeVuUpper(0x28u, 0xFu, 3u, 4u, 5u) | (1u << 30);   // ADD vf5, vf4, vf3 + E bit
    constexpr uint32_t kSynthStoreFinal = makeVuSq(0xFu, 5u, 0u, 12);                      // SQ vf5, 12(vi0)

    int g_synthBlockCalls = 0;

#define VU1_TEST_PAIR(pc, lower, upper)                                                                            \
    if (const SynthStatus status = SynthOps::pair<pc, upper, lower>(vu, c); status != SynthStatus::Issued)      \
        return status;

    SynthStatus synthBlock0000(VU1Interpreter &vu, const SynthCtx &c)
    {
        ++g_synthBlockCalls;
        VU1_TEST_PAIR(0x0000u, kSynthLoadVf1, kVuUpperNop)
        VU1_TEST_PAIR(0x0008u, kSynthLoadVf2, kVuUpperNop)
        VU1_TEST_PAIR(0x0010u, kSynthSetLimit, kVuUpperNop)
        VU1_TEST_PAIR(0x0018u, kSynthClearCounter, kVuUpperNop)
        return SynthStatus::Boundary;
    }

    SynthStatus synthBlock0020(VU1Interpreter &vu, const SynthCtx &c)
    {
        ++g_synthBlockCalls;
        VU1_TEST_PAIR(0x0020u, kSynthBump, kSynthAdd)
        VU1_TEST_PAIR(0x0028u, kSynthStoreSum, kSynthMul)
        VU1_TEST_PAIR(0x0030u, kSynthLoop, kVuUpperNop)
        VU1_TEST_PAIR(0x0038u, kSynthStoreProduct, kVuUpperNop)
        return SynthStatus::Boundary;
    }

    SynthStatus synthBlock0040(VU1Interpreter &vu, const SynthCtx &c)
    {
        ++g_synthBlockCalls;
        VU1_TEST_PAIR(0x0040u, kSynthLowerNop, kSynthFinish)
        VU1_TEST_PAIR(0x0048u, kSynthStoreFinal, kVuUpperNop)
        return SynthStatus::Boundary;
    }
#undef VU1_TEST_PAIR

    void writeSynthProgram(uint8_t *code)
    {
        writeVuInstructionPair(code, 0x00u, kSynthLoadVf1, kVuUpperNop);
        writeVuInstructionPair(code, 0x08u, kSynthLoadVf2, kVuUpperNop);
        writeVuInstructionPair(code, 0x10u, kSynthSetLimit, kVuUpperNop);
        writeVuInstructionPair(code, 0x18u, kSynthClearCounter, kVuUpperNop);
        writeVuInstructionPair(code, 0x20u, kSynthBump, kSynthAdd);
        writeVuInstructionPair(code, 0x28u, kSynthStoreSum, kSynthMul);
        writeVuInstructionPair(code, 0x30u, kSynthLoop, kVuUpperNop);
        writeVuInstructionPair(code, 0x38u, kSynthStoreProduct, kVuUpperNop);
        writeVuInstructionPair(code, 0x40u, kSynthLowerNop, kSynthFinish);
        writeVuInstructionPair(code, 0x48u, kSynthStoreFinal, kVuUpperNop);
    }

    // The registry is global and lives as long as the process, so the program is registered once, for the image
    // writeSynthProgram makes.
    void registerSynthProgram(const uint8_t *image)
    {
        static VU1CompiledProgram program{};
        static bool registered = false;
        if (registered)
            return;
        registered = true;
        program.codeHash = vu1CodeHash(image, PS2_VU1_CODE_SIZE);
        program.name = "unit test program";
        program.blocks[0x00u >> 3] = synthBlock0000;
        program.blocks[0x20u >> 3] = synthBlock0020;
        program.blocks[0x40u >> 3] = synthBlock0040;
        vu1RegisterCompiledProgram(&program);
    }

    struct SynthResult
    {
        VU1State state{};
        std::vector<uint8_t> data;
        int blockCalls = 0; // translated blocks entered by this run
    };

    // Runs the program from `startPc` with a budget of `maxCycles`. With `translated` false the micro memory carries one
    // more (never executed) word, which gives it another hash, so the interpreter runs it.
    SynthResult runSynthProgram(bool translated, uint32_t startPc, uint64_t maxCycles)
    {
        SynthResult result;
        Vu1Fixture fx;
        if (!fx.initialize())
            return result;
        writeSynthProgram(fx.code);
        registerSynthProgram(fx.code);
        if (!translated)
            std::memset(fx.code + PS2_VU1_CODE_SIZE - 8u, 0xA5, 8u);
        const float first[4] = {1.5f, 2.5f, -3.25f, 4.0f};
        const float second[4] = {0.5f, -1.0f, 8.0f, 0.125f};
        std::memcpy(fx.data, first, sizeof(first));
        std::memcpy(fx.data + 16u, second, sizeof(second));

        VU1Interpreter vu1;
        const int callsBefore = g_synthBlockCalls;
        vu1.execute(fx.code, PS2_VU1_CODE_SIZE, fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem, startPc, 0u, 0u, maxCycles);
        result.state = vu1.state();
        result.data.assign(fx.data, fx.data + PS2_VU1_DATA_SIZE);
        result.blockCalls = g_synthBlockCalls - callsBefore;
        return result;
    }

    bool vu1ArchStateEqual(const VU1State &a, const VU1State &b)
    {
        return std::memcmp(a.vf, b.vf, sizeof(a.vf)) == 0 && std::memcmp(a.vi, b.vi, sizeof(a.vi)) == 0 &&
               std::memcmp(a.acc, b.acc, sizeof(a.acc)) == 0 && std::memcmp(&a.q, &b.q, sizeof(a.q)) == 0 &&
               std::memcmp(&a.p, &b.p, sizeof(a.p)) == 0 && std::memcmp(&a.i, &b.i, sizeof(a.i)) == 0 &&
               a.r == b.r && a.pc == b.pc && a.mac == b.mac && a.clip == b.clip && a.status == b.status &&
               a.cycles == b.cycles && a.ebit == b.ebit && a.branchPending == b.branchPending &&
               a.branchTarget == b.branchTarget;
    }
    // A second program for the fixed-schedule path (VU1FmacOps::fastBlock): register stalls, flag reads (of events of
    // the same block and of the previous one), a divide read before and after it lands, a loop whose branch reads the
    // old value of its counter, a block entered with a divide in flight and one the entry guard has to refuse.
    int g_fastBlockMask = 0;

    template <int Id, uint32_t Pc, uint64_t... Words>
    struct FastSynthBlock
    {
        static SynthStatus run(VU1Interpreter &vu, const SynthCtx &c)
        {
            ++g_synthBlockCalls;
            if (SynthOps::fastBlock<Pc, Words...>(vu, c))
            {
                g_fastBlockMask |= 1 << Id;
                return SynthStatus::Boundary;
            }
            return chain(vu, c, std::make_index_sequence<sizeof...(Words)>{});
        }

        template <size_t... I>
        static SynthStatus chain(VU1Interpreter &vu, const SynthCtx &c, std::index_sequence<I...>)
        {
            SynthStatus status = SynthStatus::Issued;
            static_cast<void>(((status = SynthOps::pair<Pc + 8u * I, static_cast<uint32_t>(Words >> 32),
                                                        static_cast<uint32_t>(Words)>(vu, c),
                                status == SynthStatus::Issued) &&
                               ...));
            return status == SynthStatus::Issued ? SynthStatus::Boundary : status;
        }

        static void add(uint8_t *code, VU1CompiledProgram *program)
        {
            const uint64_t words[] = {Words...};
            std::memcpy(code + Pc, words, sizeof(words));
            if (program != nullptr)
                program->blocks[Pc >> 3] = run;
        }
    };

    constexpr uint64_t vuPair(uint32_t lower, uint32_t upper)
    {
        return packVuInstructionPair(lower, upper);
    }
    constexpr uint64_t vuLow(uint32_t lower) { return vuPair(lower, kVuUpperNop); }
    constexpr uint64_t vuUp(uint32_t upper) { return vuPair(kSynthLowerNop, upper); }
    constexpr uint64_t kPairNop = vuPair(kSynthLowerNop, kVuUpperNop);

    constexpr uint32_t kFmand4 = makeVuFlagRegister(0x1Au, 4u, 13u);
    constexpr uint32_t kFsand5 = makeVuFlagImmediate(0x16u, 5u, 0xFFFu);
    constexpr uint32_t kFcand = (0x12u << 25) | 0x3FFFFu;
    constexpr uint32_t kFcget7 = makeVuFlagRegister(0x1Cu, 7u, 0u);
    constexpr uint32_t kWaitq = makeVuLowerSpecial(0x3Bu, 0u);

    using FastA = FastSynthBlock<0, 0x000u,
        vuLow(makeVuLq(0xFu, 1u, 0u, 0)), vuLow(makeVuLq(0xFu, 2u, 0u, 1)), vuLow(makeVuIaddiu(2u, 0u, 3)),
        vuLow(makeVuIaddiu(13u, 0u, 0x7FF)), vuLow(makeVuIaddiu(6u, 0u, 0)), kPairNop>;
    using FastB = FastSynthBlock<1, 0x030u,
        vuPair(makeVuIaddiu(6u, 6u, 1), makeVuUpper(0x28u, 0xFu, 2u, 1u, 3u)),       // ADD vf3, vf1, vf2
        vuPair(makeVuSq(0xFu, 3u, 6u, 4), makeVuUpper(0x2Au, 0xFu, 1u, 3u, 4u)),     // MUL vf4, vf3, vf1
        vuPair(makeVuIlw(0x8u, 3u, 0u, 2), makeVuUpperSpecial(0x1Fu, 0xEu, 2u, 4u)), // CLIPw vf4, vf2
        vuPair(makeVuDiv(1u, 2u, 0u, 1u), makeVuUpperSpecial(0x2Au, 0xFu, 2u, 1u)),  // MULA acc, vf1, vf2
        vuPair(kFmand4, makeVuUpper(0x29u, 0xFu, 2u, 3u, 5u)),                       // MADD vf5, vf3, vf2
        vuPair(kFsand5, makeVuUpper(0x2Cu, 0xAu, 2u, 2u, 6u)),                       // SUB.xz vf6, vf2, vf2
        vuPair(kFcand, makeVuUpper(0x1Cu, 0xFu, 0u, 1u, 7u)),                        // MULq vf7, vf1
        vuPair(makeVuSq(0xFu, 7u, 3u, 8), makeVuUpper(0x2Cu, 0xFu, 3u, 1u, 8u)),     // SUB vf8, vf1, vf3
        vuPair(kWaitq, makeVuUpper(0x2Bu, 0xFu, 2u, 1u, 9u)),                        // MAX vf9, vf1, vf2
        vuPair(kFcget7, makeVuUpper(0x1Cu, 0xFu, 0u, 2u, 10u)),                      // MULq vf10, vf2
        vuPair(makeVuSq(0xFu, 10u, 3u, 12), makeVuUpperSpecial(0x15u, 0xFu, 11u, 1u)), // FTOI4 vf11, vf1
        vuPair(makeVuFlagRegister(0x1Au, 8u, 13u), makeVuUpper(0x2Eu, 0xEu, 2u, 1u, 12u)), // OPMSUB vf12, vf1, vf2
        vuLow(makeVuIaddiu(9u, 9u, 1)),
        vuLow(makeVuIbne(9u, 2u, -14)),
        vuPair(makeVuSq(0xFu, 5u, 3u, 16), makeVuUpper(0x28u, 0xFu, 5u, 6u, 13u))>;  // ADD vf13, vf6, vf5
    using FastC = FastSynthBlock<2, 0x0A8u,
        vuLow(makeVuFlagRegister(0x1Au, 10u, 13u)), vuLow(makeVuFlagImmediate(0x16u, 11u, 0xFFFu)),
        vuLow(makeVuFlagRegister(0x1Cu, 12u, 0u)), vuUp(makeVuUpper(0x28u, 0xFu, 8u, 13u, 14u)),
        vuLow(makeVuBranch(1)),
        vuPair(makeVuDiv(2u, 1u, 2u, 1u), makeVuUpper(0x28u, 0xFu, 1u, 14u, 15u))>;
    using FastD = FastSynthBlock<3, 0x0D8u,
        vuUp(makeVuUpper(0x1Cu, 0xFu, 0u, 1u, 17u)), vuUp(makeVuUpper(0x28u, 0xFu, 2u, 2u, 18u)),
        kPairNop, kPairNop, kPairNop, kPairNop, kPairNop,
        vuUp(makeVuUpper(0x1Cu, 0xFu, 0u, 1u, 19u)),
        vuLow(makeVuBranch(1)),
        vuPair(makeVuSq(0xFu, 19u, 0u, 24), makeVuUpper(0x28u, 0xFu, 1u, 19u, 20u))>;
    using FastE = FastSynthBlock<4, 0x128u,
        vuUp(makeVuUpper(0x28u, 0xFu, 1u, 20u, 21u)), vuLow(makeVuBranch(1)),
        vuLow(makeVuSq(0xFu, 21u, 0u, 28))>;
    using FastF = FastSynthBlock<5, 0x140u, vuUp(kVuUpperNop | (1u << 30)), kPairNop>;

    struct FastResult
    {
        VU1State state{};
        std::vector<uint8_t> data;
        int fastMask = 0;
    };

    FastResult runFastProgram(bool translated, const float first[4], const float second[4], uint32_t startPc,
                              uint64_t maxCycles)
    {
        static VU1CompiledProgram program{};
        static bool registered = false;
        FastResult result;
        Vu1Fixture fx;
        if (!fx.initialize())
            return result;
        VU1CompiledProgram *target = registered ? nullptr : &program;
        FastA::add(fx.code, target);
        FastB::add(fx.code, target);
        FastC::add(fx.code, target);
        FastD::add(fx.code, target);
        FastE::add(fx.code, target);
        FastF::add(fx.code, target);
        if (!registered)
        {
            registered = true;
            program.codeHash = vu1CodeHash(fx.code, PS2_VU1_CODE_SIZE);
            program.name = "unit test program (fixed schedule)";
            vu1RegisterCompiledProgram(&program);
        }
        if (!translated)
            std::memset(fx.code + PS2_VU1_CODE_SIZE - 8u, 0xA5, 8u);
        std::memcpy(fx.data, first, 16u);
        std::memcpy(fx.data + 16u, second, 16u);
        const int32_t base = 3;
        std::memcpy(fx.data + 32u, &base, sizeof(base));

        VU1Interpreter vu1;
        g_fastBlockMask = 0;
        vu1.execute(fx.code, PS2_VU1_CODE_SIZE, fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem, startPc, 0u, 0u, maxCycles);
        result.state = vu1.state();
        result.data.assign(fx.data, fx.data + PS2_VU1_DATA_SIZE);
        result.fastMask = g_fastBlockMask;
        return result;
    }

}
#endif

void register_ps2_vu1_tests()
{
    MiniTest::Case("PS2VU1", [](TestCase &tc)
    {
#if defined(PS2X_VU1_FAST_FMAC)
        tc.Run("a translated microprogram behaves exactly like the interpreter", [](TestCase &t)
        {
            struct Scenario
            {
                const char *name;
                uint32_t startPc;
                uint64_t maxCycles;
            };
            // Budgets above the 16-cycle pipelined-write window start with translated blocks; the ones below end
            // inside the loop, in the middle of a block, or right after the first pair of one.
            const Scenario scenarios[] = {
                {"runs to the E bit", 0x00u, 10000u},
                {"enters in the middle of a block", 0x10u, 10000u},
                {"budget ends inside the loop", 0x00u, 40u},
                {"budget ends inside the first loop pass", 0x00u, 22u},
                {"budget ends after the first pair", 0x00u, 17u},
            };
            // PS2X_VU1_COMPILED=0 turns translated programs off for A/B timing; the results must still agree.
            const char *compiledSwitch = std::getenv("PS2X_VU1_COMPILED");
            const bool translatedEnabled = !(compiledSwitch != nullptr && compiledSwitch[0] == '0');
            for (const Scenario &scenario : scenarios)
            {
                const SynthResult translated = runSynthProgram(true, scenario.startPc, scenario.maxCycles);
                const SynthResult interpreted = runSynthProgram(false, scenario.startPc, scenario.maxCycles);
                if (translatedEnabled)
                    t.IsTrue(translated.blockCalls > 0, std::string(scenario.name) + ": the translated blocks should run");
                t.Equals(interpreted.blockCalls, 0, std::string(scenario.name) + ": another image should be interpreted");
                t.IsTrue(vu1ArchStateEqual(translated.state, interpreted.state),
                         std::string(scenario.name) + ": registers, flags, PC and cycle count should match");
                t.IsTrue(translated.data == interpreted.data,
                         std::string(scenario.name) + ": data memory should match");
            }
            // The full run ends through the E bit and leaves the loop's results behind.
            const SynthResult full = runSynthProgram(true, 0x00u, 10000u);
            t.Equals(full.state.vi[1], 3, "the loop should count to three");
            t.IsTrue(full.state.ebit == false, "a finished program should clear the E-bit state");
        });

        tc.Run("fixed-schedule translated blocks behave exactly like the interpreter", [](TestCase &t)
        {
            const float values[3][2][4] = {
                {{1.5f, 2.5f, -3.25f, 4.0f}, {0.5f, -1.0f, 8.0f, 0.125f}},
                {{0.0f, -2.0f, 0.0f, 1.0f}, {3.0f, 0.0f, -0.0f, 2.0f}},          // zero flags, divide by zero
                {{3.0e38f, 1.0e-38f, 2.0f, 1.0f}, {3.0e38f, 1.0e-38f, -2.0f, 1.0f}}, // overflow / underflow lanes
            };
            const uint64_t budgets[] = {100000u, 40u, 55u, 70u, 90u, 130u};
            const char *compiledSwitch = std::getenv("PS2X_VU1_COMPILED");
            const bool translatedEnabled = !(compiledSwitch != nullptr && compiledSwitch[0] == '0');
            for (int set = 0; set < 3; ++set)
            {
                for (const uint64_t budget : budgets)
                {
                    for (const uint32_t startPc : {0x00u, 0x10u})
                    {
                        const std::string name = "values " + std::to_string(set) + ", budget " + std::to_string(budget) +
                                                 ", start " + std::to_string(startPc);
                        const FastResult translated =
                            runFastProgram(true, values[set][0], values[set][1], startPc, budget);
                        const FastResult interpreted =
                            runFastProgram(false, values[set][0], values[set][1], startPc, budget);
                        t.IsTrue(vu1ArchStateEqual(translated.state, interpreted.state),
                                 name + ": registers, flags, PC and cycle count should match");
                        t.IsTrue(translated.data == interpreted.data, name + ": data memory should match");
                    }
                }
            }
            // Blocks A-D take the fixed-schedule path; E is entered with a result it reads still in flight and F ends
            // the program, so both go pair by pair.
            if (translatedEnabled)
                t.Equals(runFastProgram(true, values[0][0], values[0][1], 0u, 100000u).fastMask, 0x0F,
                         "blocks A to D should run on the fixed schedule");
        });

#endif

        tc.Run("upper ADD applies the destination mask", [](TestCase &t)
        {
            Vu1Fixture fx;
            t.IsTrue(fx.initialize(), "VU1 fixture should initialize");

            writeVuInstructionPair(fx.code, 0u, 0u, makeVuUpper(0x28u, 0xAu, 2u, 1u, 3u)); // ADD.xz vf3, vf1, vf2

            VU1Interpreter vu1;
            vu1.state().vf[1][0] = 1.0f;
            vu1.state().vf[1][1] = 2.0f;
            vu1.state().vf[1][2] = 3.0f;
            vu1.state().vf[1][3] = 4.0f;
            vu1.state().vf[2][0] = 10.0f;
            vu1.state().vf[2][1] = 20.0f;
            vu1.state().vf[2][2] = 30.0f;
            vu1.state().vf[2][3] = 40.0f;
            vu1.state().vf[3][0] = -1.0f;
            vu1.state().vf[3][1] = -2.0f;
            vu1.state().vf[3][2] = -3.0f;
            vu1.state().vf[3][3] = -4.0f;

            vu1.execute(fx.code, PS2_VU1_CODE_SIZE, fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem, 0u, 0u, 0u, 1u);

            t.Equals(vu1.state().vf[3][0], -1.0f,
                     "FMAC destination must remain hidden before its four-cycle writeback");
            vu1.resume(fx.code, PS2_VU1_CODE_SIZE, fx.data, PS2_VU1_DATA_SIZE,
                       fx.gs, &fx.mem, 0u, 0u, 3u);
            t.Equals(vu1.state().vf[3][0], 11.0f, "ADD.x should write x");
            t.Equals(vu1.state().vf[3][1], -2.0f, "ADD.xz should preserve y");
            t.Equals(vu1.state().vf[3][2], 33.0f, "ADD.xz should write z");
            t.Equals(vu1.state().vf[3][3], -4.0f, "ADD.xz should preserve w");
        });

        tc.Run("LOI commits the lower immediate after the upper instruction", [](TestCase &t)
        {
            Vu1Fixture fx;
            t.IsTrue(fx.initialize(), "VU1 fixture should initialize");

            const float newI = 7.0f;
            uint32_t lowerImmediate = 0u;
            std::memcpy(&lowerImmediate, &newI, sizeof(newI));
            const uint32_t upperAddiWithIBit = makeVuUpper(0x22u, 0xFu, 0u, 1u, 2u) | 0x80000000u; // ADDi.xyzw vf2, vf1
            writeVuInstructionPair(fx.code, 0u, lowerImmediate, upperAddiWithIBit);

            VU1Interpreter vu1;
            vu1.state().i = 2.0f;
            vu1.state().vf[1][0] = 1.0f;
            vu1.state().vf[1][1] = 2.0f;
            vu1.state().vf[1][2] = 3.0f;
            vu1.state().vf[1][3] = 4.0f;

            vu1.execute(fx.code, PS2_VU1_CODE_SIZE, fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem, 0u, 0u, 0u, 1u);

            t.Equals(vu1.state().vf[2][0], 0.0f,
                     "ADDi result should remain in the FMAC pipeline");
            t.Equals(vu1.state().i, 7.0f,
                     "LOI should become visible after the upper from the same pair");
            vu1.resume(fx.code, PS2_VU1_CODE_SIZE, fx.data, PS2_VU1_DATA_SIZE,
                       fx.gs, &fx.mem, 0u, 0u, 3u);
            t.Equals(vu1.state().vf[2][0], 3.0f, "ADDi should use old I for x");
            t.Equals(vu1.state().vf[2][1], 4.0f, "ADDi should use old I for y");
            t.Equals(vu1.state().vf[2][2], 5.0f, "ADDi should use old I for z");
            t.Equals(vu1.state().vf[2][3], 6.0f, "ADDi should use old I for w");
            t.Equals(vu1.state().i, 7.0f, "LOI should commit lower immediate into I after upper execution");
        });

        tc.Run("ITOF converts the raw signed integer bits without float normalization", [](TestCase &t)
        {
            Vu1Fixture fx;
            t.IsTrue(fx.initialize(), "VU1 fixture should initialize");

            writeVuInstructionPair(
                fx.code, 0u, 0u,
                makeVuUpperSpecial(0x10u, 0xFu, 2u, 1u));

            VU1Interpreter vu1;
            const int32_t raw[4] = {1, -16, 4096, -32768};
            std::memcpy(vu1.state().vf[1], raw, sizeof(raw));
            vu1.execute(fx.code, PS2_VU1_CODE_SIZE,
                        fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem,
                        0u, 0u, 0u, 4u);

            t.Equals(vu1.state().vf[2][0], 1.0f,
                     "ITOF0 must not flush an integer bit pattern that resembles a denormal");
            t.Equals(vu1.state().vf[2][1], -16.0f,
                     "ITOF0 must preserve negative integer bit patterns");
            t.Equals(vu1.state().vf[2][2], 4096.0f,
                     "ITOF0 should convert positive fixed-point source bits");
            t.Equals(vu1.state().vf[2][3], -32768.0f,
                     "ITOF0 should convert negative fixed-point source bits");
        });

        tc.Run("MTIR decodes fsf as a component selector", [](TestCase &t)
        {
            Vu1Fixture fx;
            t.IsTrue(fx.initialize(), "VU1 fixture should initialize");

            for (uint32_t component = 0; component < 4u; ++component)
            {
                writeVuInstructionPair(
                    fx.code, component * 8u,
                    makeVuLowerSpecial(0x3Cu, 1u,
                                       static_cast<uint8_t>(component + 2u),
                                       0u,
                                       static_cast<uint8_t>(component)),
                    kVuUpperNop);
            }

            VU1Interpreter vu1;
            const uint32_t raw[4] = {0x00001111u, 0x00002222u, 0x00003333u, 0x00004444u};
            std::memcpy(vu1.state().vf[1], raw, sizeof(raw));
            vu1.execute(fx.code, PS2_VU1_CODE_SIZE,
                        fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem,
                        0u, 0u, 0u, 4u);

            t.Equals(vu1.state().vi[2], 0x1111,
                     "MTIR fsf=x should read VF.x");
            t.Equals(vu1.state().vi[3], 0x2222,
                     "MTIR fsf=y should read VF.y");
            t.Equals(vu1.state().vi[4], 0x3333,
                     "MTIR fsf=z should read VF.z");
            t.Equals(vu1.state().vi[5], 0x4444,
                     "MTIR fsf=w should read VF.w");
        });

        tc.Run("LQ and SQ use VI qword addressing and destination masks", [](TestCase &t)
        {
            Vu1Fixture fx;
            t.IsTrue(fx.initialize(), "VU1 fixture should initialize");

            const float sourceQw[4] = {10.0f, 20.0f, 30.0f, 40.0f};
            const float destQw[4] = {-1.0f, -2.0f, -3.0f, -4.0f};
            writeVuQword(fx.data, 3u, sourceQw);
            writeVuQword(fx.data, 5u, destQw);
            writeVuInstructionPair(fx.code, 0u, makeVuLq(0x5u, 4u, 1u, 1), kVuUpperNop); // LQ.yw vf4, 1(vi1)
            writeVuInstructionPair(fx.code, 8u, makeVuSq(0xAu, 4u, 2u, 1), kVuUpperNop); // SQ.xz vf4, 1(vi2)

            VU1Interpreter vu1;
            vu1.state().vi[1] = 2;
            vu1.state().vi[2] = 4;
            vu1.state().vf[4][0] = 100.0f;
            vu1.state().vf[4][1] = 200.0f;
            vu1.state().vf[4][2] = 300.0f;
            vu1.state().vf[4][3] = 400.0f;

            vu1.execute(fx.code, PS2_VU1_CODE_SIZE, fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem, 0u, 0u, 0u, 3u);

            t.Equals(vu1.state().vf[4][1], 200.0f,
                     "LQ result should remain hidden before its fourth cycle");
            vu1.resume(fx.code, PS2_VU1_CODE_SIZE, fx.data, PS2_VU1_DATA_SIZE,
                       fx.gs, &fx.mem, 0u, 0u, 1u);
            t.Equals(vu1.state().vf[4][0], 100.0f, "LQ.yw should preserve x");
            t.Equals(vu1.state().vf[4][1], 20.0f, "LQ.yw should load y");
            t.Equals(vu1.state().vf[4][2], 300.0f, "LQ.yw should preserve z");
            t.Equals(vu1.state().vf[4][3], 40.0f, "LQ.yw should load w");

            float stored[4] = {};
            readVuQword(fx.data, 5u, stored);
            t.Equals(stored[0], 100.0f, "SQ.xz should store x");
            t.Equals(stored[1], -2.0f, "SQ.xz should preserve y");
            t.Equals(stored[2], 300.0f, "SQ.xz should store z");
            t.Equals(stored[3], -4.0f, "SQ.xz should preserve w");
            t.Equals(vu1.state().cycles, static_cast<uint64_t>(4u),
                     "disjoint LQ/SQ lanes should issue without delaying LQ writeback");
        });

        tc.Run("integer lower ops keep VI0 hardwired to zero", [](TestCase &t)
        {
            Vu1Fixture fx;
            t.IsTrue(fx.initialize(), "VU1 fixture should initialize");

            writeVuInstructionPair(fx.code, 0u, makeVuIaddiu(2u, 1u, 5), kVuUpperNop);      // IADDIU vi2, vi1, 5
            writeVuInstructionPair(fx.code, 8u, makeVuIaddiu(0u, 2u, 7), kVuUpperNop);      // IADDIU vi0, vi2, 7
            writeVuInstructionPair(fx.code, 16u, makeVuLowerDirect(0x30u, 2u, 1u, 3u), kVuUpperNop); // IADD vi3, vi2, vi1

            VU1Interpreter vu1;
            vu1.state().vi[0] = 99;
            vu1.state().vi[1] = 10;

            vu1.execute(fx.code, PS2_VU1_CODE_SIZE, fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem, 0u, 0u, 0u, 3u);

            t.Equals(vu1.state().vi[2], 15, "IADDIU should add signed immediate to VI source");
            t.Equals(vu1.state().vi[3], 25, "IADD should add VI source registers");
            t.Equals(vu1.state().vi[0], 0, "VI0 should remain hardwired to zero");
        });

        tc.Run("XTOP and XITOP expose VIF TOP values to VI registers", [](TestCase &t)
        {
            Vu1Fixture fx;
            t.IsTrue(fx.initialize(), "VU1 fixture should initialize");

            writeVuInstructionPair(fx.code, 0u, makeVuLowerSpecial(0x68u, 0u, 2u), kVuUpperNop); // XTOP vi2
            writeVuInstructionPair(fx.code, 8u, makeVuLowerSpecial(0x69u, 0u, 3u), kVuUpperNop); // XITOP vi3

            VU1Interpreter vu1;
            vu1.execute(fx.code, PS2_VU1_CODE_SIZE, fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem, 0u, 0x123u, 0x2ABu, 2u);

            t.Equals(vu1.state().vi[2], 0x123, "XTOP should move TOP into the target VI register");
            t.Equals(vu1.state().vi[3], 0x2AB, "XITOP should move ITOP into the target VI register");
        });

        tc.Run("lower branch commits after one delay-slot instruction", [](TestCase &t)
        {
            Vu1Fixture fx;
            t.IsTrue(fx.initialize(), "VU1 fixture should initialize");

            writeVuInstructionPair(fx.code, 0u, makeVuBranch(2), kVuUpperNop);              // target pc = 24
            writeVuInstructionPair(fx.code, 8u, makeVuIaddiu(1u, 0u, 1), kVuUpperNop);      // delay slot
            writeVuInstructionPair(fx.code, 16u, makeVuIaddiu(2u, 0u, 99), kVuUpperNop);    // skipped
            writeVuInstructionPair(fx.code, 24u, makeVuIaddiu(3u, 0u, 7), kVuUpperNop);     // branch target

            VU1Interpreter vu1;
            vu1.execute(fx.code, PS2_VU1_CODE_SIZE, fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem, 0u, 0u, 0u, 3u);

            t.Equals(vu1.state().vi[1], 1, "branch delay slot should execute");
            t.Equals(vu1.state().vi[2], 0, "instruction between delay slot and target should be skipped");
            t.Equals(vu1.state().vi[3], 7, "branch target should execute after the delay slot");
        });

        tc.Run("lower side sees old VF value when upper writes the same register", [](TestCase &t)
        {
            Vu1Fixture fx;
            t.IsTrue(fx.initialize(), "VU1 fixture should initialize");

            writeVuInstructionPair(fx.code,
                                   0u,
                                   makeVuSq(0xFu, 1u, 1u, 0),                 // SQ.xyzw vf1, 0(vi1)
                                   makeVuUpper(0x28u, 0xFu, 3u, 2u, 1u));     // ADD.xyzw vf1, vf2, vf3

            VU1Interpreter vu1;
            vu1.state().vi[1] = 6;
            vu1.state().vf[1][0] = 1.0f;
            vu1.state().vf[1][1] = 2.0f;
            vu1.state().vf[1][2] = 3.0f;
            vu1.state().vf[1][3] = 4.0f;
            vu1.state().vf[2][0] = 10.0f;
            vu1.state().vf[2][1] = 20.0f;
            vu1.state().vf[2][2] = 30.0f;
            vu1.state().vf[2][3] = 40.0f;
            vu1.state().vf[3][0] = 100.0f;
            vu1.state().vf[3][1] = 200.0f;
            vu1.state().vf[3][2] = 300.0f;
            vu1.state().vf[3][3] = 400.0f;

            vu1.execute(fx.code, PS2_VU1_CODE_SIZE, fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem, 0u, 0u, 0u, 2u);

            float stored[4] = {};
            readVuQword(fx.data, 6u, stored);
            t.Equals(stored[0], 1.0f, "SQ should observe old VF value for x");
            t.Equals(stored[1], 2.0f, "SQ should observe old VF value for y");
            t.Equals(stored[2], 3.0f, "SQ should observe old VF value for z");
            t.Equals(stored[3], 4.0f, "SQ should observe old VF value for w");
            vu1.resume(fx.code, PS2_VU1_CODE_SIZE, fx.data, PS2_VU1_DATA_SIZE,
                       fx.gs, &fx.mem, 0u, 0u, 2u);
            t.Equals(vu1.state().vf[1][0], 110.0f, "upper ADD should write x after lower read");
            t.Equals(vu1.state().vf[1][1], 220.0f, "upper ADD should write y after lower read");
            t.Equals(vu1.state().vf[1][2], 330.0f, "upper ADD should write z after lower read");
            t.Equals(vu1.state().vf[1][3], 440.0f, "upper ADD should write w after lower read");
        });

        tc.Run("upper suppresses only the colliding lower VF write", [](TestCase &t)
        {
            Vu1Fixture fx;
            t.IsTrue(fx.initialize(), "VU1 fixture should initialize");

            const float loaded[4] = {90.0f, 91.0f, 92.0f, 93.0f};
            writeVuQword(fx.data, 5u, loaded);
            writeVuInstructionPair(
                fx.code,
                0u,
                makeVuLowerSpecial(0x34u, 1u, 1u, 0u, 0xFu),
                makeVuUpper(0x28u, 0x8u, 3u, 2u, 1u));

            VU1Interpreter vu1;
            vu1.state().vi[1] = 5;
            vu1.state().vf[1][0] = 1.0f;
            vu1.state().vf[1][1] = 2.0f;
            vu1.state().vf[1][2] = 3.0f;
            vu1.state().vf[1][3] = 4.0f;
            vu1.state().vf[2][0] = 10.0f;
            vu1.state().vf[3][0] = 100.0f;

            vu1.execute(fx.code, PS2_VU1_CODE_SIZE,
                        fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem,
                        0u, 0u, 0u, 1u);

            t.Equals(vu1.state().vf[1][0], 1.0f,
                     "upper write should remain pending until the FMAC writeback cycle");
            t.Equals(vu1.state().vi[1], 6,
                     "LQI post-increment should commit after one cycle");
            vu1.resume(fx.code, PS2_VU1_CODE_SIZE,
                       fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem,
                       0u, 0u, 3u);
            t.Equals(vu1.state().vf[1][0], 110.0f,
                     "upper x should be written");
            t.Equals(vu1.state().vf[1][1], 2.0f,
                     "discarded lower must not leak y into the upper result");
            t.Equals(vu1.state().vf[1][2], 3.0f,
                     "discarded lower must not leak z into the upper result");
            t.Equals(vu1.state().vf[1][3], 4.0f,
                      "discarded lower must not leak w into the upper result");
            t.Equals(vu1.state().vi[1], 6,
                     "LQI post-increment must survive suppression of its colliding VF write");
        });

        tc.Run("upper and lower both read the pre-pair VF state", [](TestCase &t)
        {
            Vu1Fixture fx;
            t.IsTrue(fx.initialize(), "VU1 fixture should initialize");

            writeVuInstructionPair(
                fx.code, 0u,
                makeVuLowerSpecial(0x30u, 1u, 2u, 0u, 0x8u),
                makeVuUpper(0x28u, 0x8u, 3u, 2u, 1u));

            VU1Interpreter vu1;
            vu1.state().vf[1][0] = 10.0f;
            vu1.state().vf[2][0] = 20.0f;
            vu1.state().vf[3][0] = 1.0f;
            vu1.execute(fx.code, PS2_VU1_CODE_SIZE,
                        fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem,
                        0u, 0u, 0u, 1u);

            vu1.resume(fx.code, PS2_VU1_CODE_SIZE,
                       fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem,
                       0u, 0u, 3u);
            t.Equals(vu1.state().vf[1][0], 21.0f,
                     "upper must read vf2 before lower MOVE overwrites it");
            t.Equals(vu1.state().vf[2][0], 10.0f,
                     "lower must read vf1 before upper ADD overwrites it");
        });

        tc.Run("FMAC dependency stalls only the lanes that are read", [](TestCase &t)
        {
            Vu1Fixture fx;
            t.IsTrue(fx.initialize(), "VU1 fixture should initialize");

            writeVuInstructionPair(
                fx.code, 0u, 0u,
                makeVuUpper(0x28u, 0x8u, 2u, 1u, 3u));
            writeVuInstructionPair(
                fx.code, 8u, 0u,
                makeVuUpper(0x28u, 0x8u, 2u, 3u, 4u));

            VU1Interpreter vu1;
            vu1.state().vf[1][0] = 1.0f;
            vu1.state().vf[2][0] = 2.0f;
            vu1.execute(fx.code, PS2_VU1_CODE_SIZE,
                        fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem,
                        0u, 0u, 0u, 5u);

            t.Equals(vu1.state().vf[4][0], 0.0f,
                     "the dependent result should remain pending until its own writeback");
            vu1.resume(fx.code, PS2_VU1_CODE_SIZE,
                       fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem,
                       0u, 0u, 3u);
            t.Equals(vu1.state().vf[4][0], 5.0f,
                     "dependent ADD should consume the completed x lane");
            t.Equals(vu1.state().cycles, static_cast<uint64_t>(8u),
                     "dependency stall and the dependent FMAC writeback must both consume cycles");
        });

        // The dest field of OPMSUB/OPMULA only selects the result lanes: the cross product reads the xyz
        // lanes of fs and ft (and of ACC for OPMSUB) and the w lanes feed the sticky product flags. The
        // dependency check has to cover every lane that is read, whatever the dest field says.
        tc.Run("OPMSUB and OPMULA wait for every lane of fs and ft that they read", [](TestCase &t)
        {
            struct Case
            {
                const char *name;
                uint8_t producerDest; // lanes of vf5 written by the in-flight ADD
                uint32_t consumer;    // OPMSUB/OPMULA reading vf5
                bool accumulates;     // OPMSUB (result in vf6) or OPMULA (result in ACC)
            };
            const Case cases[] = {
                {"OPMSUB.z waits for vf5.x", 0x8u, makeVuUpper(0x2Eu, 0x2u, 7u, 5u, 6u), true},
                {"OPMSUB.xyz waits for vf5.w", 0x1u, makeVuUpper(0x2Eu, 0xEu, 7u, 5u, 6u), true},
                {"OPMULA.z waits for vf5.x", 0x8u, makeVuUpperSpecial(0x2Eu, 0x2u, 7u, 5u), false},
                {"OPMULA.xyz waits for vf5.w", 0x1u, makeVuUpperSpecial(0x2Eu, 0xEu, 7u, 5u), false},
            };
            for (const Case &testCase : cases)
            {
                for (const uint32_t window : {0u, 16u, 0xFFFFFFFFu})
                {
                    Vu1Fixture fx;
                    t.IsTrue(fx.initialize(), "VU1 fixture should initialize");
                    // vf5 (the lanes in producerDest) = vf1 + vf2 becomes visible four cycles after it issues.
                    writeVuInstructionPair(fx.code, 0u, 0u, makeVuUpper(0x28u, testCase.producerDest, 2u, 1u, 5u));
                    writeVuInstructionPair(fx.code, 8u, 0u, testCase.consumer);

                    auto seed = [](VU1Interpreter &vu1, uint32_t windowCycles)
                    {
                        vu1.setPipelinedWriteWindow(windowCycles);
                        VU1State &state = vu1.state();
                        for (uint32_t lane = 0u; lane < 4u; ++lane)
                        {
                            state.vf[1][lane] = 1.0f;
                            state.vf[2][lane] = 2.0f;
                            state.vf[5][lane] = 0.0f;
                            state.vf[7][lane] = 10.0f;
                            state.acc[lane] = 100.0f;
                        }
                    };

                    VU1Interpreter early;
                    seed(early, window);
                    early.execute(fx.code, PS2_VU1_CODE_SIZE, fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem,
                                  0u, 0u, 0u, 3u);
                    t.Equals(early.state().pc, 8u,
                             std::string(testCase.name) + ": the consumer must still be waiting for vf5");

                    VU1Interpreter full;
                    seed(full, window);
                    full.execute(fx.code, PS2_VU1_CODE_SIZE, fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem,
                                 0u, 0u, 0u, 16u);
                    if (testCase.producerDest == 0x8u)
                    {
                        // result.z = ACC.z - vf5.x * vf7.y (OPMULA: vf5.x * vf7.y), with vf5.x = 1 + 2.
                        const float expected = testCase.accumulates ? 70.0f : 30.0f;
                        t.Equals(testCase.accumulates ? full.state().vf[6][2] : full.state().acc[2], expected,
                                 std::string(testCase.name) + ": the cross product must use the new vf5.x");
                    }
                }
            }
        });

        tc.Run("ACC forwarding feeds the next upper instruction without a dependency stall", [](TestCase &t)
        {
            Vu1Fixture fx;
            t.IsTrue(fx.initialize(), "VU1 fixture should initialize");

            writeVuInstructionPair(
                fx.code, 0u, 0u,
                makeVuUpperSpecial(0x28u, 0x8u, 2u, 1u)); // ADDA.x acc, vf1, vf2
            writeVuInstructionPair(
                fx.code, 8u, 0u,
                makeVuUpper(0x29u, 0x8u, 4u, 3u, 5u)); // MADD.x vf5, vf3, vf4

            VU1Interpreter vu1;
            vu1.state().vf[1][0] = 1.0f;
            vu1.state().vf[2][0] = 10.0f;
            vu1.state().vf[3][0] = 2.0f;
            vu1.state().vf[4][0] = 3.0f;
            vu1.execute(fx.code, PS2_VU1_CODE_SIZE,
                        fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem,
                        0u, 0u, 0u, 5u);

            t.Equals(vu1.state().acc[0], 11.0f,
                     "ADDA should forward ACC to the following upper instruction");
            t.Equals(vu1.state().vf[5][0], 17.0f,
                     "MADD should consume the forwarded ACC value without stalling");
            t.Equals(vu1.state().cycles, static_cast<uint64_t>(5u),
                     "ACC forwarding must not introduce a four-cycle dependency stall");
        });

        tc.Run("ILW result becomes visible after four cycles before IALU consumes it", [](TestCase &t)
        {
            Vu1Fixture fx;
            t.IsTrue(fx.initialize(), "VU1 fixture should initialize");

            const uint32_t source[4] = {0x1234u, 0u, 0u, 0u};
            std::memcpy(fx.data + 2u * 16u, source, sizeof(source));
            writeVuInstructionPair(
                fx.code, 0u, makeVuIlw(0x8u, 2u, 1u, 0), kVuUpperNop);
            writeVuInstructionPair(
                fx.code, 8u, makeVuIaddiu(3u, 2u, 1), kVuUpperNop);

            VU1Interpreter vu1;
            vu1.state().vi[1] = 2;
            vu1.execute(fx.code, PS2_VU1_CODE_SIZE,
                        fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem,
                        0u, 0u, 0u, 5u);

            t.Equals(vu1.state().vi[2], 0x1234,
                     "ILW should commit the selected word after four cycles");
            t.Equals(vu1.state().vi[3], 0x1235,
                     "IADDIU should wait for and consume the ILW result");
            t.Equals(vu1.state().cycles, static_cast<uint64_t>(5u),
                     "ILW-to-IALU dependency should account for all stalled cycles");
        });

        tc.Run("DIV and SQRT update the Q register from selected vector components", [](TestCase &t)
        {
            Vu1Fixture fx;
            t.IsTrue(fx.initialize(), "VU1 fixture should initialize");

            writeVuInstructionPair(fx.code, 0u, makeVuDiv(1u, 2u, 1u, 2u), kVuUpperNop);              // Q = vf1.y / vf2.z
            writeVuInstructionPair(fx.code, 8u, makeVuLowerSpecial(0x3Bu, 0u), kVuUpperNop);          // WAITQ
            writeVuInstructionPair(fx.code, 16u, makeVuSqrt(3u, 3u), kVuUpperNop);                    // Q = sqrt(abs(vf3.w))
            writeVuInstructionPair(fx.code, 24u, makeVuLowerSpecial(0x3Bu, 0u), kVuUpperNop);         // WAITQ

            VU1Interpreter vu1;
            vu1.state().vf[1][1] = 18.0f;
            vu1.state().vf[2][2] = 3.0f;
            vu1.state().vf[3][3] = 25.0f;

            vu1.execute(fx.code, PS2_VU1_CODE_SIZE, fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem, 0u, 0u, 0u, 8u);
            t.Equals(vu1.state().q, 6.0f, "WAITQ should expose DIV after its seven-cycle latency");
            t.Equals(vu1.state().cycles, static_cast<uint64_t>(8u),
                     "maxCycles should count FDIV stalls as elapsed VU cycles");

            vu1.resume(fx.code, PS2_VU1_CODE_SIZE, fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem, 0u, 0u, 8u);
            t.Equals(vu1.state().q, 5.0f, "WAITQ should expose SQRT after its seven-cycle latency");
        });

        tc.Run("FDIV resource serializes back-to-back scalar operations", [](TestCase &t)
        {
            Vu1Fixture fx;
            t.IsTrue(fx.initialize(), "VU1 fixture should initialize");

            writeVuInstructionPair(
                fx.code, 0u,
                makeVuDiv(1u, 2u, 0u, 0u),
                kVuUpperNop); // Q = vf1.x / vf2.x
            writeVuInstructionPair(
                fx.code, 8u,
                makeVuSqrt(3u, 0u),
                kVuUpperNop); // Must wait for the shared FDIV unit.
            writeVuInstructionPair(
                fx.code, 16u,
                makeVuLowerSpecial(0x3Bu, 0u),
                kVuUpperNop); // WAITQ

            VU1Interpreter vu1;
            vu1.state().vf[1][0] = 18.0f;
            vu1.state().vf[2][0] = 3.0f;
            vu1.state().vf[3][0] = 25.0f;
            vu1.execute(fx.code, PS2_VU1_CODE_SIZE,
                        fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem,
                        0u, 0u, 0u, 15u);

            t.Equals(vu1.state().q, 5.0f,
                     "the second FDIV operation should commit the final Q value");
            t.Equals(vu1.state().cycles, static_cast<uint64_t>(15u),
                     "back-to-back FDIV operations should include the resource stall");
        });

        tc.Run("FDIV commits current and sticky divide-invalid status", [](TestCase &t)
        {
            Vu1Fixture fx;
            t.IsTrue(fx.initialize(), "VU1 fixture should initialize");

            writeVuInstructionPair(
                fx.code, 0u, makeVuDiv(1u, 2u, 0u, 0u),
                kVuUpperNop);
            writeVuInstructionPair(
                fx.code, 8u, makeVuLowerSpecial(0x3Bu, 0u),
                kVuUpperNop);

            VU1Interpreter vu1;
            vu1.state().vf[1][0] = 0.0f;
            vu1.state().vf[2][0] = 0.0f;
            vu1.execute(fx.code, PS2_VU1_CODE_SIZE,
                        fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem,
                        0u, 0u, 0u, 8u);
            t.Equals(vu1.state().status, 0x410u,
                     "zero divided by zero should set current and sticky I");

            vu1.reset();
            vu1.state().vf[1][0] = 1.0f;
            vu1.state().vf[2][0] = 0.0f;
            vu1.execute(fx.code, PS2_VU1_CODE_SIZE,
                        fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem,
                        0u, 0u, 0u, 8u);
            t.Equals(vu1.state().status, 0x820u,
                     "a nonzero numerator divided by zero should set current and sticky D");
        });

        tc.Run("EFU WAITP and RNG execute with architectural latency and state", [](TestCase &t)
        {
            Vu1Fixture fx;
            t.IsTrue(fx.initialize(), "VU1 fixture should initialize");

            writeVuInstructionPair(
                fx.code, 0u,
                makeVuLowerSpecial(0x70u, 1u),
                kVuUpperNop); // ESADD P, vf1
            writeVuInstructionPair(
                fx.code, 8u,
                makeVuLowerSpecial(0x7Bu, 0u),
                kVuUpperNop); // WAITP
            writeVuInstructionPair(
                fx.code, 16u,
                makeVuLowerSpecial(0x42u, 2u, 0u, 0u, 0x8u),
                kVuUpperNop); // RINIT R, vf2.x
            writeVuInstructionPair(
                fx.code, 24u,
                makeVuLowerSpecial(0x40u, 0u, 3u, 0u, 0x8u),
                kVuUpperNop); // RNEXT.x vf3

            VU1Interpreter vu1;
            vu1.state().vf[1][0] = 1.0f;
            vu1.state().vf[1][1] = 2.0f;
            vu1.state().vf[1][2] = 3.0f;
            vu1.state().vf[2][0] = 1.5f;
            vu1.execute(fx.code, PS2_VU1_CODE_SIZE,
                        fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem,
                        0u, 0u, 0u, 14u);

            t.Equals(vu1.state().p, 14.0f,
                     "WAITP should expose ESADD after eleven cycles");
            t.Equals(vu1.state().vf[3][0], 0.0f,
                     "RNEXT vector result should respect FMAC writeback latency");
            vu1.resume(fx.code, PS2_VU1_CODE_SIZE,
                       fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem,
                       0u, 0u, 3u);
            t.IsTrue(vu1.state().vf[3][0] >= 1.0f &&
                         vu1.state().vf[3][0] < 2.0f &&
                         vu1.state().vf[3][0] != 1.5f,
                      "RNEXT should advance the 23-bit R LFSR and write a 1.x value");
        });

        tc.Run("EFU resource observes throughput separately from P visibility", [](TestCase &t)
        {
            Vu1Fixture fx;
            t.IsTrue(fx.initialize(), "VU1 fixture should initialize");

            writeVuInstructionPair(
                fx.code, 0u,
                makeVuLowerSpecial(0x70u, 1u),
                kVuUpperNop); // ESADD: result at cycle 11, resource free at 10.
            writeVuInstructionPair(
                fx.code, 8u,
                makeVuLowerSpecial(0x72u, 1u),
                kVuUpperNop); // ELENG: must issue at cycle 10.
            writeVuInstructionPair(
                fx.code, 16u,
                makeVuLowerSpecial(0x7Bu, 0u),
                kVuUpperNop); // WAITP waits for ELENG at cycle 28.

            VU1Interpreter vu1;
            vu1.state().vf[1][0] = 1.0f;
            vu1.state().vf[1][1] = 2.0f;
            vu1.state().vf[1][2] = 3.0f;
            vu1.execute(fx.code, PS2_VU1_CODE_SIZE,
                        fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem,
                        0u, 0u, 0u, 29u);

            t.IsTrue(vu1.state().p > 3.7f && vu1.state().p < 3.8f,
                     "WAITP should expose the second EFU result");
            t.Equals(vu1.state().cycles, static_cast<uint64_t>(29u),
                     "EFU scheduling should use opcode throughput and result latency");
        });

        tc.Run("all EFU opcodes produce P at their architectural latency", [](TestCase &t)
        {
            Vu1Fixture fx;
            t.IsTrue(fx.initialize(), "VU1 fixture should initialize");

            struct EfuCase
            {
                uint8_t opcode;
                uint32_t latency;
            };
            constexpr EfuCase cases[] = {
                {0x70u, 11u}, {0x71u, 18u}, {0x72u, 18u}, {0x73u, 24u},
                {0x74u, 54u}, {0x75u, 54u}, {0x76u, 12u}, {0x77u, 18u},
                {0x78u, 12u}, {0x79u, 29u}, {0x7Au, 12u}, {0x7Cu, 54u},
                {0x7Du, 44u}};

            for (const EfuCase &efu : cases)
            {
                std::memset(fx.code, 0, PS2_VU1_CODE_SIZE);
                writeVuInstructionPair(
                    fx.code, 0u,
                    makeVuLowerSpecial(efu.opcode, 1u, 0u, 0u, 0u),
                    kVuUpperNop);
                writeVuInstructionPair(
                    fx.code, 8u,
                    makeVuLowerSpecial(0x7Bu, 0u),
                    kVuUpperNop);

                VU1Interpreter vu1;
                vu1.state().vf[1][0] = 0.25f;
                vu1.state().vf[1][1] = 0.5f;
                vu1.state().vf[1][2] = 0.75f;
                vu1.state().vf[1][3] = 1.0f;
                vu1.execute(fx.code, PS2_VU1_CODE_SIZE,
                            fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem,
                            0u, 0u, 0u, efu.latency + 1u);

                t.Equals(vu1.state().cycles,
                         static_cast<uint64_t>(efu.latency + 1u),
                         "WAITP should count every EFU stall as an elapsed VU cycle");
                t.IsTrue(std::isfinite(vu1.state().p),
                         "architected EFU opcode should commit a finite P result");
            }
        });

        tc.Run("E and enabled D/T stop with their architectural delay rules", [](TestCase &t)
        {
            Vu1Fixture fx;
            t.IsTrue(fx.initialize(), "VU1 fixture should initialize");

            writeVuInstructionPair(
                fx.code, 0u, 0u,
                kVuUpperNop | 0x40000000u);
            writeVuInstructionPair(
                fx.code, 8u, makeVuIaddiu(1u, 0u, 7),
                kVuUpperNop);
            writeVuInstructionPair(
                fx.code, 16u, makeVuIaddiu(2u, 0u, 9),
                kVuUpperNop);

            VU1Interpreter vu1;
            vu1.execute(fx.code, PS2_VU1_CODE_SIZE,
                        fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem,
                        0u, 0u, 0u, 32u);
            t.Equals(vu1.state().vi[1], 7,
                     "E should execute exactly one sequential delay slot");
            t.Equals(vu1.state().vi[2], 0,
                     "E should stop before the instruction after its delay slot");

            vu1.reset();
            writeTrackedVuInstructionPair(
                fx, 0u, makeVuIaddiu(1u, 0u, 3),
                kVuUpperNop | 0x08000000u);
            writeTrackedVuInstructionPair(
                fx, 8u, makeVuIaddiu(2u, 0u, 5),
                kVuUpperNop);
            vu1.execute(fx.code, PS2_VU1_CODE_SIZE,
                        fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem,
                        0u, 0u, 0u, 2u);
            t.Equals(vu1.state().vi[2], 5,
                     "T must be ignored while TE is disabled");

            vu1.reset();
            vu1.state().tBitEnabled = true;
            vu1.execute(fx.code, PS2_VU1_CODE_SIZE,
                        fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem,
                        0u, 0u, 0u, 32u);
            t.Equals(vu1.state().vi[1], 3,
                     "T instruction itself should complete");
            t.Equals(vu1.state().vi[2], 0,
                     "enabled T should stop without an ordinary delay slot");
            t.IsTrue(vu1.state().stoppedByT,
                     "the stop reason should identify T");

            vu1.reset();
            vu1.state().dBitEnabled = true;
            writeTrackedVuInstructionPair(
                fx, 0u, makeVuIaddiu(1u, 0u, 4),
                kVuUpperNop | 0x10000000u);
            writeTrackedVuInstructionPair(
                fx, 8u, makeVuIaddiu(2u, 0u, 6),
                kVuUpperNop);
            vu1.execute(fx.code, PS2_VU1_CODE_SIZE,
                        fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem,
                        0u, 0u, 0u, 32u);
            t.Equals(vu1.state().vi[1], 4,
                     "D instruction itself should complete");
            t.Equals(vu1.state().vi[2], 0,
                     "enabled D should stop without an ordinary delay slot");
            t.IsTrue(vu1.state().stoppedByD,
                     "the stop reason should identify D");

            vu1.resume(fx.code, PS2_VU1_CODE_SIZE,
                       fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem,
                       0u, 0u, 1u);
            t.Equals(vu1.state().vi[2], 6,
                     "MSCNT-style resume should continue at the stopped TPC");
            t.IsTrue(!vu1.state().stoppedByD && !vu1.state().stoppedByT,
                     "resuming should clear the previous D/T stop reason");

            vu1.reset();
            vu1.state().tBitEnabled = true;
            writeTrackedVuInstructionPair(
                fx, 0u, makeVuBranch(1),
                kVuUpperNop | 0x08000000u);
            writeTrackedVuInstructionPair(
                fx, 8u, makeVuIaddiu(2u, 0u, 11),
                kVuUpperNop);
            writeTrackedVuInstructionPair(
                fx, 16u, makeVuIaddiu(3u, 0u, 13),
                kVuUpperNop);
            vu1.execute(fx.code, PS2_VU1_CODE_SIZE,
                        fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem,
                        0u, 0u, 0u, 32u);
            t.Equals(vu1.state().vi[2], 11,
                     "T on a branch should still execute its branch delay slot");
            t.Equals(vu1.state().vi[3], 0,
                     "T on a branch should stop before executing the branch target");
            t.Equals(vu1.state().pc, 16u,
                     "the stopped TPC should be the branch destination");
        });

        tc.Run("conditional branch sees the previous VI value for one instruction", [](TestCase &t)
        {
            Vu1Fixture fx;
            t.IsTrue(fx.initialize(), "VU1 fixture should initialize");

            writeVuInstructionPair(
                fx.code, 0u, makeVuIaddiu(1u, 0u, 1),
                kVuUpperNop);
            writeVuInstructionPair(
                fx.code, 8u, makeVuIbne(1u, 0u, 2),
                kVuUpperNop);
            writeVuInstructionPair(
                fx.code, 16u, makeVuIaddiu(2u, 0u, 2),
                kVuUpperNop);
            writeVuInstructionPair(
                fx.code, 24u, makeVuIaddiu(3u, 0u, 3),
                kVuUpperNop);
            writeVuInstructionPair(
                fx.code, 32u, makeVuIaddiu(4u, 0u, 4),
                kVuUpperNop);

            VU1Interpreter vu1;
            vu1.execute(fx.code, PS2_VU1_CODE_SIZE,
                        fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem,
                        0u, 0u, 0u, 4u);

            t.Equals(vu1.state().vi[2], 2,
                     "the instruction after a conditional branch remains its delay slot");
            t.Equals(vu1.state().vi[3], 3,
                     "an immediately following branch should see the pre-write VI value");

            vu1.reset();
            writeTrackedVuInstructionPair(fx, 8u, 0u, kVuUpperNop);
            writeTrackedVuInstructionPair(
                fx, 16u, makeVuIbne(1u, 0u, 2),
                kVuUpperNop);
            writeTrackedVuInstructionPair(
                fx, 40u, makeVuIaddiu(5u, 0u, 5),
                kVuUpperNop);
            vu1.execute(fx.code, PS2_VU1_CODE_SIZE,
                        fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem,
                        0u, 0u, 0u, 5u);
            t.Equals(vu1.state().vi[3], 3,
                     "taken branch should still execute its delay slot");
            t.Equals(vu1.state().vi[4], 0,
                     "after one intervening instruction the branch should observe and branch on the new VI value");
            t.Equals(vu1.state().vi[5], 5,
                     "taken branch should arrive at its target after the delay slot");

            vu1.reset();
            writeTrackedVuInstructionPair(
                fx, 0u, makeVuIaddiu(1u, 0u, 1),
                makeVuUpper(0x28u, 0x8u, 2u, 1u, 3u));
            writeTrackedVuInstructionPair(
                fx, 8u, makeVuIbne(1u, 0u, 2),
                makeVuUpper(0x28u, 0x8u, 0u, 3u, 4u));
            writeTrackedVuInstructionPair(
                fx, 16u, makeVuIaddiu(2u, 0u, 2),
                kVuUpperNop);
            writeTrackedVuInstructionPair(
                fx, 24u, makeVuIaddiu(3u, 0u, 3),
                kVuUpperNop);
            writeTrackedVuInstructionPair(
                fx, 32u, makeVuIaddiu(4u, 0u, 4),
                kVuUpperNop);
            vu1.execute(fx.code, PS2_VU1_CODE_SIZE,
                        fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem,
                        0u, 0u, 0u, 7u);
            t.Equals(vu1.state().vi[2], 2,
                     "a stalled conditional branch should retain its delay slot");
            t.Equals(vu1.state().vi[3], 3,
                     "the VI bypass must survive VF hazard stalls before the next pair issues");
            t.Equals(vu1.state().vi[4], 0,
                     "elapsed stall cycles must not expire the one-instruction VI bypass");
        });

        tc.Run("flag checks are visible to an immediately following branch", [](TestCase &t)
        {
            Vu1Fixture fx;
            t.IsTrue(fx.initialize(), "VU1 fixture should initialize");

            writeVuInstructionPair(
                fx.code, 0u,
                makeVuFlagImmediate(0x16u, 1u, 0x001u),
                kVuUpperNop);
            writeVuInstructionPair(
                fx.code, 8u, makeVuIbne(1u, 0u, 2),
                kVuUpperNop);
            writeVuInstructionPair(
                fx.code, 16u, makeVuIaddiu(2u, 0u, 2),
                kVuUpperNop);
            writeVuInstructionPair(
                fx.code, 24u, makeVuIaddiu(3u, 0u, 3),
                kVuUpperNop);
            writeVuInstructionPair(
                fx.code, 32u, makeVuIaddiu(4u, 0u, 4),
                kVuUpperNop);

            VU1Interpreter vu1;
            vu1.state().status = 0x001u;
            vu1.execute(fx.code, PS2_VU1_CODE_SIZE,
                        fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem,
                        0u, 0u, 0u, 4u);

            t.Equals(vu1.state().vi[1], 1,
                     "FSAND should publish its result after one cycle");
            t.Equals(vu1.state().vi[2], 2,
                     "the taken branch should still execute its delay slot");
            t.Equals(vu1.state().vi[3], 0,
                     "the immediately following branch must consume the flag-check result");
            t.Equals(vu1.state().vi[4], 4,
                     "the flag-driven branch should arrive at its target");
        });

        tc.Run("JR shares the one-instruction VI branch visibility rule", [](TestCase &t)
        {
            Vu1Fixture fx;
            t.IsTrue(fx.initialize(), "VU1 fixture should initialize");

            writeVuInstructionPair(
                fx.code, 0u, makeVuIaddiu(1u, 0u, 2),
                kVuUpperNop);
            writeVuInstructionPair(
                fx.code, 8u, makeVuJr(1u),
                kVuUpperNop);
            writeVuInstructionPair(
                fx.code, 16u, makeVuIaddiu(2u, 0u, 2),
                kVuUpperNop);
            writeVuInstructionPair(
                fx.code, 24u, makeVuIaddiu(3u, 0u, 3),
                kVuUpperNop);
            writeVuInstructionPair(
                fx.code, 32u, makeVuIaddiu(4u, 0u, 4),
                kVuUpperNop);

            VU1Interpreter vu1;
            vu1.state().vi[1] = 4;
            vu1.execute(fx.code, PS2_VU1_CODE_SIZE,
                        fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem,
                        0u, 0u, 0u, 4u);

            t.Equals(vu1.state().vi[1], 2,
                     "the pending IALU write should still commit normally");
            t.Equals(vu1.state().vi[2], 2,
                     "JR should execute exactly one delay-slot pair");
            t.Equals(vu1.state().vi[3], 0,
                     "JR should skip the sequential instruction after its delay slot");
            t.Equals(vu1.state().vi[4], 4,
                     "JR immediately after a VI write should branch using the previous VI value");
        });

        tc.Run("MPG upload invalidates cached VU1 decode before MSCAL", [](TestCase &t)
        {
            Vu1Fixture fx;
            t.IsTrue(fx.initialize(), "VU1 fixture should initialize");

            VU1Interpreter vu1;
            fx.mem.setVu1MscalCallback([&](uint32_t startPC, uint32_t top, uint32_t itop)
            {
                vu1.execute(fx.code,
                            PS2_VU1_CODE_SIZE,
                            fx.data,
                            PS2_VU1_DATA_SIZE,
                            fx.gs,
                            &fx.mem,
                            startPC,
                            top,
                            itop,
                            1u);
            });

            uploadVu1Mpg(fx.mem, 0u, makeVuIaddiu(1u, 0u, 1), kVuUpperNop);
            const uint32_t firstMscal = makeVifCmd(0x14u, 0u, 0u);
            fx.mem.processVIF1Data(reinterpret_cast<const uint8_t *>(&firstMscal), sizeof(firstMscal));
            t.Equals(vu1.state().vi[1], 1, "first MSCAL should execute the first uploaded program");

            uploadVu1Mpg(fx.mem, 0u, makeVuIaddiu(1u, 0u, 2), kVuUpperNop);
            const uint32_t secondMscal = makeVifCmd(0x14u, 0u, 0u);
            fx.mem.processVIF1Data(reinterpret_cast<const uint8_t *>(&secondMscal), sizeof(secondMscal));
            t.Equals(vu1.state().vi[1], 2, "second MSCAL should see the MPG-updated instruction");
        });

        tc.Run("direct VU1 code writes invalidate cached decode", [](TestCase &t)
        {
            Vu1Fixture fx;
            t.IsTrue(fx.initialize(), "VU1 fixture should initialize");

            VU1Interpreter vu1;
            fx.mem.write64(PS2_VU1_CODE_BASE, packVuInstructionPair(makeVuIaddiu(1u, 0u, 1), kVuUpperNop));
            vu1.execute(fx.code, PS2_VU1_CODE_SIZE, fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem, 0u, 0u, 0u, 1u);
            t.Equals(vu1.state().vi[1], 1, "first execution should use the original direct write");

            fx.mem.write64(PS2_VU1_CODE_BASE, packVuInstructionPair(makeVuIaddiu(1u, 0u, 2), kVuUpperNop));
            vu1.execute(fx.code, PS2_VU1_CODE_SIZE, fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem, 0u, 0u, 0u, 1u);
            t.Equals(vu1.state().vi[1], 2, "second execution should rebuild decode after the direct write");
        });

        tc.Run("XGKICK sends a VU memory GIF packet through PATH1", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");

            std::vector<std::vector<uint8_t>> captured;
            mem.setGifPacketCallback([&](const uint8_t *data, uint32_t sizeBytes)
            {
                captured.emplace_back(data, data + sizeBytes);
            });

            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            uint8_t *vuCode = mem.getVU1Code();
            uint8_t *vuData = mem.getVU1Data();
            std::memset(vuCode, 0, PS2_VU1_CODE_SIZE);
            std::memset(vuData, 0, PS2_VU1_DATA_SIZE);

            constexpr uint32_t kLastQw = (PS2_VU1_DATA_SIZE / 16u) - 1u;
            const uint32_t tagOffset = kLastQw * 16u;

            const uint64_t imageTag = makeGifTag(1u, GIF_FMT_IMAGE, 0u, true);
            std::memcpy(vuData + tagOffset, &imageTag, sizeof(imageTag));

            for (uint32_t i = 0; i < 16u; ++i)
            {
                vuData[i] = static_cast<uint8_t>(0xC0u + i);
            }

            const uint32_t lower = makeVuLowerSpecial(0x6Cu, 1u);
            std::memcpy(vuCode + 0u, &lower, sizeof(lower));
            const uint32_t upper = 0u;
            std::memcpy(vuCode + 4u, &upper, sizeof(upper));

            VU1Interpreter vu1;
            vu1.state().vi[1] = static_cast<int32_t>(kLastQw);
            vu1.execute(vuCode,
                        PS2_VU1_CODE_SIZE,
                        vuData,
                        PS2_VU1_DATA_SIZE,
                        gs,
                        &mem,
                        0u,
                        0u,
                        0u,
                        3u);

            t.Equals(captured.size(), static_cast<size_t>(1u), "XGKICK should emit one wrapped GIF packet");
            if (!captured.empty())
            {
                t.Equals(captured[0].size(), static_cast<size_t>(32u), "wrapped packet should include tag plus one qword payload");
                bool payloadOk = true;
                for (uint32_t i = 0; i < 16u; ++i)
                {
                    if (captured[0].size() < 32u || captured[0][16u + i] != static_cast<uint8_t>(0xC0u + i))
                    {
                        payloadOk = false;
                        break;
                    }
                }
                t.IsTrue(payloadOk, "wrapped payload should be copied from start of VU1 memory");
            }
        });

        tc.Run("XGKICK observes stores committed before a future PATH1 qword", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");

            std::vector<std::vector<uint8_t>> captured;
            mem.setGifPacketCallback([&](const uint8_t *packet, uint32_t sizeBytes)
            {
                captured.emplace_back(packet, packet + sizeBytes);
            });

            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            uint8_t *code = mem.getVU1Code();
            uint8_t *data = mem.getVU1Data();
            std::memset(code, 0, PS2_VU1_CODE_SIZE);
            std::memset(data, 0xFF, PS2_VU1_DATA_SIZE);

            const uint64_t imageTag = makeGifTag(1u, GIF_FMT_IMAGE, 0u, true);
            std::memset(data, 0, 16u);
            std::memcpy(data, &imageTag, sizeof(imageTag));
            writeVuInstructionPair(
                code, 0u,
                makeVuLowerSpecial(0x6Cu, 1u),
                kVuUpperNop);
            writeVuInstructionPair(
                code, 8u,
                makeVuSq(0xFu, 4u, 2u, 0),
                kVuUpperNop);
            writeVuInstructionPair(code, 16u, 0u, kVuUpperNop);

            VU1Interpreter vu1;
            vu1.state().vi[1] = 0;
            vu1.state().vi[2] = 1;
            const float replacement[4] = {0.0f, 0.0f, 0.0f, 1.0f};
            std::memcpy(vu1.state().vf[4], replacement, sizeof(replacement));
            vu1.execute(code, PS2_VU1_CODE_SIZE,
                        data, PS2_VU1_DATA_SIZE, gs, &mem,
                        0u, 0u, 0u, 3u);

            t.Equals(captured.size(), static_cast<size_t>(1u),
                     "PATH1 should finish after consuming the updated payload");
            if (!captured.empty())
            {
                t.IsTrue(captured[0].size() >= 32u &&
                             std::memcmp(captured[0].data() + 16u,
                                         replacement,
                                         sizeof(replacement)) == 0,
                         "XGKICK must read each qword in its transfer cycle");
            }
        });

        tc.Run("a second XGKICK stalls until the active PATH1 transfer completes", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");

            std::vector<std::vector<uint8_t>> captured;
            mem.setGifPacketCallback([&](const uint8_t *packet, uint32_t sizeBytes)
            {
                captured.emplace_back(packet, packet + sizeBytes);
            });

            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);
            uint8_t *code = mem.getVU1Code();
            uint8_t *data = mem.getVU1Data();
            std::memset(code, 0, PS2_VU1_CODE_SIZE);
            std::memset(data, 0, PS2_VU1_DATA_SIZE);

            const uint64_t imageTag = makeGifTag(1u, GIF_FMT_IMAGE, 0u, true);
            std::memcpy(data + 0u, &imageTag, sizeof(imageTag));
            std::memcpy(data + 32u, &imageTag, sizeof(imageTag));
            std::memset(data + 16u, 0x11, 16u);
            std::memset(data + 48u, 0x22, 16u);
            writeVuInstructionPair(
                code, 0u,
                makeVuLowerSpecial(0x6Cu, 1u),
                kVuUpperNop);
            writeVuInstructionPair(
                code, 8u,
                makeVuLowerSpecial(0x6Cu, 2u),
                kVuUpperNop);
            writeVuInstructionPair(code, 16u, 0u, kVuUpperNop);
            writeVuInstructionPair(code, 24u, 0u, kVuUpperNop);

            VU1Interpreter vu1;
            vu1.state().vi[1] = 0;
            vu1.state().vi[2] = 2;
            vu1.execute(code, PS2_VU1_CODE_SIZE,
                        data, PS2_VU1_DATA_SIZE, gs, &mem,
                        0u, 0u, 0u, 6u);

            t.Equals(captured.size(), static_cast<size_t>(2u),
                     "both PATH1 transfers should complete in issue order");
            if (captured.size() == 2u)
            {
                t.IsTrue(captured[0].size() >= 32u && captured[0][16u] == 0x11u,
                         "the first XGKICK payload should be delivered first");
                t.IsTrue(captured[1].size() >= 32u && captured[1][16u] == 0x22u,
                         "the stalled XGKICK should retain its own source address");
            }
            t.Equals(vu1.state().cycles, static_cast<uint64_t>(6u),
                     "XGKICK resource stalls should consume VU cycles");
        });

        tc.Run("synthetic Code Veronica text packet preserves black-frame PATH1 data", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");

            std::vector<std::vector<uint8_t>> captured;
            mem.setGifPacketCallback([&](const uint8_t *data, uint32_t sizeBytes)
            {
                captured.emplace_back(data, data + sizeBytes);
            });

            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            uint8_t *code = mem.getVU1Code();
            uint8_t *data = mem.getVU1Data();
            std::memset(code, 0, PS2_VU1_CODE_SIZE);
            std::memset(data, 0, PS2_VU1_DATA_SIZE);

            const uint64_t imageTag = makeGifTag(1u, GIF_FMT_IMAGE, 0u, true);
            std::memcpy(data, &imageTag, sizeof(imageTag));
            writeVuInstructionPair(
                code, 0u, 0u,
                makeVuUpper(0x28u, 0xFu, 3u, 2u, 4u));
            writeVuInstructionPair(
                code, 8u,
                makeVuSq(0xFu, 4u, 2u, 0),
                kVuUpperNop);
            writeVuInstructionPair(
                code, 16u,
                makeVuLowerSpecial(0x6Cu, 1u),
                kVuUpperNop);

            VU1Interpreter vu1;
            vu1.state().vi[1] = 0;
            vu1.state().vi[2] = 1;
            const float a[4] = {0.0f, 0.0f, 0.0f, 0.0f};
            const float b[4] = {0.0f, 0.0f, 0.0f, 1.0f};
            std::memcpy(vu1.state().vf[2], a, sizeof(a));
            std::memcpy(vu1.state().vf[3], b, sizeof(b));

            vu1.execute(code, PS2_VU1_CODE_SIZE,
                        data, PS2_VU1_DATA_SIZE, gs, &mem,
                        0u, 0u, 0u, 10u);

            t.Equals(captured.size(), static_cast<size_t>(1u),
                     "the synthetic scene should emit exactly one PATH1 packet");
            if (!captured.empty())
            {
                const float expected[4] = {0.0f, 0.0f, 0.0f, 1.0f};
                t.Equals(captured[0].size(), static_cast<size_t>(32u),
                         "text regression packet should contain one image qword");
                t.IsTrue(captured[0].size() >= 32u &&
                             std::memcmp(captured[0].data() + 16u,
                                         expected,
                                         sizeof(expected)) == 0,
                         "PATH1 must observe the post-FMAC store, not stale blue/magenta data");
            }
        });

        tc.Run("MSCAL can start a VU1 XGKICK program and update GS VRAM", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");

            GS gs;
            gs.init(mem.getGSVRAM(), static_cast<uint32_t>(PS2_GS_VRAM_SIZE), &mem.gs());
            GifArbiter arbiter([&](const uint8_t *data, uint32_t sizeBytes)
            {
                gs.processGIFPacket(data, sizeBytes);
            });
            mem.setGifArbiter(&arbiter);

            const uint64_t bitblt =
                (static_cast<uint64_t>(0u) << 0) |
                (static_cast<uint64_t>(1u) << 16) |
                (static_cast<uint64_t>(0u) << 24) |
                (static_cast<uint64_t>(0u) << 32) |
                (static_cast<uint64_t>(1u) << 48) |
                (static_cast<uint64_t>(0u) << 56);
            gs.writeRegister(GS_REG_BITBLTBUF, bitblt);
            gs.writeRegister(GS_REG_TRXPOS, 0ull);
            gs.writeRegister(GS_REG_TRXREG, (4ull << 0) | (1ull << 32));
            gs.writeRegister(GS_REG_TRXDIR, 0ull);

            uint8_t *vuCode = mem.getVU1Code();
            uint8_t *vuData = mem.getVU1Data();
            std::memset(vuCode, 0, PS2_VU1_CODE_SIZE);
            std::memset(vuData, 0, PS2_VU1_DATA_SIZE);

            const uint32_t lower = makeVuLowerSpecial(0x6Cu, 0u);
            std::memcpy(vuCode + 0u, &lower, sizeof(lower));
            const uint32_t upper = 0u;
            std::memcpy(vuCode + 4u, &upper, sizeof(upper));

            const uint64_t gifTag = makeGifTag(1u, GIF_FMT_IMAGE, 0u, true);
            std::memcpy(vuData + 0u, &gifTag, sizeof(gifTag));
            const uint64_t tagHi = 0u;
            std::memcpy(vuData + 8u, &tagHi, sizeof(tagHi));
            for (uint32_t i = 0; i < 16u; ++i)
            {
                vuData[16u + i] = static_cast<uint8_t>(0x90u + i);
            }

            VU1Interpreter vu1;
            mem.setVu1MscalCallback([&](uint32_t startPC, uint32_t top, uint32_t itop)
            {
                vu1.execute(vuCode,
                            PS2_VU1_CODE_SIZE,
                            vuData,
                            PS2_VU1_DATA_SIZE,
                            gs,
                            &mem,
                            startPC,
                            top,
                            itop,
                            3u);
            });

            const uint32_t mscalCmd = makeVifCmd(0x14u, 0u, 0u);
            mem.processVIF1Data(reinterpret_cast<const uint8_t *>(&mscalCmd), sizeof(mscalCmd));

            const uint8_t *vramOut = mem.getGSVRAM();
            bool imageOk = true;
            for (uint32_t x = 0; x < 4u && imageOk; ++x)
            {
                const uint32_t off = GSPSMCT32::addrPSMCT32(0u, 1u, x, 0u);
                for (uint32_t c = 0; c < 4u; ++c)
                {
                    if (vramOut[off + c] != static_cast<uint8_t>(0x90u + x * 4u + c))
                    {
                        imageOk = false;
                        break;
                    }
                }
            }
            t.IsTrue(imageOk, "MSCAL-triggered XGKICK should route PATH1 packet into GS VRAM");
        });

        tc.Run("standalone VU1 code honors the nullable PS2Memory API", [](TestCase &t)
        {
            std::vector<uint8_t> code(8u, 0u);
            std::vector<uint8_t> data(16u, 0u);
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            VU1Interpreter vu1;
            vu1.execute(code.data(), static_cast<uint32_t>(code.size()),
                        data.data(), static_cast<uint32_t>(data.size()),
                        gs, nullptr, 0u, 0u, 0u, 1u);

            t.Equals(vu1.state().pc, 0u,
                     "external code should execute and wrap without dereferencing a null memory tracker");
        });

        tc.Run("VU1 status-immediate ops decode IMM12 and their target VI", [](TestCase &t)
        {
            Vu1Fixture fx;
            t.IsTrue(fx.initialize(), "VU1 fixture should initialize");

            writeVuInstructionPair(fx.code, 0u,
                                   makeVuFlagImmediate(0x14u, 5u, 0x812u),
                                   kVuUpperNop);
            writeVuInstructionPair(fx.code, 8u,
                                   makeVuFlagImmediate(0x16u, 6u, 0x810u),
                                   kVuUpperNop);
            writeVuInstructionPair(fx.code, 16u,
                                   makeVuFlagImmediate(0x17u, 7u, 0x040u),
                                   kVuUpperNop);

            VU1Interpreter vu1;
            vu1.state().status = 0x812u;
            vu1.execute(fx.code, PS2_VU1_CODE_SIZE,
                        fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem,
                        0u, 0u, 0u, 3u);

            t.Equals(vu1.state().vi[5], 1,
                     "FSEQ should compare all 12 immediate bits and write IT");
            t.Equals(vu1.state().vi[6], 0x810,
                     "FSAND should return the masked 12-bit status in IT");
            t.Equals(vu1.state().vi[7], 0x852,
                     "FSOR should return the 12-bit OR value rather than a boolean");
            t.Equals(vu1.state().vi[1], 0,
                     "status-immediate ops should not hardcode VI1");
        });

        tc.Run("VU1 FSSET enters the four-cycle flag pipeline", [](TestCase &t)
        {
            Vu1Fixture fx;
            t.IsTrue(fx.initialize(), "VU1 fixture should initialize");

            writeVuInstructionPair(fx.code, 0u,
                                   makeVuFlagImmediate(0x15u, 0u, 0xA80u),
                                   kVuUpperNop);

            VU1Interpreter vu1;
            vu1.state().status = 0x015u;
            vu1.execute(fx.code, PS2_VU1_CODE_SIZE,
                        fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem,
                        0u, 0u, 0u, 3u);
            t.Equals(vu1.state().status, 0x015u,
                     "FSSET should not be visible before four cycles elapse");

            vu1.resume(fx.code, PS2_VU1_CODE_SIZE,
                       fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem,
                       0u, 0u, 1u);
            t.Equals(vu1.state().status, 0xA95u,
                     "FSSET should replace sticky bits while preserving current and D/I bits");
        });

        tc.Run("VU1 has one flag pipeline and FSSET wins a same-pair conflict", [](TestCase &t)
        {
            Vu1Fixture fx;
            t.IsTrue(fx.initialize(), "VU1 fixture should initialize");

            writeVuInstructionPair(fx.code, 0u,
                                   makeVuFlagImmediate(0x15u, 0u, 0xA80u),
                                   makeVuUpper(0x28u, 0xAu, 2u, 1u, 3u));
            for (uint32_t pc = 8u; pc <= 32u; pc += 8u)
                writeVuInstructionPair(fx.code, pc, 0u, kVuUpperNop);

            VU1Interpreter vu1;
            vu1.state().vf[1][0] = 1.0f;
            vu1.state().vf[1][2] = -3.0f;
            vu1.state().vf[2][0] = -1.0f;
            vu1.state().vf[2][2] = 1.0f;

            vu1.execute(fx.code, PS2_VU1_CODE_SIZE,
                        fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem,
                        0u, 0u, 0u, 5u);

            t.Equals(vu1.state().mac, 0x28u,
                     "same-pair FSSET should suppress only STATUS, not the upper MAC result");
            t.Equals(vu1.state().status, 0xA80u,
                     "the single runtime pipeline should commit FSSET sticky bits");
        });

        tc.Run("VU1 FMAC flags respect destination lanes and become visible after four cycles", [](TestCase &t)
        {
            Vu1Fixture fx;
            t.IsTrue(fx.initialize(), "VU1 fixture should initialize");

            writeVuInstructionPair(fx.code, 0u, 0u,
                                   makeVuUpper(0x28u, 0xAu, 2u, 1u, 3u));
            writeVuInstructionPair(fx.code, 8u,
                                   makeVuFlagRegister(0x18u, 6u, 7u),
                                   kVuUpperNop);
            writeVuInstructionPair(fx.code, 16u,
                                   0u,
                                   kVuUpperNop);
            writeVuInstructionPair(fx.code, 24u,
                                   0u,
                                   kVuUpperNop);
            writeVuInstructionPair(fx.code, 32u,
                                   makeVuFlagRegister(0x1Au, 4u, 5u),
                                   kVuUpperNop);

            VU1Interpreter vu1;
            vu1.state().vf[1][0] = 1.0f;
            vu1.state().vf[1][2] = -3.0f;
            vu1.state().vf[2][0] = -1.0f;
            vu1.state().vf[2][2] = 1.0f;
            vu1.state().vi[5] = 0xFFFF;
            vu1.state().vi[7] = 0;

            vu1.execute(fx.code, PS2_VU1_CODE_SIZE,
                        fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem,
                        0u, 0u, 0u, 3u);

            t.Equals(vu1.state().mac, 0u,
                     "FMAC flags should remain hidden before four cycles elapse");
            t.Equals(vu1.state().vi[6], 1,
                     "FMEQ before the commit cycle should observe the old MAC flags");

            vu1.resume(fx.code, PS2_VU1_CODE_SIZE,
                       fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem,
                       0u, 0u, 2u);

            t.Equals(vu1.state().mac, 0x28u,
                     "ADD.xz should report zero on x and sign on z only");
            t.Equals(vu1.state().status, 0xC3u,
                     "FMAC commit should update current Z/S and accumulate their sticky bits");
            t.Equals(vu1.state().vi[4], 0x28,
                      "FMAND on the commit cycle should observe the new MAC flags");
        });

        tc.Run("VU1 CLIP and FCGET share the four-cycle flag timeline", [](TestCase &t)
        {
            Vu1Fixture fx;
            t.IsTrue(fx.initialize(), "VU1 fixture should initialize");

            writeVuInstructionPair(
                fx.code, 0u, 0u,
                makeVuUpperSpecial(0x1Fu, 0u, 2u, 1u));
            writeVuInstructionPair(
                fx.code, 8u,
                makeVuFlagRegister(0x1Cu, 3u, 0u),
                kVuUpperNop);
            writeVuInstructionPair(fx.code, 16u, 0u, kVuUpperNop);
            writeVuInstructionPair(fx.code, 24u, 0u, kVuUpperNop);
            writeVuInstructionPair(
                fx.code, 32u,
                makeVuFlagRegister(0x1Cu, 4u, 0u),
                kVuUpperNop);

            VU1Interpreter vu1;
            vu1.state().vf[1][0] = 2.0f;
            vu1.state().vf[2][3] = 1.0f;
            vu1.execute(fx.code, PS2_VU1_CODE_SIZE,
                        fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem,
                        0u, 0u, 0u, 5u);

            t.Equals(vu1.state().vi[3], 0,
                     "FCGET before cycle four should observe the previous CLIP value");
            t.Equals(vu1.state().vi[4], 1,
                     "FCGET on cycle four should observe the committed +X CLIP bit");
            t.Equals(vu1.state().clip, 1u,
                     "CLIP should shift and commit the six new comparison bits");
        });

        tc.Run("VU1 FMAC normalizes overflow and underflow before writing results", [](TestCase &t)
        {
            Vu1Fixture fx;
            t.IsTrue(fx.initialize(), "VU1 fixture should initialize");

            writeVuInstructionPair(fx.code, 0u, 0u,
                                   makeVuUpper(0x2Au, 0xFu, 2u, 1u, 3u));

            VU1Interpreter vu1;
            vu1.state().vf[1][0] = std::numeric_limits<float>::max();
            vu1.state().vf[1][1] = std::numeric_limits<float>::min();
            vu1.state().vf[1][2] = -2.0f;
            vu1.state().vf[1][3] = 0.0f;
            vu1.state().vf[2][0] = 2.0f;
            vu1.state().vf[2][1] = 0.5f;
            vu1.state().vf[2][2] = 1.0f;
            vu1.state().vf[2][3] = 1.0f;

            vu1.execute(fx.code, PS2_VU1_CODE_SIZE,
                        fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem,
                        0u, 0u, 0u, 5u);

            t.Equals(vu1.state().mac, 0x8425u,
                     "MUL should report x overflow, y underflow+zero, z sign and w zero");
            t.Equals(vu1.state().status, 0x3CFu,
                     "current and sticky status should summarize Z/S/U/O");
            t.Equals(vu1.state().vf[3][0], std::numeric_limits<float>::max(),
                     "overflow should clamp to the largest finite VU value");
            t.Equals(vu1.state().vf[3][1], 0.0f,
                     "underflow should flush to signed zero before writeback");
        });

        tc.Run("FMAC product contributes Z/S/U/O sticky flags", [](TestCase &t)
        {
            Vu1Fixture fx;
            t.IsTrue(fx.initialize(), "VU1 fixture should initialize");

            writeVuInstructionPair(
                fx.code, 0u, 0u,
                makeVuUpper(0x29u, 0x8u, 2u, 1u, 3u)); // MADD.x

            VU1Interpreter vu1;
            vu1.state().acc[0] = 1.0f;
            vu1.state().vf[1][0] = std::numeric_limits<float>::min();
            vu1.state().vf[2][0] = 0.5f;
            vu1.execute(fx.code, PS2_VU1_CODE_SIZE,
                        fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem,
                        0u, 0u, 0u, 5u);

            t.Equals(vu1.state().vf[3][0], 1.0f,
                     "the accumulated FMAC result should remain normal");
            t.Equals(vu1.state().mac, 0u,
                     "MAC flags should describe the final accumulated value");
            t.Equals(vu1.state().status, 0x140u,
                     "the underflowing product should set sticky Z and U");
        });

        tc.Run("reserved opcodes stop before executing or corrupting state", [](TestCase &t)
        {
            Vu1Fixture fx;
            t.IsTrue(fx.initialize(), "VU1 fixture should initialize");

            writeVuInstructionPair(fx.code, 0u, 0u, 0x30u);
            writeVuInstructionPair(
                fx.code, 8u, makeVuIaddiu(1u, 0u, 7),
                kVuUpperNop);

            VU1Interpreter vu1;
            vu1.execute(fx.code, PS2_VU1_CODE_SIZE,
                        fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem,
                        0u, 0u, 0u, 8u);

            t.Equals(vu1.state().cycles, static_cast<uint64_t>(0u),
                     "reserved opcode should stop before consuming its issue cycle");
            t.Equals(vu1.state().pc, 0u,
                     "reserved opcode should retain the diagnostic PC");
            t.Equals(vu1.state().vi[1], 0,
                     "instruction following a reserved opcode must not execute");
        });

        // Outside the last cycles of a run budget the interpreter stores VF/ACC results when their
        // instruction executes and only models their delayed visibility through the ready cycles, which
        // is much faster than holding them in the write pipelines. Random microprograms must end in
        // exactly the same state (registers, flags, data memory and cycle count) whether every result is
        // stored at issue in one large slice, or every result goes through the write pipelines in short
        // slices, or the run switches between the two at the end of the budget (the default).
        tc.Run("VU1 storing results at issue ends in the same state as the write pipelines", [](TestCase &t)
        {
            constexpr uint64_t kPrograms = 192u;
            uint32_t mismatches = 0u;
            uint64_t firstMismatchSeed = 0u;
            for (uint64_t index = 1u; index <= kPrograms; ++index)
            {
                const uint64_t seed = index * 0x9E3779B97F4A7C15ull;
                uint64_t pipelinedState = 0u;
                uint64_t defaultState = 0u;
                uint64_t immediateState = 0u;
                runVuFuzzProgram(seed, nullptr, false, &pipelinedState, 0xFFFFFFFFll);
                runVuFuzzProgram(seed, nullptr, false, &defaultState);
                runVuFuzzProgram(seed, nullptr, true, &immediateState, 0);
                // Slices long enough to run in the fast mode and then cross into the pipelined window must
                // show the same architectural state at every slice boundary as the all-pipelined run.
                const uint64_t pipelinedSlices =
                    runVuFuzzProgram(seed, nullptr, false, nullptr, 0xFFFFFFFFll, -1, nullptr, nullptr, 9u);
                const uint64_t windowedSlices =
                    runVuFuzzProgram(seed, nullptr, false, nullptr, -1, -1, nullptr, nullptr, 9u);
                if (pipelinedState != immediateState || pipelinedState != defaultState ||
                    pipelinedSlices != windowedSlices)
                {
                    if (mismatches == 0u)
                        firstMismatchSeed = seed;
                    ++mismatches;
                }
            }
            if (mismatches != 0u)
                std::printf("[vu1-immediate] %u of %llu programs differ, first seed=0x%016llx\n", mismatches,
                            static_cast<unsigned long long>(kPrograms),
                            static_cast<unsigned long long>(firstMismatchSeed));
            t.Equals(mismatches, 0u,
                     "results stored at issue must leave the same final state as the write pipelines");
        });

        // Opt-in divergence bisect (PS2X_VU1_BISECT_SEED=<hex seed>): ends the random program at every
        // pair in turn and reports the first end point where storing results at issue (window 0, one
        // slice) or the drain (PS2X_VU1_BISECT_MODE=drain: sliced default vs sliced all-pipelined)
        // stops agreeing with the write pipelines, together with the words around it and the state
        // that differs.
        tc.Run("VU1 divergence bisect (opt-in via PS2X_VU1_BISECT_SEED)", [](TestCase &t)
        {
            const char *seedText = std::getenv("PS2X_VU1_BISECT_SEED");
            if (seedText == nullptr || seedText[0] == '\0')
                return;
            const uint64_t seed = std::strtoull(seedText, nullptr, 16);
            const char *modeText = std::getenv("PS2X_VU1_BISECT_MODE");
            const bool drainMode = modeText != nullptr && modeText[0] == 'd';

            const std::vector<std::pair<uint32_t, uint32_t>> pairs = vuFuzzProgramPairs(seed); // lower, upper

            auto bitsOf = [](const auto &value)
            {
                uint64_t bits = 0u;
                std::memcpy(&bits, &value, sizeof(value));
                return static_cast<unsigned long long>(bits);
            };
            for (int32_t end = 0; end <= static_cast<int32_t>(kVuFuzzPairs); ++end)
            {
                VU1State a{};
                VU1State b{};
                std::vector<uint8_t> dataA;
                std::vector<uint8_t> dataB;
                uint64_t hashA = 0u;
                uint64_t hashB = 0u;
                if (drainMode)
                {
                    runVuFuzzProgram(seed, nullptr, false, &hashA, 0xFFFFFFFFll, end, &a, &dataA);
                    runVuFuzzProgram(seed, nullptr, false, &hashB, -1, end, &b, &dataB);
                }
                else
                {
                    runVuFuzzProgram(seed, nullptr, true, &hashA, 0xFFFFFFFFll, end, &a, &dataA);
                    runVuFuzzProgram(seed, nullptr, true, &hashB, 0, end, &b, &dataB);
                }
                if (hashA == hashB)
                    continue;

                std::printf("[vu1-bisect] seed=0x%016llx mode=%s first divergence when the program ends at pair %d\n",
                            static_cast<unsigned long long>(seed), drainMode ? "drain" : "issue", end);
                for (int32_t pair = std::max(0, end - 10); pair <= end && pair < static_cast<int32_t>(pairs.size()); ++pair)
                {
                    std::printf("[vu1-bisect]   pair %3d (pc 0x%03x): lower=%08x upper=%08x\n", pair, pair * 8,
                                pairs[static_cast<size_t>(pair)].first, pairs[static_cast<size_t>(pair)].second);
                }
                for (uint32_t reg = 0u; reg < 32u; ++reg)
                    for (uint32_t lane = 0u; lane < 4u; ++lane)
                        if (std::memcmp(&a.vf[reg][lane], &b.vf[reg][lane], sizeof(float)) != 0)
                            std::printf("[vu1-bisect]   vf%u.%c: pipelines=%08llx issue=%08llx\n", reg, "xyzw"[lane],
                                        bitsOf(a.vf[reg][lane]), bitsOf(b.vf[reg][lane]));
                for (uint32_t lane = 0u; lane < 4u; ++lane)
                    if (std::memcmp(&a.acc[lane], &b.acc[lane], sizeof(float)) != 0)
                        std::printf("[vu1-bisect]   acc.%c: pipelines=%08llx issue=%08llx\n", "xyzw"[lane],
                                    bitsOf(a.acc[lane]), bitsOf(b.acc[lane]));
                for (uint32_t reg = 0u; reg < 16u; ++reg)
                    if (a.vi[reg] != b.vi[reg])
                        std::printf("[vu1-bisect]   vi%u: pipelines=%d issue=%d\n", reg, static_cast<int>(a.vi[reg]),
                                    static_cast<int>(b.vi[reg]));
                if (std::memcmp(&a.q, &b.q, sizeof(a.q)) != 0)
                    std::printf("[vu1-bisect]   q differs\n");
                if (std::memcmp(&a.p, &b.p, sizeof(a.p)) != 0)
                    std::printf("[vu1-bisect]   p differs\n");
                if (std::memcmp(&a.i, &b.i, sizeof(a.i)) != 0)
                    std::printf("[vu1-bisect]   i differs\n");
                if (std::memcmp(&a.r, &b.r, sizeof(a.r)) != 0)
                    std::printf("[vu1-bisect]   r differs\n");
                if (std::memcmp(&a.pc, &b.pc, sizeof(a.pc)) != 0)
                    std::printf("[vu1-bisect]   pc: pipelines=0x%llx issue=0x%llx\n", bitsOf(a.pc), bitsOf(b.pc));
                if (std::memcmp(&a.mac, &b.mac, sizeof(a.mac)) != 0)
                    std::printf("[vu1-bisect]   mac: pipelines=%llx issue=%llx\n", bitsOf(a.mac), bitsOf(b.mac));
                if (std::memcmp(&a.clip, &b.clip, sizeof(a.clip)) != 0)
                    std::printf("[vu1-bisect]   clip: pipelines=%llx issue=%llx\n", bitsOf(a.clip), bitsOf(b.clip));
                if (std::memcmp(&a.status, &b.status, sizeof(a.status)) != 0)
                    std::printf("[vu1-bisect]   status: pipelines=%llx issue=%llx\n", bitsOf(a.status), bitsOf(b.status));
                if (std::memcmp(&a.cycles, &b.cycles, sizeof(a.cycles)) != 0)
                    std::printf("[vu1-bisect]   cycles: pipelines=%llu issue=%llu\n", bitsOf(a.cycles), bitsOf(b.cycles));
                for (size_t offset = 0u; offset + 16u <= dataA.size() && offset + 16u <= dataB.size(); offset += 16u)
                    if (std::memcmp(dataA.data() + offset, dataB.data() + offset, 16u) != 0)
                        std::printf("[vu1-bisect]   data qword %zu differs\n", offset / 16u);
                std::fflush(stdout);
                t.IsTrue(false, "bisect found a divergence (see [vu1-bisect] lines)");
                return;
            }
            std::printf("[vu1-bisect] no divergence for seed 0x%016llx\n", static_cast<unsigned long long>(seed));
        });

        // Opt-in divergence survey (PS2X_VU1_SURVEY=<programs>, PS2X_VU1_BISECT_MODE=drain for the
        // drain comparison): lists every program of the fuzz sequence whose final state differs and, in
        // the default mode, the pair that first made it differ, with a histogram of instruction kinds.
        tc.Run("VU1 divergence survey (opt-in via PS2X_VU1_SURVEY)", [](TestCase &t)
        {
            const char *countText = std::getenv("PS2X_VU1_SURVEY");
            if (countText == nullptr || countText[0] == '\0')
                return;
            const uint64_t count = std::strtoull(countText, nullptr, 10);
            const char *modeText = std::getenv("PS2X_VU1_BISECT_MODE");
            const bool drainMode = modeText != nullptr && modeText[0] == 'd';

            uint32_t differing = 0u;
            std::map<std::string, uint32_t> histogram;
            for (uint64_t index = 1u; index <= count; ++index)
            {
                const uint64_t seed = index * 0x9E3779B97F4A7C15ull;
                if (!vuFuzzModesDiffer(seed, drainMode, -1))
                    continue;
                ++differing;
                if (drainMode)
                {
                    std::printf("[vu1-survey] drain mismatch: index=%llu seed=0x%016llx\n",
                                static_cast<unsigned long long>(index), static_cast<unsigned long long>(seed));
                    continue;
                }
                int32_t culprit = -1;
                for (int32_t end = 0; end <= static_cast<int32_t>(kVuFuzzPairs); ++end)
                {
                    if (vuFuzzModesDiffer(seed, false, end))
                    {
                        culprit = end - 1;
                        break;
                    }
                }
                std::string kinds = "unknown";
                if (culprit >= 0)
                {
                    const auto pairs = vuFuzzProgramPairs(seed);
                    kinds = vuFuzzPairKinds(pairs[static_cast<size_t>(culprit)].first,
                                            pairs[static_cast<size_t>(culprit)].second);
                    if (differing <= 80u)
                        std::printf("[vu1-survey] index=%llu seed=0x%016llx pair=%d lower=%08x upper=%08x kinds=%s\n",
                                    static_cast<unsigned long long>(index), static_cast<unsigned long long>(seed),
                                    culprit, pairs[static_cast<size_t>(culprit)].first,
                                    pairs[static_cast<size_t>(culprit)].second, kinds.c_str());
                }
                ++histogram[kinds];
            }
            for (const auto &entry : histogram)
                std::printf("[vu1-survey] kinds %s: %u\n", entry.first.c_str(), entry.second);
            std::printf("[vu1-survey] mode=%s programs=%llu differing=%u\n", drainMode ? "drain" : "issue",
                        static_cast<unsigned long long>(count), differing);
            std::fflush(stdout);
        });

        // Opt-in characterization fuzz (PS2X_VU1_FUZZ=1): random microprograms executed in short
        // cycle slices with the architectural state hashed after every slice. Print the checksum
        // before touching the interpreter and set PS2X_VU1_FUZZ_EXPECT=<hex> afterwards to prove
        // that an optimization did not change any observable behavior.
        tc.Run("VU1 characterization fuzz checksum (opt-in via PS2X_VU1_FUZZ)", [](TestCase &t)
        {
            const char *enabled = std::getenv("PS2X_VU1_FUZZ");
            if (enabled == nullptr || enabled[0] == '\0' || enabled[0] == '0')
                return;

            VuFuzzHash combined;
            uint64_t kPrograms = 96u;
            if (const char *count = std::getenv("PS2X_VU1_FUZZ_PROGRAMS"))
                kPrograms = std::max<uint64_t>(1u, std::strtoull(count, nullptr, 10));
            uint32_t finished = 0u;
            // PS2X_VU1_FUZZ_WINDOW overrides the pipelined-write window (see setPipelinedWriteWindow).
            int64_t window = -1;
            if (const char *windowText = std::getenv("PS2X_VU1_FUZZ_WINDOW"))
                window = static_cast<int64_t>(std::strtoll(windowText, nullptr, 10));
            for (uint64_t seed = 1u; seed <= kPrograms; ++seed)
            {
                bool finishedNormally = false;
                const uint64_t programHash = runVuFuzzProgram(seed * 0x9E3779B97F4A7C15ull, &finishedNormally,
                                                              false, nullptr, window);
                combined.mix(&programHash, sizeof(programHash));
                finished += finishedNormally ? 1u : 0u;
            }
            std::printf("[vu1-fuzz] programs=%llu finished=%u checksum=0x%016llx\n",
                        static_cast<unsigned long long>(kPrograms), finished,
                        static_cast<unsigned long long>(combined.value));
            std::fflush(stdout);

            const char *expect = std::getenv("PS2X_VU1_FUZZ_EXPECT");
            if (expect != nullptr && expect[0] != '\0')
            {
                const uint64_t expected = std::strtoull(expect, nullptr, 16);
                t.IsTrue(expected == combined.value,
                         "VU1 interpreter behavior must match the recorded characterization checksum");
            }
        });

        // Opt-in throughput benchmark (PS2X_VU1_BENCH=1). It runs a vertex-transform-like
        // straight-line microprogram many times and prints ns per instruction pair plus a
        // checksum of the final architectural state, so interpreter optimizations can be
        // compared for speed and for unchanged results.
        tc.Run("VU1 interpreter throughput benchmark (opt-in via PS2X_VU1_BENCH)", [](TestCase &t)
        {
            const char *enabled = std::getenv("PS2X_VU1_BENCH");
            if (enabled == nullptr || enabled[0] == '\0' || enabled[0] == '0')
                return;

            Vu1Fixture fx;
            t.IsTrue(fx.initialize(), "VU1 fixture should initialize");

            constexpr uint32_t kLowerNop = 0x8000033Cu;
            constexpr uint32_t kBodyPairs = 480u;
            uint32_t pc = 0u;
            const auto emit = [&](uint32_t lower, uint32_t upper)
            {
                writeVuInstructionPair(fx.code, pc, lower, upper);
                pc += 8u;
            };
            // 16-pair block: two software-pipelined vertex transforms (MULA/MADDA chains through
            // ACC), post-processing that consumes results after their FMAC latency, and lower
            // LQ/SQ/IALU/DIV work, so the issue rate is close to one pair per cycle like real code.
            for (uint32_t block = 0u; block < kBodyPairs / 16u; ++block)
            {
                emit(makeVuLq(0xFu, 14u, 0u, 1), makeVuUpperSpecial(0x18u, 0xFu, 4u, 10u));     // MULAx v1
                emit(makeVuLq(0xFu, 15u, 0u, 2), makeVuUpperSpecial(0x09u, 0xFu, 4u, 11u));     // MADDAy
                emit(kLowerNop, makeVuUpperSpecial(0x0Au, 0xFu, 4u, 12u));                     // MADDAz
                emit(makeVuIaddiu(2u, 2u, 1), makeVuUpper(0x0Bu, 0xFu, 4u, 13u, 6u));          // MADDw vf6
                emit(makeVuSq(0xFu, 20u, 0u, 8), makeVuUpperSpecial(0x18u, 0xFu, 5u, 10u));    // MULAx v2
                emit(kLowerNop, makeVuUpperSpecial(0x09u, 0xFu, 5u, 11u));                     // MADDAy
                emit(kLowerNop, makeVuUpperSpecial(0x0Au, 0xFu, 5u, 12u));                     // MADDAz
                emit(makeVuDiv(20u, 21u, 0u, 1u), makeVuUpper(0x0Bu, 0xFu, 5u, 13u, 7u));      // MADDw vf7 + DIV
                emit(kLowerNop, makeVuUpper(0x2Au, 0xFu, 3u, 6u, 8u));                         // MUL vf8
                emit(makeVuSq(0xFu, 6u, 0u, 9), makeVuUpper(0x2Au, 0xFu, 3u, 7u, 9u));         // MUL vf9
                emit(kLowerNop, makeVuUpper(0x28u, 0xFu, 2u, 8u, 16u));                        // ADD vf16
                emit(makeVuSq(0xFu, 7u, 0u, 10), makeVuUpper(0x28u, 0xFu, 2u, 9u, 17u));       // ADD vf17
                emit(kLowerNop, makeVuUpper(0x2Fu, 0xFu, 11u, 10u, 22u));                      // MINI vf22
                emit(kLowerNop, makeVuUpper(0x2Bu, 0xFu, 13u, 12u, 23u));                      // MAX vf23
                emit(kLowerNop, makeVuUpperSpecial(0x15u, 0xFu, 18u, 16u));                    // FTOI4 vf18
                emit(kLowerNop, makeVuUpperSpecial(0x15u, 0xFu, 19u, 17u));                    // FTOI4 vf19
            }
            // Mark the last pair with the E bit (bit 30 of the upper word) and add its delay slot.
            {
                uint32_t lastUpper = 0u;
                std::memcpy(&lastUpper, fx.code + pc - 4u, sizeof(lastUpper));
                lastUpper |= (1u << 30);
                std::memcpy(fx.code + pc - 4u, &lastUpper, sizeof(lastUpper));
                emit(kLowerNop, kVuUpperNop);
            }

            const float qwords[6][4] = {
                {1.5f, 2.5f, 3.5f, 1.0f},
                {0.25f, -0.5f, 0.75f, 1.0f},
                {1.0f, 0.0f, 0.0f, 0.0f},
                {0.0f, 1.0f, 0.0f, 0.0f},
                {0.0f, 0.0f, 1.0f, 0.0f},
                {10.0f, 20.0f, 30.0f, 1.0f}};
            for (uint32_t i = 0u; i < 6u; ++i)
                writeVuQword(fx.data, i, qwords[i]);

            VU1Interpreter vu1;
            for (uint32_t reg = 10u; reg <= 13u; ++reg)
                for (uint32_t lane = 0u; lane < 4u; ++lane)
                    vu1.state().vf[reg][lane] = 0.25f * static_cast<float>(reg - 8u) + 0.125f * static_cast<float>(lane);
            for (uint32_t reg = 2u; reg <= 5u; ++reg)
                for (uint32_t lane = 0u; lane < 4u; ++lane)
                    vu1.state().vf[reg][lane] = 0.5f + 0.375f * static_cast<float>(reg) - 0.0625f * static_cast<float>(lane);
            for (uint32_t reg = 20u; reg <= 21u; ++reg)
                for (uint32_t lane = 0u; lane < 4u; ++lane)
                    vu1.state().vf[reg][lane] = 3.0f + static_cast<float>(reg + lane);
            vu1.state().vi[1] = 0;

            // PS2X_VU1_BENCH_ITERATIONS lengthens the run (e.g. to attach a sampling profiler).
            uint32_t kIterations = 3000u;
            if (const char *iterations = std::getenv("PS2X_VU1_BENCH_ITERATIONS"))
                kIterations = static_cast<uint32_t>(std::max<unsigned long>(1ul, std::strtoul(iterations, nullptr, 10)));
            // The timed loop runs PS2X_VU1_BENCH_ROUNDS times (default 8) and the fastest round is the
            // reported figure, which filters out scheduling noise from other processes. The checksum and
            // cycle count are taken after the first round only, so they depend on PS2X_VU1_BENCH_ITERATIONS
            // alone and stay comparable between runs.
            uint32_t rounds = 8u;
            if (const char *roundsText = std::getenv("PS2X_VU1_BENCH_ROUNDS"))
                rounds = static_cast<uint32_t>(std::max<unsigned long>(1ul, std::strtoul(roundsText, nullptr, 10)));
            const uint64_t pairs = static_cast<uint64_t>(kIterations) * (kBodyPairs + 2u);
            double bestNanoseconds = 0.0;
            double totalNanoseconds = 0.0;
            uint64_t checksum = 1469598103934665603ull;
            uint64_t cycles = 0u;
            for (uint32_t round = 0u; round < rounds; ++round)
            {
                const auto start = std::chrono::steady_clock::now();
                for (uint32_t iteration = 0u; iteration < kIterations; ++iteration)
                {
                    vu1.execute(fx.code, PS2_VU1_CODE_SIZE,
                                fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem,
                                0u, 0u, 0u, 1000000u);
                }
                const auto elapsed = std::chrono::steady_clock::now() - start;
                const double nanoseconds = static_cast<double>(
                    std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count());
                totalNanoseconds += nanoseconds;
                if (round == 0u || nanoseconds < bestNanoseconds)
                    bestNanoseconds = nanoseconds;

                if (round == 0u)
                {
                    const auto mix = [&](const void *bytes, size_t size)
                    {
                        const uint8_t *p = static_cast<const uint8_t *>(bytes);
                        for (size_t i = 0u; i < size; ++i)
                        {
                            checksum ^= p[i];
                            checksum *= 1099511628211ull;
                        }
                    };
                    mix(vu1.state().vf, sizeof(vu1.state().vf));
                    mix(vu1.state().vi, sizeof(vu1.state().vi));
                    mix(vu1.state().acc, sizeof(vu1.state().acc));
                    mix(&vu1.state().q, sizeof(vu1.state().q));
                    mix(&vu1.state().mac, sizeof(vu1.state().mac));
                    mix(&vu1.state().status, sizeof(vu1.state().status));
                    mix(&vu1.state().clip, sizeof(vu1.state().clip));
                    mix(fx.data, 16u * 16u);
                    cycles = vu1.state().cycles;
                }
            }

            std::printf("[vu1-bench] %.1f ns/pair best of %u rounds (mean %.1f) over %llu pairs, cycles=%llu, checksum=0x%016llx\n",
                        bestNanoseconds / static_cast<double>(pairs),
                        rounds,
                        totalNanoseconds / static_cast<double>(pairs) / static_cast<double>(rounds),
                        static_cast<unsigned long long>(pairs),
                        static_cast<unsigned long long>(cycles),
                        static_cast<unsigned long long>(checksum));
            std::fflush(stdout);
        });

        // Opt-in replay of VU1 kicks captured from a real game run (PS2X_VU1_REPLAY=<capture file>). Every
        // recorded MSCAL starts again from its recorded state; the final state, VU data memory and XGKICK packets
        // must equal what the original run produced, and the time spent is reported per microprogram
        // (PS2X_VU1_REPLAY_ROUNDS=<n> repeats the whole set and keeps the fastest round, PS2X_VU1_REPLAY_MAX=<n>
        // limits the kicks). Capture layout, little endian: "VU1CAP01", u32 sizeof(VU1State), u32 code size,
        // u32 data size; then records: u32 1, u64 hash, code bytes | u32 2 (MSCAL) or 3 (MSCNT), u64 code hash,
        // u32 start pc, top, itop, max cycles, VU1State before, data before, VU1State after, u64 data-after hash,
        // u64 packet hash, u64 packets.
        tc.Run("VU1 replay of captured game kicks (opt-in via PS2X_VU1_REPLAY)", [](TestCase &t)
        {
            const char *path = std::getenv("PS2X_VU1_REPLAY");
            if (path == nullptr || path[0] == '\0')
                return;
            std::FILE *file = std::fopen(path, "rb");
            t.IsTrue(file != nullptr, "the VU1 capture file should open");
            if (file == nullptr)
                return;

            struct Kick
            {
                uint64_t codeHash = 0u;
                uint32_t startPc = 0u, top = 0u, itop = 0u, maxCycles = 0u;
                bool resume = false; // MSCNT: continues from the recorded state instead of starting at startPc
                VU1State pre{}, post{};
                std::vector<uint8_t> data;
                uint64_t dataHash = 0u, packetHash = 0u, packetCount = 0u;
            };
            const auto fnv = [](uint64_t hash, const uint8_t *bytes, size_t count)
            {
                for (size_t i = 0u; i < count; ++i)
                {
                    hash ^= bytes[i];
                    hash *= 1099511628211ull;
                }
                return hash;
            };
            constexpr uint64_t kFnvBasis = 1469598103934665603ull;

            std::map<uint64_t, std::vector<uint8_t>> codes;
            std::vector<Kick> kicks;
            char magic[8]{};
            uint32_t sizes[3]{};
            const bool headerOk = std::fread(magic, 1, sizeof(magic), file) == sizeof(magic) &&
                                  std::memcmp(magic, "VU1CAP01", sizeof(magic)) == 0 &&
                                  std::fread(sizes, sizeof(sizes), 1, file) == 1 &&
                                  sizes[0] == sizeof(VU1State) && sizes[1] == PS2_VU1_CODE_SIZE && sizes[2] == PS2_VU1_DATA_SIZE;
            t.IsTrue(headerOk, "the VU1 capture header should match this build");
            size_t maxKicks = static_cast<size_t>(-1);
            if (const char *limit = std::getenv("PS2X_VU1_REPLAY_MAX"))
                maxKicks = static_cast<size_t>(std::max<unsigned long long>(1ull, std::strtoull(limit, nullptr, 10)));
            while (headerOk && kicks.size() < maxKicks)
            {
                uint32_t tag = 0u;
                if (std::fread(&tag, sizeof(tag), 1, file) != 1)
                    break;
                if (tag == 1u)
                {
                    uint64_t hash = 0u;
                    std::vector<uint8_t> code(PS2_VU1_CODE_SIZE);
                    if (std::fread(&hash, sizeof(hash), 1, file) != 1 || std::fread(code.data(), 1, code.size(), file) != code.size())
                        break;
                    codes[hash] = std::move(code);
                }
                else if (tag == 2u || tag == 3u)
                {
                    Kick kick;
                    kick.resume = tag == 3u;
                    uint32_t head[4]{};
                    kick.data.resize(PS2_VU1_DATA_SIZE);
                    if (std::fread(&kick.codeHash, sizeof(kick.codeHash), 1, file) != 1 ||
                        std::fread(head, sizeof(head), 1, file) != 1 ||
                        std::fread(&kick.pre, sizeof(kick.pre), 1, file) != 1 ||
                        std::fread(kick.data.data(), 1, kick.data.size(), file) != kick.data.size() ||
                        std::fread(&kick.post, sizeof(kick.post), 1, file) != 1 ||
                        std::fread(&kick.dataHash, sizeof(kick.dataHash), 1, file) != 1 ||
                        std::fread(&kick.packetHash, sizeof(kick.packetHash), 1, file) != 1 ||
                        std::fread(&kick.packetCount, sizeof(kick.packetCount), 1, file) != 1)
                        break;
                    kick.startPc = head[0];
                    kick.top = head[1];
                    kick.itop = head[2];
                    kick.maxCycles = head[3];
                    kicks.push_back(std::move(kick));
                }
                else
                    break;
            }
            std::fclose(file);
            t.IsTrue(!kicks.empty(), "the VU1 capture should hold at least one kick");
            if (kicks.empty())
                return;
            // One code upload per microprogram, like the game's MPG upload followed by many kicks.
            std::stable_sort(kicks.begin(), kicks.end(), [](const Kick &a, const Kick &b) { return a.codeHash < b.codeHash; });

            Vu1Fixture fx;
            t.IsTrue(fx.initialize(), "VU1 fixture should initialize");
            uint64_t packetHash = kFnvBasis, packetCount = 0u;
            fx.mem.setGifPacketCallback([&](const uint8_t *data, uint32_t sizeBytes)
            {
                // Same combination as the capture: hash = (hash ^ fnv(packet)) * prime, starting from zero.
                packetHash = (packetHash ^ fnv(kFnvBasis, data, sizeBytes)) * 1099511628211ull;
                ++packetCount;
            });

            uint32_t rounds = 1u;
            if (const char *roundsText = std::getenv("PS2X_VU1_REPLAY_ROUNDS"))
                rounds = static_cast<uint32_t>(std::max<unsigned long>(1ul, std::strtoul(roundsText, nullptr, 10)));

            const auto upload = [&](const std::vector<uint8_t> &code)
            {
                std::vector<uint8_t> packet;
                for (uint32_t chunk = 0u; chunk < PS2_VU1_CODE_SIZE / 2048u; ++chunk)
                {
                    appendU32(packet, makeVifCmd(0x4Au, 0u, static_cast<uint16_t>(chunk * 256u)));
                    packet.insert(packet.end(), code.begin() + chunk * 2048u, code.begin() + (chunk + 1u) * 2048u);
                }
                fx.mem.processVIF1Data(packet.data(), static_cast<uint32_t>(packet.size()));
            };
            const auto differs = [](const VU1State &a, const VU1State &b) -> const char *
            {
#define PS2X_REPLAY_FIELD(name) if (std::memcmp(&a.name, &b.name, sizeof(a.name)) != 0) return #name
                PS2X_REPLAY_FIELD(vf); PS2X_REPLAY_FIELD(vi); PS2X_REPLAY_FIELD(acc); PS2X_REPLAY_FIELD(q);
                PS2X_REPLAY_FIELD(p); PS2X_REPLAY_FIELD(i); PS2X_REPLAY_FIELD(r); PS2X_REPLAY_FIELD(pc);
                PS2X_REPLAY_FIELD(mac); PS2X_REPLAY_FIELD(clip); PS2X_REPLAY_FIELD(status); PS2X_REPLAY_FIELD(ebit);
                PS2X_REPLAY_FIELD(haltAfterDelaySlot); PS2X_REPLAY_FIELD(dBitEnabled); PS2X_REPLAY_FIELD(tBitEnabled);
                PS2X_REPLAY_FIELD(stoppedByD); PS2X_REPLAY_FIELD(stoppedByT); PS2X_REPLAY_FIELD(top); PS2X_REPLAY_FIELD(itop);
                PS2X_REPLAY_FIELD(branchPending); PS2X_REPLAY_FIELD(branchTarget); PS2X_REPLAY_FIELD(branchDelay);
#undef PS2X_REPLAY_FIELD
                return nullptr;
            };

            VU1Interpreter vu1;
            uint64_t mismatches = 0u;
            double bestMs = 0.0;
            std::map<uint64_t, std::pair<double, uint64_t>> perCode; // code hash -> (best ns, cycles), last round
            uint64_t totalCycles = 0u;
            for (uint32_t round = 0u; round < rounds; ++round)
            {
                uint64_t currentCode = 0u;
                bool haveCode = false;
                uint64_t cycleBase = vu1.state().cycles;
                double totalNs = 0.0;
                totalCycles = 0u;
                std::map<uint64_t, std::pair<double, uint64_t>> roundPerCode;
                for (const Kick &kick : kicks)
                {
                    if (!haveCode || kick.codeHash != currentCode)
                    {
                        upload(codes[kick.codeHash]);
                        currentCode = kick.codeHash;
                        haveCode = true;
                    }
                    std::memcpy(fx.data, kick.data.data(), PS2_VU1_DATA_SIZE);
                    vu1.state() = kick.pre;
                    if (kick.resume)
                    {
                        // resume() starts from an empty scheduler whose CLIP history is the state's CLIP: a zero-budget
                        // execute() resets the scheduler that way, then the recorded state is put back.
                        vu1.execute(fx.code, PS2_VU1_CODE_SIZE, fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem, 0u, 0u, 0u, 0u);
                        vu1.state() = kick.pre;
                    }
                    packetHash = 0u;
                    packetCount = 0u;
                    const auto start = std::chrono::steady_clock::now();
                    if (kick.resume)
                        vu1.resume(fx.code, PS2_VU1_CODE_SIZE, fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem,
                                   kick.top, kick.itop, kick.maxCycles);
                    else
                        vu1.execute(fx.code, PS2_VU1_CODE_SIZE, fx.data, PS2_VU1_DATA_SIZE, fx.gs, &fx.mem,
                                    kick.startPc, kick.top, kick.itop, kick.maxCycles);
                    const double ns = static_cast<double>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                              std::chrono::steady_clock::now() - start)
                                                              .count());
                    totalNs += ns;
                    const uint64_t cycles = vu1.state().cycles - cycleBase;
                    cycleBase = vu1.state().cycles;
                    totalCycles += cycles;
                    auto &entry = roundPerCode[kick.codeHash];
                    entry.first += ns;
                    entry.second += cycles;
                    if (round != 0u)
                        continue;

                    // The recorded cycle counter is cumulative over the whole game run and the replay's over this
                    // replay, so the cycles each kick took are compared instead of the counters.
                    VU1State replayed = vu1.state();
                    replayed.cycles = kick.post.cycles;
                    const char *why = differs(replayed, kick.post);
                    if (why == nullptr && cycles != kick.post.cycles - kick.pre.cycles)
                        why = "cycles";
                    if (why == nullptr && fnv(kFnvBasis, fx.data, PS2_VU1_DATA_SIZE) != kick.dataHash)
                        why = "data memory";
                    if (why == nullptr && (packetHash != kick.packetHash || packetCount != kick.packetCount))
                        why = "xgkick packets";
                    if (why != nullptr)
                    {
                        if (++mismatches <= 10u)
                            std::printf("[vu1-replay] MISMATCH kick %llu code=%016llx start=0x%x field=%s\n",
                                        static_cast<unsigned long long>(&kick - kicks.data()),
                                        static_cast<unsigned long long>(kick.codeHash), kick.startPc, why);
                    }
                }
                if (round == 0u || totalNs < bestMs * 1.0e6)
                {
                    bestMs = totalNs / 1.0e6;
                    perCode = roundPerCode;
                }
            }

            std::printf("[vu1-replay] kicks=%zu programs=%zu mismatches=%llu cycles=%llu best %.2f ms (%.1f ns/cycle, %.1f us/kick) over %u round(s)\n",
                        kicks.size(), codes.size(), static_cast<unsigned long long>(mismatches),
                        static_cast<unsigned long long>(totalCycles), bestMs,
                        bestMs * 1.0e6 / static_cast<double>(std::max<uint64_t>(1u, totalCycles)),
                        bestMs * 1.0e3 / static_cast<double>(kicks.size()), rounds);            std::vector<std::pair<uint64_t, std::pair<double, uint64_t>>> ranked(perCode.begin(), perCode.end());
            std::sort(ranked.begin(), ranked.end(), [](const auto &a, const auto &b) { return a.second.first > b.second.first; });
            for (size_t i = 0u; i < ranked.size() && i < 8u; ++i)
                std::printf("[vu1-replay]   program %016llx: %.2f ms, %llu cycles (%.1f ns/cycle)\n",
                            static_cast<unsigned long long>(ranked[i].first), ranked[i].second.first / 1.0e6,
                            static_cast<unsigned long long>(ranked[i].second.second),
                            ranked[i].second.first / static_cast<double>(std::max<uint64_t>(1u, ranked[i].second.second)));
            std::fflush(stdout);
            t.Equals(mismatches, static_cast<uint64_t>(0u), "every replayed VU1 kick must reproduce the recorded outcome");
        });
    });
}
