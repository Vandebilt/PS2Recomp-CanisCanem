// Writes random guest functions the way the recompiler writes them, one file each, plus a table with every address they can be
// entered at. The tests compare them with their fast twins (ps2xRuntime/tools/eefast.py, ps2_ee_fast_tests.cpp).
// usage: ps2x_ee_twin_functions SEED COUNT OUTDIR
#include "ps2recomp/code_generator.h"
#include "ps2recomp/instructions.h"
#include "ps2recomp/r5900_decoder.h"
#include "ps2recomp/types.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <random>
#include <regex>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

using namespace ps2recomp;

namespace
{
    constexpr uint32_t kFirstAddress = 0x00100000u, kFunctionBytes = 0x1000u;

    // Registers: 4 and 5 point to data and 28 to the globals, nobody writes them; 16 and 17 count loops, 18 is another pointer
    // and 19 a saved register; 9 points to odd places (scratchpad, the end of RDRAM); the rest hold anything.
    class Writer
    {
    public:
        // `address`: where it will be; `callees`: where the functions before this one begin.
        Writer(uint32_t seed, uint32_t index, uint32_t address, const std::vector<uint32_t> &callees)
            : m_random(seed * 1000u + index), m_index(index), m_address(address), m_callees(callees) {}

        std::vector<uint32_t> write()
        {
            m_leaf = m_index == 0u || pick(4u) == 0u;
            m_frameless = m_leaf && pick(3u) == 0u; // it only finds what its caller left on the stack for it
            const uint32_t frame = m_frameless ? 0u : m_leaf ? 0x40u : 0x80u;
            const bool saves = !m_frameless && (!m_leaf || pick(2u) == 0u);
            if (!m_frameless)
                emit(i(9u, 29u, 29u, 0u - frame));
            if (!m_leaf)
                emit(i(0x3Fu, 29u, 31u, 0x70u)); // sd $ra
            if (saves)
                for (uint32_t r = 0u; r < 4u; ++r)
                    emit(i(0x1Fu, 29u, 16u + r, 0x10u * r + (m_leaf ? 0u : 0x20u))); // sq $s0-$s3
            m_saved = saves;
            emit(saves ? i(9u, 4u, 18u, 0x20u) : 0u);
            if (!m_leaf && pick(3u) == 0u)
                callItself();
            body(0u);
            emit(alu());
            if (saves)
                for (uint32_t r = 0u; r < 4u; ++r)
                    emit(i(0x1Eu, 29u, 16u + r, 0x10u * r + (m_leaf ? 0u : 0x20u)));
            if (!m_leaf)
                emit(i(0x37u, 29u, 31u, 0x70u));
            if (m_index != 0u && pick(5u) == 0u)
                emit(2u << 26 | callee() >> 2); // it goes on as another function, which returns for it
            else
                emit(0x03E00008u);
            emit(m_frameless ? 0u : i(9u, 29u, 29u, frame));
            return m_code;
        }

    private:
        std::mt19937 m_random;
        uint32_t m_index, m_address;
        const std::vector<uint32_t> &m_callees;
        bool m_leaf = false, m_frameless = false, m_saved = false;
        std::vector<uint32_t> m_code;

        uint32_t pick(uint32_t n) { return m_random() % n; }
        template <size_t N>
        uint32_t of(const uint32_t (&list)[N]) { return list[pick(static_cast<uint32_t>(N))]; }
        void emit(uint32_t word) { m_code.push_back(word); }
        static uint32_t i(uint32_t op, uint32_t rs, uint32_t rt, uint32_t imm) { return op << 26 | rs << 21 | rt << 16 | (imm & 0xFFFFu); }
        static uint32_t r(uint32_t fn, uint32_t rs, uint32_t rt, uint32_t rd, uint32_t sa = 0u) { return rs << 21 | rt << 16 | rd << 11 | sa << 6 | fn; }
        static uint32_t f(uint32_t fn, uint32_t ft, uint32_t fs, uint32_t fd, uint32_t fmt = 16u) { return 0x11u << 26 | fmt << 21 | ft << 16 | fs << 11 | fd << 6 | fn; }

        uint32_t free()
        {
            static constexpr uint32_t list[] = {2u, 3u, 6u, 7u, 8u, 10u, 11u, 12u, 13u, 14u, 15u, 24u, 25u};
            return m_saved && pick(8u) == 0u ? 19u : of(list);
        }
        uint32_t source()
        {
            static constexpr uint32_t list[] = {0u, 4u, 5u};
            return pick(6u) == 0u ? of(list) : free();
        }

        uint32_t callee() { return m_callees[pick(static_cast<uint32_t>(m_callees.size()))]; }

        // Up to three times: the count is in a place among the globals that nothing else writes. What the call comes back to may be
        // the beginning of a loop, where the scheduler can take over: the address alone does not say then which of them it is.
        void callItself()
        {
            constexpr uint32_t kLeft = 0x300u;
            emit(i(0x23u, 28u, 2u, kLeft));
            emit(i(0x0Cu, 2u, 2u, 3u)); // andi
            const size_t branch = m_code.size();
            emit(4u << 26 | 2u << 21); // beq $v0, $zero, past all of this
            emit(i(9u, 2u, 2u, 0u - 1u));
            emit(i(0x2Bu, 28u, 2u, kLeft));
            emit(i(9u, 0u, 16u, 1u + pick(6u)));
            emit(3u << 26 | m_address >> 2);
            emit(any());
            const size_t top = m_code.size();
            straight(1u, 3u);
            if (pick(3u) != 0u)
            {
                emit(i(9u, 16u, 16u, 0u - 1u));
                const size_t again = m_code.size();
                emit(5u << 26 | 16u << 21 | (static_cast<uint32_t>(top - again - 1u) & 0xFFFFu));
                emit(any());
            }
            m_code[branch] |= static_cast<uint32_t>(m_code.size() - branch - 1u) & 0xFFFFu;
        }

        uint32_t alu()
        {
            static constexpr uint32_t three[] = {0x20u, 0x21u, 0x23u, 0x2Du, 0x2Fu, 0x24u, 0x25u, 0x26u, 0x27u, 0x2Au, 0x2Bu, 0x0Au, 0x0Bu, 0x04u, 0x06u, 0x07u, 0x14u, 0x16u, 0x17u};
            static constexpr uint32_t shifts[] = {0x00u, 0x02u, 0x03u, 0x38u, 0x3Au, 0x3Bu, 0x3Cu, 0x3Eu, 0x3Fu};
            static constexpr uint32_t immediates[] = {9u, 9u, 9u, 0x19u, 0x0Au, 0x0Bu, 0x0Cu, 0x0Du, 0x0Eu, 0x0Fu};
            static constexpr uint32_t packed[] = {0x70000088u | 0x12u << 6, 0x70000089u | 0x0Eu << 6, 0x700000A9u | 0x12u << 6, 0x70000089u | 0x12u << 6, 0x70000008u, 0x70000008u | 0x01u << 6}; // pextlw pcpyld por pand paddw psubw
            switch (pick(12u))
            {
            case 0u:
            case 1u:
            case 2u:
            case 3u:
            {
                const uint32_t fn = of(three);
                return r(fn == 0x20u ? 0x21u : fn, source(), source(), free());
            }
            case 4u:
            case 5u:
                return r(of(shifts), 0u, source(), free(), pick(32u));
            case 6u:
            case 7u:
            case 8u:
            {
                const uint32_t op = of(immediates);
                return i(op, op == 0x0Fu ? 0u : source(), free(), m_random());
            }
            case 9u:
                return of(packed) | source() << 21 | source() << 16 | free() << 11;
            case 10u:
                return pick(2u) == 0u ? r(0x18u, source(), source(), pick(2u) * free()) : r(0x1Au, source(), source(), 0u); // mult, div
            default:
            {
                static constexpr uint32_t moves[] = {0x00000012u, 0x00000010u, 0x70000030u, 0x70000070u}; // mflo mfhi pmfhl.lw pmfhl.uw
                return of(moves) | free() << 11;
            }
            }
        }

        uint32_t memory()
        {
            static constexpr uint32_t ops[] = {0x20u, 0x24u, 0x21u, 0x25u, 0x23u, 0x23u, 0x23u, 0x27u, 0x37u, 0x1Eu, 0x28u, 0x29u, 0x2Bu, 0x2Bu, 0x3Fu, 0x1Fu, 0x31u, 0x31u, 0x39u, 0x39u, 0x36u, 0x3Eu,
                                               0x22u, 0x26u, 0x1Au, 0x1Bu, 0x2Au, 0x2Eu, 0x2Cu, 0x2Du}; // the last ones: unaligned halves
            const uint32_t op = of(ops);
            const uint32_t size = op == 0x1Eu || op == 0x1Fu || op == 0x36u || op == 0x3Eu ? 16u : op == 0x37u || op == 0x3Fu ? 8u : op == 0x20u || op == 0x24u || op == 0x28u || op == 0x22u || op == 0x26u || op == 0x1Au || op == 0x1Bu || op == 0x2Au || op == 0x2Eu || op == 0x2Cu || op == 0x2Du ? 1u : op == 0x21u || op == 0x25u || op == 0x29u ? 2u : 4u;
            const uint32_t place = pick(8u);
            const uint32_t base = place < 3u ? 4u : place < 5u ? 5u : place == 5u ? 28u : place == 6u ? 29u : m_saved ? 18u : 4u;
            uint32_t offset = base == 29u ? pick(m_leaf && !m_frameless ? 0x40u : 0x20u) : (pick(0x200u) - 0x100u);
            if (base == 29u && m_leaf && m_saved)
                offset = 0x40u + pick(0x20u); // the caller's locals, not the saved registers
            offset &= ~(size - 1u);
            const bool store = op == 0x28u || op == 0x29u || op == 0x2Bu || op == 0x3Fu || op == 0x1Fu || op == 0x2Au || op == 0x2Eu || op == 0x2Cu || op == 0x2Du;
            const uint32_t rt = op == 0x31u || op == 0x39u ? pick(10u) : op == 0x36u || op == 0x3Eu ? 1u + pick(9u) : store ? source() : free();
            return i(op, base, rt, offset);
        }

        uint32_t floating()
        {
            static constexpr uint32_t ops[] = {0u, 0u, 1u, 1u, 2u, 2u, 2u, 3u, 4u, 5u, 6u, 7u, 0x16u, 0x18u, 0x19u, 0x1Au, 0x1Au, 0x1Cu, 0x1Cu, 0x1Du, 0x1Eu, 0x1Fu, 0x24u, 0x28u, 0x29u};
            static constexpr uint32_t compares[] = {0x32u, 0x34u, 0x36u};
            switch (pick(8u))
            {
            case 0u:
                return 0x11u << 26 | 4u << 21 | source() << 16 | pick(10u) << 11; // mtc1
            case 1u:
                return 0x11u << 26 | free() << 16 | pick(10u) << 11; // mfc1
            case 2u:
                return f(0x20u, 0u, pick(10u), pick(10u), 20u); // cvt.s.w
            case 3u:
                return f(of(compares), pick(10u), pick(10u), 0u);
            default:
            {
                const uint32_t fn = of(ops);
                const bool single = fn == 5u || fn == 6u || fn == 7u || fn == 0x24u, toAcc = fn == 0x18u || fn == 0x19u || fn == 0x1Au || fn == 0x1Eu || fn == 0x1Fu;
                return f(fn, single ? 0u : pick(10u), fn == 4u ? 0u : pick(10u), toAcc ? 0u : pick(10u));
            }
            }
        }

        uint32_t vector()
        {
            static constexpr uint32_t ops[] = {0x28u, 0x2Au, 0x2Cu, 0x29u, 0x2Du, 0x2Bu, 0x2Fu};
            const uint32_t base = 0x4A000000u | (pick(2u) == 0u ? 15u : 1u + pick(15u)) << 21 | pick(10u) << 16 | pick(10u) << 11;
            switch (pick(6u))
            {
            case 0u:
                return base | (1u + pick(9u)) << 6 | of(ops);
            case 1u:
            case 2u:
                return base | (1u + pick(9u)) << 6 | (pick(4u) << 2 | pick(4u)); // vaddbc vsubbc vmaddbc vmsubbc
            case 3u:
                return base | (1u + pick(9u)) << 6 | (0x18u | pick(4u)); // vmulbc
            case 4u:
                return base | 6u << 6 | 0x3Cu | pick(4u); // vmulabc
            default:
                return 0x12u << 26 | (pick(2u) == 0u ? 5u : 1u) << 21 | free() << 16 | (1u + pick(9u)) << 11; // qmtc2, qmfc2
            }
        }

        uint32_t any()
        {
            const uint32_t k = pick(20u);
            return k < 8u ? alu() : k < 14u ? memory() : k < 18u ? floating() : vector();
        }

        void straight(uint32_t low, uint32_t high)
        {
            for (uint32_t n = low + pick(high - low + 1u); n != 0u; --n)
                emit(any());
        }

        // A branch over `skip` words that starts at the current place; the caller writes the delay slot and the rest.
        uint32_t condition()
        {
            static constexpr uint32_t plain[] = {4u, 5u, 6u, 7u};
            const bool likely = pick(3u) == 0u;
            if (pick(4u) == 0u)
                return 0x11u << 26 | 8u << 21 | (pick(2u) | (likely ? 2u : 0u)) << 16; // bc1f, bc1t
            if (pick(4u) == 0u)
                return 1u << 26 | source() << 21 | (pick(2u) | (likely ? 2u : 0u)) << 16; // bltz, bgez
            const uint32_t op = of(plain) + (likely ? 0x10u : 0u);
            return op << 26 | free() << 21 | ((op & 7u) < 6u ? source() : 0u) << 16;
        }

        void body(uint32_t depth)
        {
            for (uint32_t n = 2u + pick(3u); n != 0u; --n)
            {
                straight(1u, 6u);
                switch (pick(depth == 0u ? 6u : 3u))
                {
                case 0u:
                case 1u: // if, sometimes with an else
                {
                    const size_t branch = m_code.size();
                    emit(condition());
                    emit(any());
                    straight(1u, 5u);
                    if (pick(3u) == 0u)
                    {
                        const size_t over = m_code.size();
                        emit(0x10000000u);
                        emit(any());
                        m_code[branch] |= static_cast<uint32_t>(m_code.size() - branch - 1u) & 0xFFFFu;
                        straight(1u, 4u);
                        m_code[over] |= static_cast<uint32_t>(m_code.size() - over - 1u) & 0xFFFFu;
                    }
                    else
                        m_code[branch] |= static_cast<uint32_t>(m_code.size() - branch - 1u) & 0xFFFFu;
                    break;
                }
                case 2u: // the odd places
                {
                    static constexpr uint32_t loads[] = {0x23u, 0x37u, 0x1Eu, 0x31u, 0x36u}, stores[] = {0x2Bu, 0x3Fu, 0x1Fu, 0x39u, 0x3Eu};
                    const bool scratchpad = pick(2u) == 0u;
                    emit(i(0x0Fu, 0u, 9u, scratchpad ? 0x7000u : 0x01FFu));
                    emit(i(0x0Du, 9u, 9u, scratchpad ? 0x0100u : 0xFFF0u));
                    const uint32_t s = pick(5u), l = pick(5u);
                    emit(i(stores[s], 9u, s == 4u ? 1u + pick(9u) : s == 3u ? pick(10u) : source(), 0u));
                    emit(i(loads[l], 9u, l == 4u ? 1u + pick(9u) : l == 3u ? pick(10u) : free(), 0u));
                    break;
                }
                case 3u: // a loop
                    if (m_saved)
                    {
                        const uint32_t counter = 16u + pick(2u);
                        emit(i(9u, 0u, counter, 1u + pick(12u)));
                        const size_t top = m_code.size();
                        straight(1u, 5u);
                        if (pick(2u) == 0u)
                            body(1u);
                        emit(i(9u, counter, counter, 0u - 1u));
                        const size_t branch = m_code.size();
                        emit((pick(2u) == 0u ? 5u : 0x15u) << 26 | counter << 21 | (static_cast<uint32_t>(top - branch - 1u) & 0xFFFFu));
                        emit(any());
                    }
                    break;
                default: // a call
                    if (!m_leaf)
                    {
                        emit(3u << 26 | callee() >> 2);
                        emit(any());
                    }
                    break;
                }
            }
        }
    };
}

int main(int argc, char **argv)
{
    if (argc != 4)
        return 2;
    const uint32_t seed = static_cast<uint32_t>(std::strtoul(argv[1], nullptr, 10)), count = static_cast<uint32_t>(std::strtoul(argv[2], nullptr, 10));
    const std::filesystem::path out(argv[3]);
    std::filesystem::create_directories(out);
    for (const auto &entry : std::filesystem::directory_iterator(out)) // the tool reads everything there is: nothing of another run
    {
        if (entry.path().extension() == ".cpp")
            std::filesystem::remove(entry.path());
    }
    std::string list, declarations, table, unity;
    std::unordered_map<uint32_t, std::string> names;

    struct Piece
    {
        uint32_t start;
        std::vector<uint32_t> words;
    };
    // The recompiler does not know that a function begins where nothing but a pointer says so. It has then a function for each
    // of its blocks, called entry_*. The last quarter is written that way, one right after the other, and not in the list: the
    // tool has to find where they begin and to put them together.
    std::vector<Piece> pieces;
    std::vector<uint32_t> starts;
    uint32_t next = 0u;
    for (uint32_t n = 0u; n < count; ++n)
    {
        const bool cut = n >= count - count / 4u;
        const uint32_t start = cut ? next : kFirstAddress + n * kFunctionBytes;
        std::vector<uint32_t> words = Writer(seed, n, start, starts).write();
        while (words.size() % 4u != 0u)
            words.push_back(0u); // functions begin at multiples of 16
        next = start + static_cast<uint32_t>(words.size()) * 4u;
        starts.push_back(start);
        char name[64];
        std::snprintf(name, sizeof(name), "%s_%08x_0x%x", cut ? "entry" : "FUN", start, start);
        names[start] = name;
        if (!cut)
        {
            char line[16];
            std::snprintf(line, sizeof(line), "%06x\n", start);
            list += line;
            pieces.push_back({start, words});
            continue;
        }
        std::set<size_t> leaders{0u};
        for (size_t k = 0u; k < words.size(); ++k)
        {
            const uint32_t word = words[k], op = word >> 26;
            const bool branch = op == 1u || (op >= 4u && op <= 7u) || (op >= 0x14u && op <= 0x17u) || (op == 0x11u && (word >> 21 & 31u) == 8u);
            if (branch)
                leaders.insert(k + 1u + static_cast<size_t>(static_cast<int16_t>(word & 0xFFFFu)));
            if (branch || op == 2u || op == 3u || word == 0x03E00008u)
                leaders.insert(k + 2u);
        }
        leaders.insert(words.size());
        for (auto at = leaders.begin(); std::next(at) != leaders.end() && *at < words.size(); ++at)
        {
            const uint32_t address = start + static_cast<uint32_t>(*at) * 4u;
            std::snprintf(name, sizeof(name), "entry_%08x_0x%x", address, address);
            names[address] = name;
            pieces.push_back({address, std::vector<uint32_t>(words.begin() + static_cast<std::ptrdiff_t>(*at), words.begin() + static_cast<std::ptrdiff_t>(*std::next(at)))});
        }
    }
    for (const Piece &piece : pieces)
    {
        Function function{};
        function.start = piece.start;
        function.end = piece.start + static_cast<uint32_t>(piece.words.size()) * 4u;
        function.name = names[piece.start];
        function.isRecompiled = true;
        R5900Decoder decoder;
        std::vector<Instruction> instructions;
        for (size_t k = 0u; k < piece.words.size(); ++k)
            instructions.push_back(decoder.decodeInstruction(function.start + static_cast<uint32_t>(k) * 4u, piece.words[k]));
        CodeGenerator generator({}, {});
        generator.setRenamedFunctions(names);
        const std::string text = generator.generateFunction(function, instructions, true);
        std::ofstream(out / (function.name + ".cpp"), std::ios::binary) << text;
        declarations += "void " + function.name + "(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);\n";
        unity += "#include \"" + function.name + ".cpp\"\n";
        char line[160];
        std::snprintf(line, sizeof(line), "    {0x%Xu, ", function.start);
        table += line + function.name + "},\n";
        const std::regex entry("case 0x([0-9a-f]+)u: goto label_");
        for (std::sregex_iterator it(text.begin(), text.end(), entry), end; it != end; ++it)
        {
            if (names.count(static_cast<uint32_t>(std::stoul((*it)[1].str(), nullptr, 16))) == 0u)
                table += "    {0x" + (*it)[1].str() + "u, " + function.name + "},\n";
        }
    }
    std::ofstream(out / "functions.txt", std::ios::binary) << list;
    std::ofstream(out / "ps2_recompiled_functions.h", std::ios::binary) << "#pragma once\n#include \"ps2_runtime.h\"\n" << declarations;
    std::ofstream(out / "ps2_recompiled_stubs.h", std::ios::binary) << "#pragma once\n";
    std::ofstream(out / "ee_twin_originals.cpp", std::ios::binary)
        << unity << "\nstruct EeTwinEntry\n{\n    uint32_t address;\n    PS2Runtime::RecompiledFunction function;\n};\nextern const EeTwinEntry eeTwinEntries[] = {\n"
        << table << "};\nextern const uint32_t eeTwinEntryCount = static_cast<uint32_t>(std::size(eeTwinEntries));\n";
    return 0;
}
