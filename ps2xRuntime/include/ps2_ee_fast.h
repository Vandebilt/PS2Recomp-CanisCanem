#ifndef PS2_EE_FAST_H
#define PS2_EE_FAST_H

// What the fast twins of recompiled functions (tools/eefast.py) are made of. They compute what the macros of
// ps2_runtime_macros.h compute; the difference is where things live: registers in local variables, everything uncommon out of
// line.

#include "ps2_runtime_macros.h"
#include "ps2_runtime.h"
#include "runtime/ee_fast_registry.h"
#include "runtime/ps2_vu0_flags.h"

#define EE_COLD PS2_NOINLINE
#define EE_INLINE static PS2_FORCEINLINE

// ---- registers in the context
EE_INLINE uint64_t eeLoad64(const R5900Context *ctx, int reg, int offset)
{
    uint64_t v;
    std::memcpy(&v, reinterpret_cast<const char *>(&ctx->r[reg]) + offset, sizeof(v));
    return v;
}
EE_INLINE void eeStore64(R5900Context *ctx, int reg, int offset, uint64_t v)
{
    std::memcpy(reinterpret_cast<char *>(&ctx->r[reg]) + offset, &v, sizeof(v));
}
EE_INLINE uint32_t eeLow32(const __m128i &r)
{
    uint32_t v;
    std::memcpy(&v, &r, sizeof(v));
    return v;
}
#define EE_SEXT(v) static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(v)))
#define EE_ZEXT(v) static_cast<uint64_t>(static_cast<uint32_t>(v))
#define EE_VEC(lower, upper) _mm_set_epi64x(static_cast<long long>(upper), static_cast<long long>(lower))
#define EE_LOWER(v) static_cast<uint64_t>(_mm_cvtsi128_si64(v))
#define EE_UPPER(v) static_cast<uint64_t>(_mm_extract_epi64(v, 1))
#define EE_FLOAT(bits) std::bit_cast<float>(static_cast<uint32_t>(bits))
#define EE_BITS(f) std::bit_cast<uint32_t>(static_cast<float>(f))

// ---- memory: one comparison finds both what is not RDRAM and what would run over its end
template <typename T>
EE_COLD T eeReadSlow(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t address)
{
    if constexpr (sizeof(T) == 1u)
        return READ8(address);
    else if constexpr (sizeof(T) == 2u)
        return READ16(address);
    else if constexpr (sizeof(T) == 4u)
        return READ32(address);
    else if constexpr (sizeof(T) == 8u)
        return READ64(address);
    else
        return READ128(address);
}
template <typename T>
EE_COLD void eeWriteSlow(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t address, T value)
{
    if constexpr (sizeof(T) == 1u)
        WRITE8(address, value);
    else if constexpr (sizeof(T) == 2u)
        WRITE16(address, value);
    else if constexpr (sizeof(T) == 4u)
        WRITE32(address, value);
    else if constexpr (sizeof(T) == 8u)
        WRITE64(address, value);
    else
        WRITE128(address, value);
}
EE_COLD inline void eeWritePairSlow(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t address, uint64_t lower, uint64_t upper)
{
    WRITE128(address, EE_VEC(lower, upper));
}
template <typename T>
EE_INLINE T eeRead(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t address)
{
    const uint32_t offset = address & 0x5FFFFFFFu;
    if (offset <= PS2_RAM_SIZE - sizeof(T)) [[likely]]
    {
        T v;
        std::memcpy(&v, rdram + offset, sizeof(v));
        return v;
    }
    return eeReadSlow<T>(rdram, ctx, runtime, address);
}
template <typename T>
EE_INLINE void eeWrite(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t address, T value)
{
    const uint32_t offset = address & 0x5FFFFFFFu;
    if (offset <= PS2_RAM_SIZE - sizeof(T)) [[likely]]
        std::memcpy(rdram + offset, &value, sizeof(value));
    else
        eeWriteSlow<T>(rdram, ctx, runtime, address, value);
}
EE_INLINE void eeReadPair(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t address, uint64_t &lower, uint64_t &upper)
{
    const uint32_t offset = address & 0x5FFFFFFFu;
    if (offset <= PS2_RAM_SIZE - 16u) [[likely]]
    {
        uint64_t a, b;
        std::memcpy(&a, rdram + offset, 8u);
        std::memcpy(&b, rdram + offset + 8u, 8u);
        lower = a;
        upper = b;
        return;
    }
    const __m128i v = eeReadSlow<__m128i>(rdram, ctx, runtime, address);
    lower = EE_LOWER(v);
    upper = EE_UPPER(v);
}
EE_INLINE void eeWritePair(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t address, uint64_t lower, uint64_t upper)
{
    const uint32_t offset = address & 0x5FFFFFFFu;
    if (offset <= PS2_RAM_SIZE - 16u) [[likely]]
    {
        std::memcpy(rdram + offset, &lower, 8u);
        std::memcpy(rdram + offset + 8u, &upper, 8u);
    }
    else
        eeWritePairSlow(rdram, ctx, runtime, address, lower, upper);
}
#define EE_R8(a) eeRead<uint8_t>(rdram, ctx, runtime, a)
#define EE_R16(a) eeRead<uint16_t>(rdram, ctx, runtime, a)
#define EE_R32(a) eeRead<uint32_t>(rdram, ctx, runtime, a)
#define EE_R64(a) eeRead<uint64_t>(rdram, ctx, runtime, a)
#define EE_LQV(a) _mm_castsi128_ps(eeRead<__m128i>(rdram, ctx, runtime, a))
#define EE_LQ(lower, upper, a) eeReadPair(rdram, ctx, runtime, a, lower, upper)
#define EE_W8(a, v) eeWrite<uint8_t>(rdram, ctx, runtime, a, static_cast<uint8_t>(v))
#define EE_W16(a, v) eeWrite<uint16_t>(rdram, ctx, runtime, a, static_cast<uint16_t>(v))
#define EE_W32(a, v) eeWrite<uint32_t>(rdram, ctx, runtime, a, static_cast<uint32_t>(v))
#define EE_W64(a, v) eeWrite<uint64_t>(rdram, ctx, runtime, a, v)
#define EE_SQV(a, v) eeWrite<__m128i>(rdram, ctx, runtime, a, _mm_castps_si128(v))
#define EE_SQ(a, lower, upper) eeWritePair(rdram, ctx, runtime, a, lower, upper)

// Addresses known to be inside RDRAM: the frame, checked once per function, and what $gp points to.
template <typename T>
EE_INLINE T eeAt(const uint8_t *p)
{
    T v;
    std::memcpy(&v, p, sizeof(v));
    return v;
}
template <typename T>
EE_INLINE void eePut(uint8_t *p, T v)
{
    std::memcpy(p, &v, sizeof(v));
}
#define EE_R8_STACK(k) eeAt<uint8_t>(stk + (k))
#define EE_R16_STACK(k) eeAt<uint16_t>(stk + (k))
#define EE_R32_STACK(k) eeAt<uint32_t>(stk + (k))
#define EE_R64_STACK(k) eeAt<uint64_t>(stk + (k))
#define EE_LQV_STACK(k) eeAt<__m128>(stk + (k))
#define EE_LQ_STACK(lower, upper, k) (lower = eeAt<uint64_t>(stk + (k)), upper = eeAt<uint64_t>(stk + (k) + 8))
#define EE_W8_STACK(k, v) eePut<uint8_t>(stk + (k), static_cast<uint8_t>(v))
#define EE_W16_STACK(k, v) eePut<uint16_t>(stk + (k), static_cast<uint16_t>(v))
#define EE_W32_STACK(k, v) eePut<uint32_t>(stk + (k), static_cast<uint32_t>(v))
#define EE_W64_STACK(k, v) eePut<uint64_t>(stk + (k), v)
#define EE_SQV_STACK(k, v) eePut<__m128>(stk + (k), v)
#define EE_SQ_STACK(k, lower, upper) (eePut<uint64_t>(stk + (k), lower), eePut<uint64_t>(stk + (k) + 8, upper))
#define EE_R8_FIXED(a) eeAt<uint8_t>(rdram + (a))
#define EE_R16_FIXED(a) eeAt<uint16_t>(rdram + (a))
#define EE_R32_FIXED(a) eeAt<uint32_t>(rdram + (a))
#define EE_R64_FIXED(a) eeAt<uint64_t>(rdram + (a))
#define EE_LQV_FIXED(a) eeAt<__m128>(rdram + (a))
#define EE_LQ_FIXED(lower, upper, a) (lower = eeAt<uint64_t>(rdram + (a)), upper = eeAt<uint64_t>(rdram + (a) + 8))
#define EE_W8_FIXED(a, v) eePut<uint8_t>(rdram + (a), static_cast<uint8_t>(v))
#define EE_W16_FIXED(a, v) eePut<uint16_t>(rdram + (a), static_cast<uint16_t>(v))
#define EE_W32_FIXED(a, v) eePut<uint32_t>(rdram + (a), static_cast<uint32_t>(v))
#define EE_W64_FIXED(a, v) eePut<uint64_t>(rdram + (a), v)
#define EE_SQV_FIXED(a, v) eePut<__m128>(rdram + (a), v)
#define EE_SQ_FIXED(a, lower, upper) (eePut<uint64_t>(rdram + (a), lower), eePut<uint64_t>(rdram + (a) + 8, upper))

// ---- FPU. ps2_fnormal accepts most results, and ps2_fzero the zeros, which are common; the *_slow functions give the same value for the rest.
EE_INLINE float eeFadd(float a, float b)
{
    ps2_falign(a, b);
    const float r = a + b;
    return ps2_fnormal(r) || ps2_fzero(a, b, r) ? r : ps2_fadd_slow(a, b);
}
EE_INLINE float eeFsub(float a, float b)
{
    ps2_falign(a, b);
    const float r = a - b;
    return ps2_fnormal(r) || ps2_fzero(a, b, r) ? r : ps2_fsub_slow(a, b);
}
EE_INLINE float eeFmul(float a, float b)
{
    const float r = a * b;
    return ps2_fnormal(r) || ps2_fzero(a, b, r) ? r : ps2_fmul_slow(a, b);
}
// The order of the PS2 values: exponent 0 is zero, exponent 255 a large number. As integers, without branches.
EE_INLINE int32_t eeFkey(float f)
{
    const uint32_t bits = std::bit_cast<uint32_t>(f), magnitude = bits & 0x7FFFFFFFu;
    const int32_t value = magnitude < 0x00800000u ? 0 : static_cast<int32_t>(magnitude), sign = static_cast<int32_t>(bits) >> 31;
    return (value ^ sign) - sign;
}
#undef FPU_ADD_S
#undef FPU_SUB_S
#undef FPU_MUL_S
#undef FPU_C_EQ_S
#undef FPU_C_OLT_S
#undef FPU_C_OLE_S
#define FPU_ADD_S(a, b) eeFadd(a, b)
#define FPU_SUB_S(a, b) eeFsub(a, b)
#define FPU_MUL_S(a, b) eeFmul(a, b)
#define FPU_C_EQ_S(a, b) (eeFkey(a) == eeFkey(b))
#define FPU_C_OLT_S(a, b) (eeFkey(a) < eeFkey(b))
#define FPU_C_OLE_S(a, b) (eeFkey(a) <= eeFkey(b))

// ---- VU0 in macro mode. `lanes` are the ones the instruction keeps (bit 0: x); garbage in the others is common (w holds
// integers) and does not have to be worked out.
template <int lanes>
EE_INLINE __m128 eeVfinish(__m128 a, __m128 b, __m128 r, Ps2VecOp op)
{
    const __m128i expMask = _mm_set1_epi32(0x7F800000);
    const __m128i rexp = _mm_and_si128(_mm_castps_si128(r), expMask);
#if defined(PS2X_EE_FAST_TEST)
    // The originals also take the careful path for lanes that nobody keeps, and there an operand below 2^-126 counts as zero
    // in all of them. To compare bit by bit, the tests do the same.
    constexpr int watched = 15;
#else
    constexpr int watched = lanes;
#endif
    if ((_mm_movemask_ps(_mm_castsi128_ps(_mm_cmpeq_epi32(rexp, expMask))) & watched) != 0) [[unlikely]]
        return ps2_vslow(a, b, op);
    const __m128i flush = _mm_and_si128(_mm_cmpeq_epi32(rexp, _mm_setzero_si128()), _mm_set1_epi32(0x7FFFFFFF));
    return _mm_castsi128_ps(_mm_andnot_si128(flush, _mm_castps_si128(r)));
}
template <int lanes>
EE_INLINE __m128 EE_VADD(__m128 a, __m128 b) { return eeVfinish<lanes>(a, b, _mm_add_ps(a, b), Ps2VecOp::Add); }
template <int lanes>
EE_INLINE __m128 EE_VSUB(__m128 a, __m128 b) { return eeVfinish<lanes>(a, b, _mm_sub_ps(a, b), Ps2VecOp::Sub); }
template <int lanes>
EE_INLINE __m128 EE_VMUL(__m128 a, __m128 b) { return eeVfinish<lanes>(a, b, _mm_mul_ps(a, b), Ps2VecOp::Mul); }

// The ones that also leave flags (functions that read them).
template <int lanes>
EE_INLINE __m128 EE_VADD_FLAGS(R5900Context *ctx, uint32_t dest, __m128 a, __m128 b)
{
    ps2_vu0_set_flags(ctx, dest, _mm_add_ps(a, b), 0u);
    return EE_VADD<lanes>(a, b);
}
template <int lanes>
EE_INLINE __m128 EE_VSUB_FLAGS(R5900Context *ctx, uint32_t dest, __m128 a, __m128 b)
{
    ps2_vu0_set_flags(ctx, dest, _mm_sub_ps(a, b), 0u);
    return EE_VSUB<lanes>(a, b);
}
template <int lanes>
EE_INLINE __m128 EE_VMUL_FLAGS(R5900Context *ctx, uint32_t dest, __m128 a, __m128 b) { return ps2_vmul_flags(ctx, dest, a, b); }

// ---- time. The scheduler is asked every 256 cycles, its own granularity, instead of at every call and loop.
#if defined(PS2X_EE_FAST_TEST)
bool eeTestTick(); // the tests take over at any call or loop
#define EE_TICK_CYCLES 1u
#else
#define EE_TICK_CYCLES 256u
#endif
EE_COLD inline bool eeTickSlow(PS2Runtime *runtime, R5900Context *ctx)
{
    const uint32_t cycles = static_cast<uint32_t>(ctx->insn_count);
    ctx->insn_count = 0u;
#if defined(PS2X_EE_FAST_TEST)
    static_cast<void>(runtime);
    static_cast<void>(cycles);
    return eeTestTick();
#else
    return runtime->eeCheckpointDue(cycles);
#endif
}
EE_INLINE bool eeTick(PS2Runtime *runtime, R5900Context *ctx, uint32_t cycles)
{
    ctx->insn_count += cycles;
    return ctx->insn_count >= EE_TICK_CYCLES && eeTickSlow(runtime, ctx);
}

#endif // PS2_EE_FAST_H
