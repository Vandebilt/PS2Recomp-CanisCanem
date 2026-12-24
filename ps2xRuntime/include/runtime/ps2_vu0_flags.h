#ifndef PS2_VU0_FLAGS_H
#define PS2_VU0_FLAGS_H

#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"

// VU0 in macro mode: additions, subtractions and products that also leave their MAC and status flags in the context, for the
// functions that read them (CFC2 of $vi16 or $vi17). `dest` is the DEST field of the instruction, x in bit 3; the lanes that
// are not in it clear their flags.
//   MAC:    O xyzw | U xyzw | S xyzw | Z xyzw, x in the highest bit of each group
//   status: Z S U O, the divide flags, and the sticky copy of all of them six bits up
// `r` is the host result before exponent 0 is flushed, `lost` the lanes where a product vanished altogether.
inline void ps2_vu0_set_flags(R5900Context *ctx, uint32_t dest, __m128 r, uint32_t lost)
{
    const __m128i bits = _mm_castps_si128(r), exponentMask = _mm_set1_epi32(0x7F800000), exponent = _mm_and_si128(bits, exponentMask);
    const auto lanes = [](__m128i mask) // lane x is bit 0 of the movemask and bit 3 of the flags
    {
        const uint32_t m = static_cast<uint32_t>(_mm_movemask_ps(_mm_castsi128_ps(mask)));
        return (m & 1u) << 3 | (m & 2u) << 1 | (m & 4u) >> 1 | (m & 8u) >> 3;
    };
    const uint32_t sign = lanes(bits), small = lanes(_mm_cmpeq_epi32(exponent, _mm_setzero_si128())), large = lanes(_mm_cmpeq_epi32(exponent, exponentMask));
    const uint32_t zero = lanes(_mm_cmpeq_epi32(_mm_slli_epi32(bits, 1), _mm_setzero_si128()));
    const uint32_t under = (small & ~zero) | lost;
    const uint32_t mac = (large & dest) << 12 | (under & dest) << 8 | (sign & dest) << 4 | (small & dest);
    const uint32_t now = ((mac & 0x000Fu) != 0u ? 1u : 0u) | ((mac & 0x00F0u) != 0u ? 2u : 0u) | ((mac & 0x0F00u) != 0u ? 4u : 0u) | ((mac & 0xF000u) != 0u ? 8u : 0u);
    ctx->vu0_mac_flags = mac;
    ctx->vu0_status = static_cast<uint16_t>((ctx->vu0_status & 0xFF0u) | now | now << 6);
}

inline __m128 ps2_vadd_flags(R5900Context *ctx, uint32_t dest, __m128 a, __m128 b)
{
    ps2_vu0_set_flags(ctx, dest, _mm_add_ps(a, b), 0u);
    return ps2_vadd(a, b);
}

inline __m128 ps2_vsub_flags(R5900Context *ctx, uint32_t dest, __m128 a, __m128 b)
{
    ps2_vu0_set_flags(ctx, dest, _mm_sub_ps(a, b), 0u);
    return ps2_vsub(a, b);
}

inline __m128 ps2_vmul_flags(R5900Context *ctx, uint32_t dest, __m128 a, __m128 b)
{
    const __m128 r = _mm_mul_ps(a, b), zero = _mm_setzero_ps();
    const uint32_t m = static_cast<uint32_t>(_mm_movemask_ps(_mm_and_ps(_mm_cmpeq_ps(r, zero), _mm_and_ps(_mm_cmpneq_ps(a, zero), _mm_cmpneq_ps(b, zero)))));
    ps2_vu0_set_flags(ctx, dest, r, (m & 1u) << 3 | (m & 2u) << 1 | (m & 4u) >> 1 | (m & 8u) >> 3);
    return ps2_vmul(a, b);
}

#define PS2_VADD_FLAGS(ctx, dest, a, b) ps2_vadd_flags(ctx, dest, (__m128)(a), (__m128)(b))
#define PS2_VSUB_FLAGS(ctx, dest, a, b) ps2_vsub_flags(ctx, dest, (__m128)(a), (__m128)(b))
#define PS2_VMUL_FLAGS(ctx, dest, a, b) ps2_vmul_flags(ctx, dest, (__m128)(a), (__m128)(b))
// CTC2 only reaches the sticky half of the status register.
#define PS2_VU0_WRITE_STATUS(ctx, value) ((ctx)->vu0_status = static_cast<uint16_t>(((value) & 0xFC0u) | ((ctx)->vu0_status & 0x3Fu)))

#endif // PS2_VU0_FLAGS_H
