#pragma once

// Bilinear texel blending of the CPU rasterizer. A header of its own so the tests can hold the vector paths
// against the scalar arithmetic they stand for.

#include "runtime/gs/ps2_gs_common.h"

#include <cmath>
#include <cstdint>

#if defined(__ARM_NEON)
#include <arm_neon.h>
#elif defined(__SSE2__) || defined(_M_X64) || defined(_M_AMD64) || (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
#include <emmintrin.h>
#define PS2X_GS_LERP_SSE2 1
#endif

namespace GSInternal
{
    inline uint8_t lerpChannel(uint8_t c00, uint8_t c10, uint8_t c01, uint8_t c11, float fx, float fy)
    {
        const float top = static_cast<float>(c00) + (static_cast<float>(c10) - static_cast<float>(c00)) * fx;
        const float bottom = static_cast<float>(c01) + (static_cast<float>(c11) - static_cast<float>(c01)) * fx;
        return clampU8(static_cast<int>(std::lround(top + (bottom - top) * fy)));
    }

    // lerpChannel for all four channels at once. Only for weights in [0, 1], where every intermediate stays
    // within the channels' range and the vector rounding gives what the scalar code computes: round half away
    // from zero (the SSE2 conversion alone rounds halves to even, which would turn a blend of 0 and 1 at weight
    // one half into 0).
    inline uint32_t lerpTexels(uint32_t c00, uint32_t c10, uint32_t c01, uint32_t c11, float fx, float fy)
    {
#if defined(__ARM_NEON)
        auto channels = [](uint32_t texel)
        {
            const uint8x8_t bytes = vreinterpret_u8_u32(vdup_n_u32(texel));
            return vcvtq_f32_u32(vmovl_u16(vget_low_u16(vmovl_u8(bytes))));
        };
        const float32x4_t f00 = channels(c00);
        const float32x4_t f10 = channels(c10);
        const float32x4_t f01 = channels(c01);
        const float32x4_t f11 = channels(c11);
        const float32x4_t top = vfmaq_n_f32(f00, vsubq_f32(f10, f00), fx);
        const float32x4_t bottom = vfmaq_n_f32(f01, vsubq_f32(f11, f01), fx);
        const uint32x4_t rounded = vreinterpretq_u32_s32(vcvtaq_s32_f32(vfmaq_n_f32(top, vsubq_f32(bottom, top), fy)));
        const uint8x8_t packed = vmovn_u16(vcombine_u16(vmovn_u32(rounded), vdup_n_u16(0)));
        return vget_lane_u32(vreinterpret_u32_u8(packed), 0);
#elif defined(PS2X_GS_LERP_SSE2)
        // The operations and their order are lerpChannel's, each rounded to a float, so the blend is bit for bit
        // the scalar one.
        const __m128i zero = _mm_setzero_si128();
        auto channels = [zero](uint32_t texel)
        {
            const __m128i bytes = _mm_cvtsi32_si128(static_cast<int>(texel));
            return _mm_cvtepi32_ps(_mm_unpacklo_epi16(_mm_unpacklo_epi8(bytes, zero), zero));
        };
        const __m128 f00 = channels(c00);
        const __m128 f10 = channels(c10);
        const __m128 f01 = channels(c01);
        const __m128 f11 = channels(c11);
        const __m128 wx = _mm_set1_ps(fx);
        const __m128 wy = _mm_set1_ps(fy);
        const __m128 top = _mm_add_ps(f00, _mm_mul_ps(_mm_sub_ps(f10, f00), wx));
        const __m128 bottom = _mm_add_ps(f01, _mm_mul_ps(_mm_sub_ps(f11, f01), wx));
        const __m128 value = _mm_add_ps(top, _mm_mul_ps(_mm_sub_ps(bottom, top), wy));
        // value >= 0: truncating floors it, the fraction is exact, and a fraction of one half or more rounds up.
        const __m128i whole = _mm_cvttps_epi32(value);
        const __m128 fraction = _mm_sub_ps(value, _mm_cvtepi32_ps(whole));
        const __m128i roundUp = _mm_castps_si128(_mm_cmpge_ps(fraction, _mm_set1_ps(0.5f))); // -1 where it does
        const __m128i rounded = _mm_sub_epi32(whole, roundUp);
        // The saturating packs clamp to 0..255 like clampU8.
        const __m128i words = _mm_packs_epi32(rounded, rounded);
        const __m128i bytes = _mm_packus_epi16(words, words);
        return static_cast<uint32_t>(_mm_cvtsi128_si32(bytes));
#else
        uint32_t out = 0u;
        for (uint32_t shift = 0; shift < 32u; shift += 8u)
            out |= static_cast<uint32_t>(lerpChannel(static_cast<uint8_t>(c00 >> shift), static_cast<uint8_t>(c10 >> shift),
                                                     static_cast<uint8_t>(c01 >> shift), static_cast<uint8_t>(c11 >> shift), fx, fy))
                   << shift;
        return out;
#endif
    }
} // namespace GSInternal
