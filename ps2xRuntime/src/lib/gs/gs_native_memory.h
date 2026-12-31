#pragma once

#include "runtime/gs/ps2_gs_psmct16.h"
#include "runtime/gs/ps2_gs_psmct32.h"
#include "runtime/gs/ps2_gs_psmt4.h"
#include "runtime/gs/ps2_gs_psmt8.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <utility>
#include <vector>

#include <intrin.h>

namespace ps2gs
{
    // The GS's four megabytes, laid out as the console lays them, for the textures of a renderer that keeps its pictures elsewhere:
    // what a game uploads goes in here and comes out as plain RGBA.
    class NativeMemory
    {
    public:
        enum Format : uint32_t
        {
            kCt32 = 0x00u, kCt24 = 0x01u, kCt16 = 0x02u, kCt16s = 0x0Au, kT8 = 0x13u, kT4 = 0x14u, kT8h = 0x1Bu, kT4hl = 0x24u, kT4hh = 0x2Cu,
            kZ32 = 0x30u, kZ24 = 0x31u, kZ16 = 0x32u, kZ16s = 0x3Au
        };
        static constexpr uint32_t kBytes = 4u * 1024u * 1024u;

        // A picture in that memory.
        struct Place
        {
            uint32_t base = 0u, width = 0u, format = 0u, columns = 0u, rows = 0u;
        };

        // Of the texture that a TEX0 describes. Games say 1024 by 1024 of what is as large as the screen.
        static Place placeOf(uint64_t tex0)
        {
            Place place = {static_cast<uint32_t>(tex0) & 0x3FFFu, static_cast<uint32_t>(tex0 >> 14u) & 0x3Fu, static_cast<uint32_t>(tex0 >> 20u) & 0x3Fu,
                           1u << std::min(static_cast<uint32_t>(tex0 >> 26u) & 15u, 10u), 1u << std::min(static_cast<uint32_t>(tex0 >> 30u) & 15u, 10u)};
            if (entriesOf(place.format) == 0u && place.width != 0u && place.columns > place.width * 64u)
            {
                place.columns = place.width * 64u;
                place.rows = std::min(place.rows, 512u);
            }
            return place;
        }

        NativeMemory() : m_bytes(kBytes), m_written(kBytes / 256u, 1u)
        {
            for (uint32_t y = 0u; y < 32u; ++y)
                for (uint32_t x = 0u; x < 64u; ++x)
                    m_page32[y * 64u + x] = static_cast<uint16_t>(GSPSMCT32::addrPSMCT32(0u, 1u, x, y));
            for (uint32_t y = 0u; y < 64u; ++y)
                for (uint32_t x = 0u; x < 64u; ++x)
                {
                    m_page16[y * 64u + x] = static_cast<uint16_t>(GSPSMCT16::addrPSMCT16(0u, 1u, x, y));
                    m_page16s[y * 64u + x] = static_cast<uint16_t>(GSPSMCT16::addrPSMCT16S(0u, 1u, x, y));
                }
            for (uint32_t y = 0u; y < 64u; ++y)
                for (uint32_t x = 0u; x < 128u; ++x)
                    m_page8[y * 128u + x] = static_cast<uint16_t>(GSPSMT8::addrPSMT8(0u, 2u, x, y));
            for (uint32_t y = 0u; y < 128u; ++y)
                for (uint32_t x = 0u; x < 128u; ++x)
                    m_page4[y * 128u + x] = static_cast<uint16_t>(GSPSMT4::addrPSMT4(0u, 2u, x, y));
        }

        uint8_t *data() { return m_bytes.data(); }

        // Everything may have changed.
        void touchAll() { std::fill(m_written.begin(), m_written.end(), ++m_generation); }
        uint32_t generation() const { return m_generation; }

        // A transfer to the GS's memory, by what BITBLTBUF, TRXPOS and TRXREG say of it.
        void beginUpload(uint64_t buffer, uint64_t position, uint64_t size)
        {
            endUpload();
            m_to = {static_cast<uint32_t>(buffer >> 32u) & 0x3FFFu, static_cast<uint32_t>(buffer >> 48u) & 0x3Fu, static_cast<uint32_t>(buffer >> 56u) & 0x3Fu,
                    static_cast<uint32_t>(position >> 32u) & 0x7FFu, static_cast<uint32_t>(position >> 48u) & 0x7FFu,
                    static_cast<uint32_t>(size) & 0xFFFu, static_cast<uint32_t>(size >> 32u) & 0xFFFu};
            m_wanted = (static_cast<size_t>(m_to.columns) * m_to.rows * bitsOf(m_to.format) + 7u) / 8u;
        }

        void upload(const uint8_t *data, size_t bytes)
        {
            if (m_wanted == 0u)
                return;
            if (m_pending.empty() && bytes >= m_wanted)
            {
                store(data, m_to.rows);
                m_wanted = 0u;
                return;
            }
            m_pending.insert(m_pending.end(), data, data + std::min(bytes, m_wanted - m_pending.size()));
            if (m_pending.size() == m_wanted)
                endUpload();
        }

        // A whole picture of 32 bits per point.
        void put(const Place &place, const uint8_t *data)
        {
            endUpload();
            m_to = {place.base, place.width, kCt32, 0u, 0u, place.columns, place.rows};
            store(data, place.rows);
        }

        // A transfer the other way, back to the console: from where, and then the bytes as they are asked for.
        void beginDownload(uint64_t buffer, uint64_t position, uint64_t size)
        {
            m_from = {static_cast<uint32_t>(buffer) & 0x3FFFu, static_cast<uint32_t>(buffer >> 16u) & 0x3Fu, static_cast<uint32_t>(buffer >> 24u) & 0x3Fu,
                      static_cast<uint32_t>(position) & 0x7FFu, static_cast<uint32_t>(position >> 16u) & 0x7FFu,
                      static_cast<uint32_t>(size) & 0xFFFu, static_cast<uint32_t>(size >> 32u) & 0xFFFu};
            m_read = 0u;
        }

        void download(uint8_t *destination, size_t bytes)
        {
            std::memset(destination, 0, bytes);
            const uint32_t bits = bitsOf(m_from.format);
            const size_t points = static_cast<size_t>(m_from.columns) * m_from.rows;
            for (size_t at = 0u; at + bits <= bytes * 8u && m_read < points; at += bits, ++m_read)
            {
                const uint32_t value = read(m_from.format, m_from.base, m_from.width, (m_from.left + static_cast<uint32_t>(m_read % m_from.columns)) & 0x7FFu,
                                            (m_from.top + static_cast<uint32_t>(m_read / m_from.columns)) & 0x7FFu);
                if (bits == 4u)
                    destination[at >> 3u] |= static_cast<uint8_t>((value & 15u) << (at & 4u));
                else
                    std::memcpy(destination + (at >> 3u), &value, bits >> 3u);
            }
        }

        // What arrived of a transfer that is not going to be finished counts too.
        void endUpload()
        {
            if (!m_pending.empty() && m_to.columns != 0u)
                store(m_pending.data(), static_cast<uint32_t>(m_pending.size() * 8u / (static_cast<size_t>(m_to.columns) * bitsOf(m_to.format))));
            m_pending.clear();
            m_wanted = 0u;
        }

        // From one place of the GS's memory to another.
        void copy(uint64_t buffer, uint64_t position, uint64_t size)
        {
            endUpload();
            const uint32_t fromBase = static_cast<uint32_t>(buffer) & 0x3FFFu, fromWidth = static_cast<uint32_t>(buffer >> 16u) & 0x3Fu, fromFormat = static_cast<uint32_t>(buffer >> 24u) & 0x3Fu;
            const uint32_t toBase = static_cast<uint32_t>(buffer >> 32u) & 0x3FFFu, toWidth = static_cast<uint32_t>(buffer >> 48u) & 0x3Fu, toFormat = static_cast<uint32_t>(buffer >> 56u) & 0x3Fu;
            const uint32_t fromX = static_cast<uint32_t>(position) & 0x7FFu, fromY = static_cast<uint32_t>(position >> 16u) & 0x7FFu;
            const uint32_t toX = static_cast<uint32_t>(position >> 32u) & 0x7FFu, toY = static_cast<uint32_t>(position >> 48u) & 0x7FFu;
            const uint32_t columns = static_cast<uint32_t>(size) & 0xFFFu, rows = static_cast<uint32_t>(size >> 32u) & 0xFFFu;
            std::vector<uint32_t> values(static_cast<size_t>(columns) * rows);
            for (uint32_t y = 0u; y < rows; ++y)
                for (uint32_t x = 0u; x < columns; ++x)
                    values[y * columns + x] = read(fromFormat, fromBase, fromWidth, (fromX + x) & 0x7FFu, (fromY + y) & 0x7FFu);
            for (uint32_t y = 0u; y < rows; ++y)
                for (uint32_t x = 0u; x < columns; ++x)
                    write(toFormat, toBase, toWidth, (toX + x) & 0x7FFu, (toY + y) & 0x7FFu, values[y * columns + x]);
            mark(toFormat, toBase, toWidth, toX, toY, columns, rows);
        }

        uint32_t read(uint32_t format, uint32_t base, uint32_t width, uint32_t x, uint32_t y) const
        {
            const uint32_t at = address(format, base, width, x, y);
            uint32_t value = 0u;
            switch (format)
            {
            case kT4: return m_bytes[at >> 1u] >> ((at & 1u) * 4u) & 15u;
            case kT8: return m_bytes[at];
            case kCt16: case kCt16s: std::memcpy(&value, &m_bytes[at], 2u); return value;
            default: std::memcpy(&value, &m_bytes[at], 4u); break;
            }
            return format == kT8h ? value >> 24u : format == kT4hl ? value >> 24u & 15u : format == kT4hh ? value >> 28u : format == kCt24 ? value & 0xFFFFFFu : value;
        }

        void write(uint32_t format, uint32_t base, uint32_t width, uint32_t x, uint32_t y, uint32_t value)
        {
            const uint32_t at = address(format, base, width, x, y);
            uint32_t mask = 0xFFFFFFFFu;
            switch (format)
            {
            case kT4:
                m_bytes[at >> 1u] = static_cast<uint8_t>((m_bytes[at >> 1u] & (0xF0u >> ((at & 1u) * 4u))) | (value & 15u) << ((at & 1u) * 4u));
                return;
            case kT8: m_bytes[at] = static_cast<uint8_t>(value); return;
            case kCt16: case kCt16s: std::memcpy(&m_bytes[at], &value, 2u); return;
            case kCt24: mask = 0xFFFFFFu; break;
            case kT8h: mask = 0xFF000000u, value <<= 24u; break;
            case kT4hl: mask = 0x0F000000u, value <<= 24u; break;
            case kT4hh: mask = 0xF0000000u, value <<= 28u; break;
            default: break;
            }
            uint32_t old;
            std::memcpy(&old, &m_bytes[at], 4u);
            value = (old & ~mask) | (value & mask);
            std::memcpy(&m_bytes[at], &value, 4u);
        }

        // The palette goes into a memory of its own when TEX0 says so, and stays there whatever happens to where it came from.
        void loadPalette(uint64_t tex0, uint64_t texclut)
        {
            const uint32_t base = static_cast<uint32_t>(tex0 >> 37u) & 0x3FFFu, format = static_cast<uint32_t>(tex0 >> 51u) & 0xFu;
            const uint32_t how = static_cast<uint32_t>(tex0 >> 61u) & 7u;
            const auto differs = [&](uint32_t which) { return std::exchange(m_paletteFrom[which], base) != base; };
            if (how == 0u || how > 5u || (how == 4u && !differs(0u)) || (how == 5u && !differs(1u)))
                return;
            if (how == 2u || how == 3u)
                m_paletteFrom[how - 2u] = base;
            const uint32_t entries = entriesOf(static_cast<uint32_t>(tex0 >> 20u) & 0x3Fu), first = (static_cast<uint32_t>(tex0 >> 56u) & 31u) * 16u;
            const bool line = (tex0 >> 55u & 1u) != 0u;
            for (uint32_t i = 0u; i < entries; ++i)
            {
                const uint32_t x = line ? (static_cast<uint32_t>(texclut >> 6u) & 0x3Fu) * 16u + i : (i & 7u) | (i & 16u) >> 1u;
                const uint32_t y = line ? static_cast<uint32_t>(texclut >> 12u) & 0x3FFu : (i >> 5u) * 2u + (i >> 3u & 1u);
                const uint32_t value = read(format, base, line ? static_cast<uint32_t>(texclut) & 0x3Fu : 1u, x, y);
                if (format == kCt16 || format == kCt16s)
                    m_palette16[(first + i) & 511u] = static_cast<uint16_t>(value);
                else
                    m_palette32[(first + i) & 255u] = value;
            }
        }

        static uint32_t entriesOf(uint32_t format)
        {
            return format == kT8 || format == kT8h ? 256u : format == kT4 || format == kT4hl || format == kT4hh ? 16u : 0u;
        }

        // When the memory of a picture was last written.
        uint32_t newest(const Place &place) const
        {
            uint32_t found = 0u;
            blocks(place, [&](uint32_t block) { found = std::max(found, m_written[block]); });
            return found;
        }

        uint64_t paletteHash(uint64_t tex0) const
        {
            const uint32_t entries = entriesOf(static_cast<uint32_t>(tex0 >> 20u) & 0x3Fu), first = (static_cast<uint32_t>(tex0 >> 56u) & 31u) * 16u;
            const bool halves = (tex0 >> 51u & 2u) != 0u;
            uint64_t hash = entries | (tex0 >> 51u & 15u) << 32u;
            for (uint32_t i = 0u; i < entries; i += 4u)
            {
                uint64_t half[2] = {};
                if (halves)
                    std::memcpy(half, &m_palette16[(first + i) & 511u], 8u);
                else
                    std::memcpy(half, &m_palette32[(first + i) & 255u], 16u);
                hash = mix(half[0] ^ 0x9E3779B97F4A7C15ull ^ hash, half[1] ^ 0xD6E8FEB86659FD93ull);
            }
            return hash;
        }

        // Of what a texture holds, wherever it is.
        uint64_t hash(const Place &place, uint64_t texa) const
        {
            uint64_t hash = mix((static_cast<uint64_t>(place.format) << 48u | static_cast<uint64_t>(place.width) << 32u | place.columns << 16u | place.rows) ^ 0xA0761D6478BD642Full, texa ^ 0xE7037ED1A0B428DBull);
            blocks(place, [&](uint32_t block)
                   {
                       uint64_t words[32];
                       std::memcpy(words, &m_bytes[static_cast<size_t>(block) * 256u], 256u);
                       uint64_t other = hash ^ 0x8EBC6AF09C88C6E3ull;
                       for (uint32_t i = 0u; i < 32u; i += 4u)
                       {
                           hash = mix(words[i] ^ 0x9E3779B97F4A7C15ull ^ hash, words[i + 1u] ^ 0xD6E8FEB86659FD93ull);
                           other = mix(words[i + 2u] ^ 0xC2B2AE3D27D4EB4Full ^ other, words[i + 3u] ^ 0x165667B19E3779F9ull);
                       }
                       hash ^= other;
                   });
            return hash;
        }

        // As 8 bits per channel, red first. What the palette is like comes from TEX0.
        void decode(const Place &place, uint64_t tex0, uint64_t texa, std::vector<uint32_t> &texels) const
        {
            const auto [base, width, format, columns, rows] = place;
            const bool byPalette = entriesOf(format) != 0u;
            const std::array<uint32_t, 256> palette = paletteOf(tex0, texa);
            texels.resize(static_cast<size_t>(columns) * rows);
            for (uint32_t y = 0u; y < rows; ++y)
                for (uint32_t x = 0u; x < columns; ++x)
                {
                    const uint32_t value = read(format, base, width, x, y);
                    texels[static_cast<size_t>(y) * columns + x] = byPalette ? palette[value] : plain(value, format, texa);
                }
        }

        // Its colours, which are none when the format in TEX0 does not go through one.
        std::array<uint32_t, 256> paletteOf(uint64_t tex0, uint64_t texa) const
        {
            const uint32_t entries = entriesOf(static_cast<uint32_t>(tex0 >> 20u) & 0x3Fu), first = (static_cast<uint32_t>(tex0 >> 56u) & 31u) * 16u;
            const uint32_t colours = static_cast<uint32_t>(tex0 >> 51u) & 15u;
            std::array<uint32_t, 256> palette{};
            for (uint32_t i = 0u; i < entries; ++i)
                palette[i] = plain(colours == kCt16 || colours == kCt16s ? m_palette16[(first + i) & 511u] : m_palette32[(first + i) & 255u], colours, texa);
            return palette;
        }

    private:
        struct Upload
        {
            uint32_t base = 0u, width = 0u, format = 0u, left = 0u, top = 0u, columns = 0u, rows = 0u;
        };

        static uint32_t plain(uint32_t value, uint32_t format, uint64_t texa)
        {
            const uint32_t alphaOff = static_cast<uint32_t>(texa) & 0xFFu, alphaOn = static_cast<uint32_t>(texa >> 32u) & 0xFFu;
            const bool blackIsClear = (texa >> 15u & 1u) != 0u;
            if (format == kCt16 || format == kCt16s)
            {
                const uint32_t rgb = (value & 31u) << 3u | (value & 0x3E0u) << 6u | (value & 0x7C00u) << 9u;
                return rgb | ((value & 0x8000u) != 0u ? alphaOn : blackIsClear && rgb == 0u ? 0u : alphaOff) << 24u;
            }
            if (format == kCt24)
                return (value & 0xFFFFFFu) | (blackIsClear && (value & 0xFFFFFFu) == 0u ? 0u : alphaOff) << 24u;
            return value;
        }

        static uint64_t mix(uint64_t a, uint64_t b)
        {
            uint64_t high;
            const uint64_t low = _umul128(a, b, &high);
            return low ^ high;
        }

        static uint32_t bitsOf(uint32_t format)
        {
            switch (format)
            {
            case kCt24: case kZ24: return 24u;
            case kCt16: case kCt16s: case kZ16: case kZ16s: return 16u;
            case kT8: case kT8h: return 8u;
            case kT4: case kT4hl: case kT4hh: return 4u;
            default: return 32u;
            }
        }

        // In bytes, or in halves of them for PSMT4.
        uint32_t address(uint32_t format, uint32_t base, uint32_t width, uint32_t x, uint32_t y) const
        {
            switch (format)
            {
            case kT4: return (base * 512u + ((y >> 7u) * std::max(width >> 1u, 1u) + (x >> 7u)) * 16384u + m_page4[(y & 127u) * 128u + (x & 127u)]) & (kBytes * 2u - 1u);
            case kT8: return (base * 256u + ((y >> 6u) * std::max(width >> 1u, 1u) + (x >> 7u)) * 8192u + m_page8[(y & 63u) * 128u + (x & 127u)]) & (kBytes - 1u);
            case kCt16: return (base * 256u + ((y >> 6u) * std::max(width, 1u) + (x >> 6u)) * 8192u + m_page16[(y & 63u) * 64u + (x & 63u)]) & (kBytes - 1u);
            case kCt16s: return (base * 256u + ((y >> 6u) * std::max(width, 1u) + (x >> 6u)) * 8192u + m_page16s[(y & 63u) * 64u + (x & 63u)]) & (kBytes - 1u);
            default: return (base * 256u + ((y >> 5u) * std::max(width, 1u) + (x >> 6u)) * 8192u + m_page32[(y & 31u) * 64u + (x & 63u)]) & (kBytes - 1u);
            }
        }

        void store(const uint8_t *data, uint32_t rows)
        {
            const Upload &to = m_to;
            const uint32_t pages = std::max(to.width, 1u);
            if (to.format == kCt32 || to.format == kCt16)
            {
                // Nearly all of them.
                const bool whole = to.format == kCt32;
                const uint32_t high = whole ? 31u : 63u, shift = whole ? 5u : 6u;
                for (uint32_t y = 0u; y < rows; ++y)
                {
                    const uint32_t row = (to.top + y) & 0x7FFu, start = to.base * 256u + (row >> shift) * pages * 8192u;
                    const uint16_t *const line = (whole ? m_page32.data() : m_page16.data()) + (row & high) * 64u;
                    for (uint32_t x = 0u; x < to.columns; ++x)
                    {
                        const uint32_t column = (to.left + x) & 0x7FFu, at = (start + (column >> 6u) * 8192u + line[column & 63u]) & (kBytes - 1u);
                        if (whole)
                            std::memcpy(&m_bytes[at], data, 4u), data += 4u;
                        else
                            std::memcpy(&m_bytes[at], data, 2u), data += 2u;
                    }
                }
            }
            else
            {
                const uint32_t bits = bitsOf(to.format);
                size_t at = 0u; // in bits
                for (uint32_t y = 0u; y < rows; ++y)
                    for (uint32_t x = 0u; x < to.columns; ++x, at += bits)
                    {
                        uint32_t value = 0u;
                        if (bits == 4u)
                            value = data[at >> 3u] >> (at & 4u) & 15u;
                        else
                            std::memcpy(&value, data + (at >> 3u), bits >> 3u);
                        write(to.format, to.base, to.width, (to.left + x) & 0x7FFu, (to.top + y) & 0x7FFu, value);
                    }
            }
            mark(to.format, to.base, to.width, to.left, to.top, to.columns, rows);
        }

        static std::array<uint32_t, 2> blockOf(uint32_t format)
        {
            switch (format)
            {
            case kCt16: case kCt16s: return {16u, 8u};
            case kT8: return {16u, 16u};
            case kT4: return {32u, 16u};
            default: return {8u, 8u};
            }
        }

        template <typename Each>
        void blocks(const Place &place, const Each &each) const
        {
            const auto [base, width, format, columns, rows] = place;
            const std::array<uint32_t, 2> block = blockOf(format);
            const uint32_t shift = format == kT4 ? 9u : 8u;
            for (uint32_t y = 0u; y < rows; y += block[1])
                for (uint32_t x = 0u; x < columns; x += block[0])
                    each(address(format, base, width, x, y) >> shift);
        }

        void mark(uint32_t format, uint32_t base, uint32_t width, uint32_t left, uint32_t top, uint32_t columns, uint32_t rows)
        {
            ++m_generation;
            const std::array<uint32_t, 2> block = blockOf(format);
            const uint32_t shift = format == kT4 ? 9u : 8u;
            for (uint32_t y = top & ~(block[1] - 1u); y < top + rows; y += block[1])
                for (uint32_t x = left & ~(block[0] - 1u); x < left + columns; x += block[0])
                    m_written[address(format, base, width, x & 0x7FFu, y & 0x7FFu) >> shift] = m_generation;
        }

        std::vector<uint8_t> m_bytes;
        std::vector<uint32_t> m_written; // for every 256 bytes, the generation of the last thing written there
        uint32_t m_generation = 1u;
        std::array<uint16_t, 64u * 32u> m_page32{}; // where in a page is each of its points
        std::array<uint16_t, 64u * 64u> m_page16{}, m_page16s{};
        std::array<uint16_t, 128u * 64u> m_page8{};
        std::array<uint16_t, 128u * 128u> m_page4{};
        std::array<uint32_t, 256u + 16u> m_palette32{}; // a little more, for who reads four at once
        std::array<uint16_t, 512u + 16u> m_palette16{};
        std::array<uint32_t, 2> m_paletteFrom{~0u, ~0u}; // CBP0 and CBP1
        Upload m_to, m_from;
        size_t m_read = 0u; // points of the transfer from m_from
        std::vector<uint8_t> m_pending;
        size_t m_wanted = 0u;
    };
}
