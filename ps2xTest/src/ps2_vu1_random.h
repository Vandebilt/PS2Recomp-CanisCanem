#pragma once
// Random VU1 microprograms with their translation (tools/vu1gen.py --random), run both ways: a translated program has to leave
// the registers, the flags, the cycle count, the data memory and the GIF packets the interpreter leaves, also when the cycle
// budget cuts it into slices.
#include "../../ps2xRuntime/src/lib/vu/ps2_vu1_program.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <random>
#include <string>
#include <vector>

struct VU1RandomProgram
{
    const uint32_t *words;
    uint32_t wordCount;
    const VU1TranslatedProgram *program;
};
extern const VU1RandomProgram vu1RandomPrograms[];
extern const uint32_t vu1RandomProgramCount;

// What runs the programs: micro and data memory (16 KB each), a function that runs one slice of the code at an address, and
// where the GIF packets go. Only code that sits in the micro memory is translated, so the reference runs use a copy.
struct VU1RandomMachine
{
    uint8_t *code = nullptr;
    uint8_t *data = nullptr;
    std::function<void(VU1Interpreter &vu, uint8_t *code, bool start, uint32_t cycles)> run;
    std::vector<uint8_t> packets;
    std::vector<uint8_t> copy = std::vector<uint8_t>(0x4000u);
};

struct VU1RandomOutcome
{
    std::vector<VU1State> slices;
    std::vector<bool> ended; // by an E bit; otherwise the budget ran out halfway
    std::vector<uint8_t> data, packets;
};

inline uint32_t vu1RandomWord(std::mt19937 &random)
{
    static constexpr uint32_t kSpecial[] = {0x00000000u, 0x80000000u, 0x3F800000u, 0xBF800000u, 0x00000001u, 0x807FFFFFu, 0x00800000u,
                                            0x80800000u, 0x7F7FFFFFu, 0xFF7FFFFFu, 0x7F800000u, 0xFF800000u, 0x7FC00000u, 0xFFFFFFFFu,
                                            0x4F000000u, 0xCF000000u, 0x5F800000u, 0x1F800000u, 0x000001C0u, 0xFFFFFF40u};
    const uint32_t r = random();
    if (r % 4u == 0u)
        return kSpecial[(r >> 8) % (sizeof(kSpecial) / sizeof(kSpecial[0]))];
    // A magnitude the others can be added to and compared with, or any exponent.
    const uint32_t exponent = r % 4u == 1u ? random() % 256u : 120u + random() % 16u;
    return (random() & 0x807FFFFFu) | (exponent << 23);
}

// The memory the programs expect: anything in the area they write (qwords 0x000 - 0x2FF) and the GIF packets they kick.
inline void vu1RandomMemory(std::mt19937 &random, uint8_t *data)
{
    for (uint32_t offset = 0u; offset < 0x4000u; offset += 4u)
    {
        const uint32_t word = vu1RandomWord(random);
        std::memcpy(data + offset, &word, 4u);
    }
    const auto tag = [&](uint32_t qword, uint64_t nloop, uint64_t format, uint64_t nreg, bool last)
    {
        const uint64_t value = nloop | (last ? 0x8000ull : 0ull) | (format << 58) | (nreg << 60);
        std::memcpy(data + (qword & 0x3FFu) * 16u, &value, 8u);
    };
    tag(0x300u, 1u + random() % 6u, 0u, 1u + random() % 4u, true); // PACKED
    const uint32_t loops = 1u + random() % 5u, registers = 1u + random() % 3u;
    tag(0x340u, loops, 1u, registers, false); // REGLIST, followed by an IMAGE
    tag(0x341u + (loops * registers + 1u) / 2u, random() % 8u, 2u, 0u, true);
    tag(0x3FCu, 7u, 2u, 1u, true); // wraps around the end of the memory
}

inline VU1RandomOutcome vu1RunRandom(VU1RandomMachine &machine, const VU1RandomProgram &program, uint32_t seed, uint32_t sliceCycles,
                                     bool translated, uint32_t status = 0x3C0u)
{
    std::mt19937 random(seed);
    uint8_t *const code = translated ? machine.code : machine.copy.data();
    std::memset(code, 0, 0x4000u);
    std::memcpy(code, program.words, program.wordCount * 4u);
    vu1RandomMemory(random, machine.data);
    machine.packets.clear();
    VU1Interpreter vu;
    VU1State &s = vu.state();
    for (uint32_t r = 1u; r < 32u; ++r)
        for (float &lane : s.vf[r])
        {
            const uint32_t word = vu1RandomWord(random);
            std::memcpy(&lane, &word, 4u);
        }
    for (uint32_t r = 1u; r < 16u; ++r)
        s.vi[r] = static_cast<int16_t>(random() % 3u == 0u ? random() : random() % 4u);
    for (float &lane : s.acc)
        lane = static_cast<float>(static_cast<int32_t>(random() % 2001u) - 1000) * 0.25f;
    s.q = 0.75f;
    s.p = 1.25f;
    s.i = 3.5f;
    s.mac = random() & 0xFFFFu;
    s.clip = random() & 0xFFFFFFu;
    s.status = status | (random() & 0xC3Fu); // 0x3C0: the sticky flags of the FMACs are set, as after the first frames of a game

    VU1RandomOutcome out;
    uint32_t ends = 0u;
    for (uint32_t slice = 0u; slice < 400u && ends < 3u; ++slice)
    {
        const uint64_t before = vu.state().cycles;
        machine.run(vu, code, slice == 0u, sliceCycles);
        out.slices.push_back(vu.state());
        out.ended.push_back(vu.state().cycles - before != sliceCycles);
        ends += out.ended.back() ? 1u : 0u; // the next slice resumes behind the E bit
    }
    out.data.assign(machine.data, machine.data + 0x4000u);
    out.packets = machine.packets;
    return out;
}

// Empty when both runs match, the first difference otherwise.
inline std::string vu1RandomDifference(const VU1RandomOutcome &expected, const VU1RandomOutcome &actual)
{
    char text[200];
    for (size_t i = 0u; i < expected.slices.size() && i < actual.slices.size(); ++i)
    {
        const VU1State &a = expected.slices[i], &b = actual.slices[i];
        const auto words = [&](const char *name, const void *x, const void *y, uint32_t count) -> bool
        {
            for (uint32_t w = 0u; w < count; ++w)
            {
                uint32_t left, right;
                std::memcpy(&left, static_cast<const uint8_t *>(x) + w * 4u, 4u);
                std::memcpy(&right, static_cast<const uint8_t *>(y) + w * 4u, 4u);
                if (left != right)
                {
                    std::snprintf(text, sizeof(text), "slice %u %s[%u]: %08x, interpreter %08x", static_cast<unsigned>(i), name, w, right, left);
                    return true;
                }
            }
            return false;
        };
        // Halfway, the flags of the latest operation may be missing when nothing in the program is going to read them.
        const uint32_t macMask = expected.ended[i] ? 0xFFFFu : 0u, statusMask = expected.ended[i] ? 0xFFFu : 0xFF0u;
        const uint32_t macA = a.mac & macMask, macB = b.mac & macMask, statusA = a.status & statusMask, statusB = b.status & statusMask;
        const uint32_t pendingA = a.branchPending ? a.branchTarget | 0x10000u : 0u, pendingB = b.branchPending ? b.branchTarget | 0x10000u : 0u;
        if (words("pc", &a.pc, &b.pc, 1u) || words("cycles", &a.cycles, &b.cycles, 2u) || words("vi", a.vi, b.vi, 16u) || words("vf", a.vf, b.vf, 128u) ||
            words("acc", a.acc, b.acc, 4u) || words("q", &a.q, &b.q, 1u) || words("p", &a.p, &b.p, 1u) || words("i", &a.i, &b.i, 1u) || words("mac", &macA, &macB, 1u) ||
            words("status", &statusA, &statusB, 1u) || words("clip", &a.clip, &b.clip, 1u) || words("branch", &pendingA, &pendingB, 1u))
            return text;
        if (a.ebit != b.ebit)
            return "E bit";
    }
    if (expected.slices.size() != actual.slices.size())
        return "number of slices";
    for (size_t i = 0u; i < expected.data.size(); ++i)
        if (expected.data[i] != actual.data[i])
        {
            std::snprintf(text, sizeof(text), "data memory at %04x", static_cast<unsigned>(i));
            return text;
        }
    return expected.packets == actual.packets ? std::string() : "GIF packets";
}
