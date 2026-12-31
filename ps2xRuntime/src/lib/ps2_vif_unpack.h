#ifndef PS2_VIF_UNPACK_H
#define PS2_VIF_UNPACK_H

#include "runtime/ps2_memory.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#if defined(USE_SSE2NEON)
#include "sse2neon.h"
#else
#include <immintrin.h>
#endif

// UNPACK of VIF1: vectors of one to four packed numbers become quadwords of VU1 data memory.
struct VifUnpack
{
    uint8_t *memory;       // the 16 KB of VU1 data memory
    const uint8_t *source; // `sourceVectors` packed vectors
    uint32_t sourceVectors, address, count; // the first quadword and how many are written
    uint32_t cl, wl;       // STCYCL
    uint32_t vn, vl;       // V(vn+1), and 32, 16, 8 or 5 bits
    bool masked, zeroExtend;
    uint32_t mask, mode;   // STMASK, STMOD
    uint32_t *row;         // STROW, which mode 2 changes
    const uint32_t *col;   // STCOL
};

// Everything, one number at a time. The reference for the one below.
inline void vifUnpackGeneric(const VifUnpack &u)
{
    const uint32_t vn = u.vn, vl = u.vl, cl = u.cl, wl = u.wl, vuAddr = u.address, writeVectorCount = u.count, sourceVectorCount = u.sourceVectors;
    const int components = static_cast<int>(vn) + 1;
    const bool maskEnable = u.masked, zeroExtend = u.zeroExtend;
    const int bits = vl == 0u ? 32 : vl == 1u ? 16 : vl == 2u ? 8 : vn == 3u ? 4 : 16;
    const uint32_t bytesPerVector = static_cast<uint32_t>(((vl == 3u && vn == 3u) ? 16 : components * bits) + 7) / 8u;
    const uint8_t *const srcBase = u.source;
    uint32_t srcIndex = 0u;
        for (uint32_t writeIndex = 0; writeIndex < writeVectorCount; ++writeIndex)
        {
            const uint32_t cyclePos = writeIndex % wl;
            const bool sourceAvailable = (cl >= wl) || (cyclePos < cl);

            uint32_t destVec = 0;
            if (cl >= wl)
            {
                destVec = (vuAddr + (writeIndex / wl) * cl + cyclePos) & 0x3FFu;
            }
            else
            {
                destVec = (vuAddr + writeIndex) & 0x3FFu;
            }

            uint32_t destOff = destVec * 16u;
            if (destOff + 16u > PS2_VU1_DATA_SIZE)
            {
                if (sourceAvailable && srcIndex < sourceVectorCount)
                    ++srcIndex;
                continue;
            }

            uint32_t lanes[4] = {0u, 0u, 0u, 0u};
            std::memcpy(lanes, u.memory + destOff, sizeof(lanes));
            uint32_t decompressed[4] = {lanes[0], lanes[1], lanes[2], lanes[3]};
            bool decoded = false;

            const uint8_t *srcVec = nullptr;
            if (sourceAvailable && srcIndex < sourceVectorCount)
            {
                srcVec = srcBase + srcIndex * bytesPerVector;
                ++srcIndex;
                decoded = true;
            }

            auto extend16 = [&](uint16_t raw) -> uint32_t
            {
                if (zeroExtend)
                    return static_cast<uint32_t>(raw);
                return static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(raw)));
            };

            auto extend8 = [&](uint8_t raw) -> uint32_t
            {
                if (zeroExtend)
                    return static_cast<uint32_t>(raw);
                return static_cast<uint32_t>(static_cast<int32_t>(static_cast<int8_t>(raw)));
            };

            bool handledFormat = true;
            if (!decoded)
            {
                handledFormat = false;
            }
            else if (vl == 0u)
            {
                if (components == 1)
                {
                    uint32_t scalar = 0;
                    std::memcpy(&scalar, srcVec, sizeof(scalar));
                    decompressed[0] = scalar;
                    decompressed[1] = scalar;
                    decompressed[2] = scalar;
                    decompressed[3] = scalar;
                }
                else
                {
                    const uint32_t limit = (components > 4) ? 4u : static_cast<uint32_t>(components);
                    for (uint32_t c = 0; c < limit; ++c)
                    {
                        uint32_t scalar = 0;
                        std::memcpy(&scalar, srcVec + c * 4u, sizeof(scalar));
                        decompressed[c] = scalar;
                    }
                }
            }
            else if (vl == 1u)
            {
                if (components == 1)
                {
                    uint16_t raw = 0;
                    std::memcpy(&raw, srcVec, sizeof(raw));
                    const uint32_t scalar = extend16(raw);
                    decompressed[0] = scalar;
                    decompressed[1] = scalar;
                    decompressed[2] = scalar;
                    decompressed[3] = scalar;
                }
                else
                {
                    const uint32_t limit = (components > 4) ? 4u : static_cast<uint32_t>(components);
                    for (uint32_t c = 0; c < limit; ++c)
                    {
                        uint16_t raw = 0;
                        std::memcpy(&raw, srcVec + c * 2u, sizeof(raw));
                        decompressed[c] = extend16(raw);
                    }
                }
            }
            else if (vl == 2u)
            {
                if (components == 1)
                {
                    const uint32_t scalar = extend8(srcVec[0]);
                    decompressed[0] = scalar;
                    decompressed[1] = scalar;
                    decompressed[2] = scalar;
                    decompressed[3] = scalar;
                }
                else
                {
                    const uint32_t limit = (components > 4) ? 4u : static_cast<uint32_t>(components);
                    for (uint32_t c = 0; c < limit; ++c)
                    {
                        decompressed[c] = extend8(srcVec[c]);
                    }
                }
            }
            else if (vl == 3u && vn == 3u)
            {
                // V4-5: RGBA5551 in a single 16-bit value. The VIF widens it to 8-bit channels:
                // colour channels are shifted left by 3 and the alpha bit by 7 (0x80 when set).
                uint16_t packed = 0;
                std::memcpy(&packed, srcVec, sizeof(packed));
                decompressed[0] = (packed & 0x1Fu) << 3;
                decompressed[1] = ((packed >> 5) & 0x1Fu) << 3;
                decompressed[2] = ((packed >> 10) & 0x1Fu) << 3;
                decompressed[3] = ((packed >> 15) & 0x01u) << 7;
            }
            else
            {
                handledFormat = false;
            }

            // Of two numbers the console writes x y x y, and there are microprograms that count on it.
            if (decoded && handledFormat && components == 2)
            {
                decompressed[2] = decompressed[0];
                decompressed[3] = decompressed[1];
            }

            // Unknown compressed format fallback: preserve legacy raw-copy behavior.
            if (!handledFormat && decoded && !maskEnable && (u.mode == 0u || u.mode == 3u))
            {
                uint32_t copyBytes = (bytesPerVector < 16u) ? bytesPerVector : 16u;
                std::memcpy(u.memory + destOff, srcVec, copyBytes);
                continue;
            }

            const bool canAdd = (vl != 3u || vn != 3u);
            const uint32_t mode = u.mode & 3u;
            const uint32_t colIdx = (cyclePos > 3u) ? 3u : cyclePos;
            const uint32_t maskCycle = (cyclePos > 3u) ? 3u : cyclePos;

            for (uint32_t field = 0u; field < 4u; ++field)
            {
                uint32_t maskSpec = 0u;
                if (maskEnable)
                {
                    const uint32_t shift = ((maskCycle * 4u) + field) * 2u;
                    maskSpec = (u.mask >> shift) & 0x3u;
                }

                // In fill-write cycles with suspended source reads, treat raw-data selections as row-fill.
                if (!decoded && maskSpec == 0u)
                    maskSpec = 1u;

                uint32_t writeVal = lanes[field];
                if (maskSpec == 0u)
                {
                    if (handledFormat)
                    {
                        writeVal = decompressed[field];
                        if (canAdd && (mode == 1u || mode == 2u))
                        {
                            writeVal = writeVal + u.row[field];
                            if (mode == 2u)
                                u.row[field] = writeVal;
                        }
                    }
                }
                else if (maskSpec == 1u)
                {
                    writeVal = u.row[field];
                }
                else if (maskSpec == 2u)
                {
                    writeVal = u.col[colIdx];
                }
                else
                {
                    continue; // write-protect
                }

                lanes[field] = writeVal;
            }

            std::memcpy(u.memory + destOff, lanes, sizeof(lanes));
        }
}

namespace vif_unpack
{
    template <uint32_t Vn, uint32_t Vl, bool Zero>
    inline __m128i decode(const uint8_t *from, [[maybe_unused]] __m128i old)
    {
        const auto word = [from](size_t offset, size_t bytes)
        {
            uint32_t v = 0u;
            std::memcpy(&v, from + offset, bytes);
            return v;
        };
        if constexpr (Vl == 0u)
        {
            if constexpr (Vn == 0u)
                return _mm_set1_epi32(static_cast<int>(word(0u, 4u)));
            else if constexpr (Vn == 1u) // x y x y
                return _mm_shuffle_epi32(_mm_loadl_epi64(reinterpret_cast<const __m128i *>(from)), 0x44);
            else if constexpr (Vn == 2u)
                return _mm_insert_epi32(_mm_castpd_si128(_mm_move_sd(_mm_castsi128_pd(old), _mm_castsi128_pd(_mm_loadl_epi64(reinterpret_cast<const __m128i *>(from))))),
                                        static_cast<int>(word(8u, 4u)), 2);
            else
                return _mm_loadu_si128(reinterpret_cast<const __m128i *>(from));
        }
        else if constexpr (Vl == 3u) // V4-5: RGBA5551 widened to eight bits per channel
        {
            const uint32_t c = word(0u, 2u);
            return _mm_setr_epi32(static_cast<int>((c & 0x1Fu) << 3), static_cast<int>((c >> 5 & 0x1Fu) << 3), static_cast<int>((c >> 10 & 0x1Fu) << 3), static_cast<int>((c >> 15 & 1u) << 7));
        }
        else
        {
            constexpr size_t kBytes = (Vn + 1u) * (Vl == 1u ? 2u : 1u);
            __m128i packed;
            if constexpr (kBytes == 8u)
                packed = _mm_loadl_epi64(reinterpret_cast<const __m128i *>(from));
            else if constexpr (kBytes == 6u)
                packed = _mm_insert_epi16(_mm_cvtsi32_si128(static_cast<int>(word(0u, 4u))), static_cast<int>(word(4u, 2u)), 2);
            else
                packed = _mm_cvtsi32_si128(static_cast<int>(word(0u, kBytes)));
            __m128i wide;
            if constexpr (Vl == 1u)
                wide = Zero ? _mm_cvtepu16_epi32(packed) : _mm_cvtepi16_epi32(packed);
            else
                wide = Zero ? _mm_cvtepu8_epi32(packed) : _mm_cvtepi8_epi32(packed);
            if constexpr (Vn == 0u)
                return _mm_shuffle_epi32(wide, 0);
            else if constexpr (Vn == 1u)
                return _mm_shuffle_epi32(wide, 0x44);
            else if constexpr (Vn == 2u)
                return _mm_blend_epi16(wide, old, 0xC0);
            else
                return wide;
        }
    }

    template <uint32_t Vn, uint32_t Vl, bool Zero>
    inline void run(const VifUnpack &u)
    {
        constexpr size_t kBytes = Vl == 3u ? 2u : (Vn + 1u) * (Vl == 0u ? 4u : Vl == 1u ? 2u : 1u);
        const bool add = Vl != 3u && (u.mode == 1u || u.mode == 2u), accumulate = add && u.mode == 2u;
        __m128i row = _mm_loadu_si128(reinterpret_cast<const __m128i *>(u.row));
        const uint8_t *from = u.source;
        const auto place = [&](uint32_t quadword) { return reinterpret_cast<__m128i *>(u.memory + (quadword & 0x3FFu) * 16u); };
        if (!u.masked && !add)
        {
            for (uint32_t written = 0u, block = u.address; written < u.count; block += u.cl)
                for (uint32_t i = 0u; i < u.wl && written < u.count; ++i, ++written, from += kBytes)
                {
                    __m128i *const to = place(block + i);
                    _mm_storeu_si128(to, decode<Vn, Vl, Zero>(from, _mm_loadu_si128(to)));
                }
            return;
        }
        // What each lane takes in each of the four steps of the mask: the data, the row, the column or what was there.
        __m128i data[4], fromRow[4], column[4], keep[4];
        for (uint32_t step = 0u; step < 4u; ++step)
        {
            alignas(16) uint32_t d[4], r[4], c[4], k[4];
            for (uint32_t lane = 0u; lane < 4u; ++lane)
            {
                const uint32_t what = u.masked ? u.mask >> ((step * 4u + lane) * 2u) & 3u : 0u;
                d[lane] = what == 0u ? ~0u : 0u;
                r[lane] = what == 1u ? ~0u : 0u;
                c[lane] = what == 2u ? u.col[step] : 0u;
                k[lane] = what == 3u ? ~0u : 0u;
            }
            data[step] = _mm_load_si128(reinterpret_cast<const __m128i *>(d));
            fromRow[step] = _mm_load_si128(reinterpret_cast<const __m128i *>(r));
            column[step] = _mm_load_si128(reinterpret_cast<const __m128i *>(c));
            keep[step] = _mm_load_si128(reinterpret_cast<const __m128i *>(k));
        }
        for (uint32_t written = 0u, block = u.address; written < u.count; block += u.cl)
            for (uint32_t i = 0u; i < u.wl && written < u.count; ++i, ++written, from += kBytes)
            {
                const uint32_t step = std::min(i, 3u);
                __m128i *const to = place(block + i);
                const __m128i old = _mm_loadu_si128(to);
                __m128i value = decode<Vn, Vl, Zero>(from, old);
                if (add)
                    value = _mm_add_epi32(value, row);
                if (accumulate)
                    row = _mm_blendv_epi8(row, value, data[step]);
                const __m128i kept = _mm_or_si128(_mm_and_si128(old, keep[step]), _mm_and_si128(row, fromRow[step]));
                _mm_storeu_si128(to, _mm_or_si128(_mm_or_si128(_mm_and_si128(value, data[step]), column[step]), kept));
            }
        if (accumulate)
            _mm_storeu_si128(reinterpret_cast<__m128i *>(u.row), row);
    }
}

// The same for all the formats, a vector at a time. False, with nothing done, for what games hardly use: more writes than
// data (CL < WL) and formats that do not exist.
inline bool vifUnpackFast(const VifUnpack &u)
{
    if (u.cl < u.wl || (u.vl == 3u && u.vn != 3u) || u.count > u.sourceVectors)
        return false;
    using namespace vif_unpack;
    using Run = void (*)(const VifUnpack &);
    static constexpr Run kRuns[2][4][4] = {
        {{run<0, 0, false>, run<1, 0, false>, run<2, 0, false>, run<3, 0, false>},
         {run<0, 1, false>, run<1, 1, false>, run<2, 1, false>, run<3, 1, false>},
         {run<0, 2, false>, run<1, 2, false>, run<2, 2, false>, run<3, 2, false>},
         {nullptr, nullptr, nullptr, run<3, 3, false>}},
        {{run<0, 0, true>, run<1, 0, true>, run<2, 0, true>, run<3, 0, true>},
         {run<0, 1, true>, run<1, 1, true>, run<2, 1, true>, run<3, 1, true>},
         {run<0, 2, true>, run<1, 2, true>, run<2, 2, true>, run<3, 2, true>},
         {nullptr, nullptr, nullptr, run<3, 3, true>}}};
    kRuns[u.zeroExtend ? 1 : 0][u.vl][u.vn](u);
    return true;
}

#endif // PS2_VIF_UNPACK_H
