#include "MiniTest.h"
#include "ps2recomp/code_generator.h"
#include "ps2recomp/instructions.h"
#include "ps2recomp/r5900_decoder.h"
#include "ps2recomp/types.h"
#include "ps2_runtime_macros.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <string>

using namespace ps2recomp;

namespace
{
    constexpr uint32_t kPlusMax = 0x7FFFFFFFu;
    constexpr uint32_t kMinusMax = 0xFFFFFFFFu;
    // 2^128: the host's +Inf pattern, an ordinary number on the PS2.
    constexpr uint32_t kTwoPow128 = 0x7F800000u;

    uint32_t bitsOf(float f)
    {
        uint32_t b;
        std::memcpy(&b, &f, sizeof(b));
        return b;
    }

    float floatOf(uint32_t b)
    {
        float f;
        std::memcpy(&f, &b, sizeof(f));
        return f;
    }

    Instruction makeCop1S(uint32_t function, uint8_t fd, uint8_t fs, uint8_t ft)
    {
        Instruction inst{};
        inst.opcode = OPCODE_COP1;
        inst.rs = COP1_S;
        inst.rt = ft;
        inst.rd = fs;
        inst.sa = fd;
        inst.function = function;
        return inst;
    }

    uint32_t laneBits(__m128 v, int lane)
    {
        float lanes[4];
        _mm_storeu_ps(lanes, v);
        return bitsOf(lanes[lane]);
    }

    struct HardwareVector
    {
        const char *op;
        uint32_t fs;
        uint32_t ft;
        uint32_t result;
        // 0: must match exactly.
        // 1: the multiplier of the hardware is one short in the last bit of some products, 1.0 * x among them, and the divide unit
        //    has a rule of its own for some roots; that is not emulated.
        // 2: an ADD.S/SUB.S/MUL.S operand has exponent 0 and a non-zero mantissa. The hardware reads it as
        //    zero; the fast path does not look for it. Not checked.
        int known;
    };

    const HardwareVector kHardwareVectors[] = {
#include "ps2_float_hw_vectors.inc"
    };

    uint32_t runHardwareOp(const HardwareVector &v)
    {
        const float fs = floatOf(v.fs);
        const float ft = floatOf(v.ft);
        const std::string op = v.op;
        if (op == "add")
            return bitsOf(FPU_ADD_S(fs, ft));
        if (op == "sub")
            return bitsOf(FPU_SUB_S(fs, ft));
        if (op == "mul")
            return bitsOf(FPU_MUL_S(fs, ft));
        if (op == "div")
            return bitsOf(FPU_DIV_S(fs, ft));
        if (op == "sqrt")
            return bitsOf(FPU_SQRT_S(fs));
        return bitsOf(FPU_RSQRT_S(fs, ft));
    }

    std::string describe(const HardwareVector &v, uint32_t got)
    {
        char text[160];
        std::snprintf(text, sizeof(text), "%s %08x, %08x: PS2 gives %08x, got %08x", v.op, v.fs, v.ft, v.result, got);
        return text;
    }
}

void register_ps2_float_semantics_tests()
{
    MiniTest::Case("PS2FloatSemantics", [](TestCase &tc)
    {
        tc.Run("FPU results match the PS2 hardware results from ps2autotests", [](TestCase &t)
        {
            const unsigned control = _mm_getcsr();
            _mm_setcsr(control | _MM_ROUND_TOWARD_ZERO); // as the thread of the game goes
            for (const HardwareVector &v : kHardwareVectors)
            {
                if (v.known == 2)
                    continue;
                const uint32_t got = runHardwareOp(v);
                if (v.known == 1)
                {
                    const uint32_t distance = got > v.result ? got - v.result : v.result - got;
                    t.IsTrue(distance == 1u, describe(v, got));
                }
                else
                {
                    t.Equals(got, v.result, describe(v, got));
                }
            }
            _mm_setcsr(control);
        });

        tc.Run("sums drop the digits that do not fit, and quotients and roots go to the nearest number", [](TestCase &t)
        {
            const unsigned control = _mm_getcsr();
            _mm_setcsr(control | _MM_ROUND_TOWARD_ZERO);
            const float least = floatOf(0x33800000u); // 2^-24
            t.Equals(bitsOf(FPU_ADD_S(1.0f, least * 1.5f)), 0x3F800000u, "1 and three quarters of its last digit are 1, not the next number");
            t.Equals(bitsOf(FPU_SUB_S(1.0f, least * 0.5f)), 0x3F800000u, "half of the last digit is dropped before it is taken away");
            t.Equals(bitsOf(FPU_SUB_S(1.0f, 1.0e-30f)), 0x3F800000u, "and so is something tiny");
            t.Equals(bitsOf(FPU_SUB_S(1.0f, least)), 0x3F7FFFFFu, "but not a whole digit of what is below 1");
            t.Equals(bitsOf(FPU_ADD_S(-1.0f, 1.0e-30f)), 0xBF800000u, "either way round");
            t.Equals(bitsOf(FPU_MUL_S(1.1f, 1.1f)), 0x3F9AE148u, "a product drops them too: the nearest one ends in 9");
            t.Equals(bitsOf(FPU_DIV_S(1.0f, 3.0f)), 0x3EAAAAABu, "a third goes to the nearest");
            t.Equals(bitsOf(FPU_SQRT_S(5.0f)), 0x400F1BBDu, "and so does a root");
            t.Equals(bitsOf(FPU_ADD_S(floatOf(0x7F7FFFFFu), floatOf(0x7F7FFFFFu))), 0x7FFFFFFFu, "what is too much for a PC is not for the console");
            t.Equals(bitsOf(FPU_MUL_S(3.0e38f, 3.0e38f)), kPlusMax, "and what is too much for both is the most there is");
            _mm_setcsr(control);
        });

        tc.Run("exponent 255 is an ordinary exponent, not Inf or NaN", [](TestCase &t)
        {
            const float twoPow128 = floatOf(kTwoPow128);
            t.Equals(bitsOf(FPU_ADD_S(twoPow128, 0.0f)), kTwoPow128, "2^128 + 0 should stay 2^128");
            t.Equals(bitsOf(FPU_MUL_S(twoPow128, 0.5f)), 0x7F000000u, "2^128 * 0.5 should be 2^127");
            t.Equals(bitsOf(FPU_MUL_S(floatOf(0x7F000000u), 2.0f)), kTwoPow128, "2^127 * 2 should be 2^128, not saturated");
            t.Equals(bitsOf(FPU_ADD_S(floatOf(0x7F000000u), floatOf(0x7F000000u))), kTwoPow128, "2^127 + 2^127 should be 2^128");
            t.Equals(bitsOf(FPU_SUB_S(floatOf(0x7FC00000u), twoPow128)), 0x7F000000u, "1.5*2^128 - 2^128 should be 2^127");
            t.Equals(bitsOf(FPU_DIV_S(floatOf(0x7FC00000u), 3.0f)), 0x7F000000u, "1.5*2^128 / 3 should be 2^127");
            t.Equals(bitsOf(FPU_SQRT_S(twoPow128)), 0x5F800000u, "sqrt(2^128) should be 2^64");
        });

        tc.Run("FPU results saturate at 0x7FFFFFFF and flush below 2^-126", [](TestCase &t)
        {
            const float maxf = floatOf(kPlusMax);
            const float minf = floatOf(kMinusMax);
            t.Equals(bitsOf(FPU_ADD_S(maxf, maxf)), kPlusMax, "max + max should saturate to +max");
            t.Equals(bitsOf(FPU_ADD_S(minf, minf)), kMinusMax, "-max + -max should saturate to -max");
            t.Equals(bitsOf(FPU_SUB_S(maxf, minf)), kPlusMax, "max - (-max) should saturate to +max");
            t.Equals(bitsOf(FPU_MUL_S(maxf, 2.0f)), kPlusMax, "max * 2 should saturate to +max");
            t.Equals(bitsOf(FPU_MUL_S(maxf, -2.0f)), kMinusMax, "max * -2 should saturate to -max");
            t.Equals(bitsOf(FPU_DIV_S(maxf, 0.5f)), kPlusMax, "max / 0.5 should saturate to +max");
            t.Equals(bitsOf(FPU_MUL_S(floatOf(0x00800000u), 0.5f)), 0x00000000u, "2^-126 * 0.5 should flush to +0");
            t.Equals(bitsOf(FPU_MUL_S(floatOf(0x80800000u), 0.5f)), 0x80000000u, "-2^-126 * 0.5 should flush to -0");
            t.Equals(bitsOf(FPU_MUL_S(floatOf(0x00000001u), 1.0f)), 0x00000000u, "a result with exponent 0 should flush to +0");
            t.Equals(bitsOf(FPU_ADD_S(1.0f, 2.0f)), bitsOf(3.0f), "ordinary addition should be unchanged");
            t.Equals(bitsOf(FPU_MUL_S(1.5f, 4.0f)), bitsOf(6.0f), "ordinary multiplication should be unchanged");
        });

        tc.Run("FPU DIV.S by zero gives +-max with the sign of fs xor ft", [](TestCase &t)
        {
            t.Equals(bitsOf(FPU_DIV_S(1.0f, 0.0f)), kPlusMax, "1/+0 should be +max");
            t.Equals(bitsOf(FPU_DIV_S(-1.0f, 0.0f)), kMinusMax, "-1/+0 should be -max");
            t.Equals(bitsOf(FPU_DIV_S(1.0f, -0.0f)), kMinusMax, "1/-0 should be -max");
            t.Equals(bitsOf(FPU_DIV_S(-1.0f, -0.0f)), kPlusMax, "-1/-0 should be +max");
            t.Equals(bitsOf(FPU_DIV_S(0.0f, 0.0f)), kPlusMax, "0/0 should be +max");
            t.Equals(bitsOf(FPU_DIV_S(1.0f, floatOf(0x00000001u))), kPlusMax, "an exponent-0 divisor should count as zero");
            t.Equals(bitsOf(FPU_DIV_S(6.0f, 3.0f)), bitsOf(2.0f), "ordinary division should be unchanged");
        });

        tc.Run("FPU RSQRT.S computes fs / sqrt(|ft|) and takes the sign of fs alone on a zero ft", [](TestCase &t)
        {
            t.Equals(bitsOf(FPU_RSQRT_S(4.0f, 16.0f)), bitsOf(1.0f), "4 / sqrt(16) should be 1");
            t.Equals(bitsOf(FPU_RSQRT_S(1.0f, 4.0f)), bitsOf(0.5f), "1 / sqrt(4) should be 0.5");
            t.Equals(bitsOf(FPU_RSQRT_S(1.0f, -4.0f)), bitsOf(0.5f), "the sign of the radicand should be ignored");
            t.Equals(bitsOf(FPU_RSQRT_S(2.0f, 0.0f)), kPlusMax, "x / sqrt(+0) should be +max");
            t.Equals(bitsOf(FPU_RSQRT_S(2.0f, -0.0f)), kPlusMax, "x / sqrt(-0) should be +max: the sign of ft is ignored");
            t.Equals(bitsOf(FPU_RSQRT_S(-2.0f, 0.0f)), kMinusMax, "-x / sqrt(+0) should be -max");
            t.Equals(bitsOf(FPU_RSQRT_S(-2.0f, -0.0f)), kMinusMax, "-x / sqrt(-0) should be -max");
        });

        tc.Run("FPU SQRT.S takes the square root of the magnitude", [](TestCase &t)
        {
            t.Equals(bitsOf(FPU_SQRT_S(16.0f)), bitsOf(4.0f), "sqrt(16) should be 4");
            t.Equals(bitsOf(FPU_SQRT_S(-16.0f)), bitsOf(4.0f), "sqrt(-16) should be 4");
            t.Equals(bitsOf(FPU_SQRT_S(-0.0f)), bitsOf(0.0f), "sqrt(-0) should be +0");
        });

        tc.Run("VU vector ADD/SUB/MUL follow the same rules in every lane", [](TestCase &t)
        {
            // _mm_set_ps lists lanes 3..0
            const __m128 a = _mm_set_ps(1.0f, floatOf(kTwoPow128), floatOf(kMinusMax), floatOf(kPlusMax));
            const __m128 b = _mm_set_ps(2.0f, 1.0f, floatOf(kMinusMax), floatOf(kPlusMax));

            const __m128 sum = PS2_VADD(a, b);
            t.Equals(laneBits(sum, 0), kPlusMax, "lane 0: max + max should saturate to +max");
            t.Equals(laneBits(sum, 1), kMinusMax, "lane 1: -max + -max should saturate to -max");
            t.Equals(laneBits(sum, 2), kTwoPow128, "lane 2: 2^128 + 1 should stay 2^128");
            t.Equals(laneBits(sum, 3), bitsOf(3.0f), "lane 3: 1 + 2 should be 3");

            const __m128 diff = PS2_VSUB(a, b);
            t.Equals(laneBits(diff, 0), bitsOf(0.0f), "lane 0: max - max should be 0");
            t.Equals(laneBits(diff, 2), kTwoPow128, "lane 2: 2^128 - 1 should stay 2^128");
            t.Equals(laneBits(diff, 3), bitsOf(-1.0f), "lane 3: 1 - 2 should be -1");

            const __m128 prod = PS2_VMUL(a, b);
            t.Equals(laneBits(prod, 0), kPlusMax, "lane 0: max * max should saturate to +max");
            t.Equals(laneBits(prod, 1), kPlusMax, "lane 1: -max * -max should saturate to +max");
            t.Equals(laneBits(prod, 2), kTwoPow128, "lane 2: 2^128 * 1 should stay 2^128");
            t.Equals(laneBits(prod, 3), bitsOf(2.0f), "lane 3: 1 * 2 should be 2");

            const __m128 tiny = _mm_set_ps(1.0f, floatOf(0x80800000u), floatOf(0x00800000u), 3.0f);
            const __m128 half = _mm_set1_ps(0.5f);
            const __m128 flushed = PS2_VMUL(tiny, half);
            t.Equals(laneBits(flushed, 0), bitsOf(1.5f), "lane 0: 3 * 0.5 should be 1.5");
            t.Equals(laneBits(flushed, 1), 0x00000000u, "lane 1: 2^-126 * 0.5 should flush to +0");
            t.Equals(laneBits(flushed, 2), 0x80000000u, "lane 2: -2^-126 * 0.5 should flush to -0");
            t.Equals(laneBits(flushed, 3), bitsOf(0.5f), "lane 3: 1 * 0.5 should be 0.5");
        });

        tc.Run("VU0 macro operations leave the MAC and status flags of the hardware", [](TestCase &t)
        {
            static R5900Context context;
            R5900Context *ctx = &context;
            // MAC: O xyzw | U xyzw | S xyzw | Z xyzw. Status: Z S U O in bits 0-3, their sticky copies in bits 6-9.
            // x = 2, y = -3, z = 0; w is not in DEST, so what it holds does not count.
            PS2_VSUB_FLAGS(ctx, 0xEu, _mm_set_ps(-7.0f, 2.0f, 1.0f, 5.0f), _mm_set_ps(0.0f, 2.0f, 4.0f, 3.0f));
            t.Equals(ctx->vu0_mac_flags, 0x0042u, "a negative y and a zero z");
            t.Equals(static_cast<uint32_t>(ctx->vu0_status), 0x00C3u, "Z and S, with their sticky copies");

            const __m128 sum = PS2_VADD_FLAGS(ctx, 0xFu, _mm_set1_ps(1.0f), _mm_set1_ps(2.0f));
            t.Equals(laneBits(sum, 3), bitsOf(3.0f), "the result is the one of the plain operation");
            t.Equals(ctx->vu0_mac_flags, 0u, "positive results clear the MAC flags");
            t.Equals(static_cast<uint32_t>(ctx->vu0_status), 0x00C0u, "the sticky flags stay");

            ctx->vu0_status |= 0x3u;
            PS2_VU0_WRITE_STATUS(ctx, 0u);
            t.Equals(static_cast<uint32_t>(ctx->vu0_status), 0x0003u, "CTC2 only reaches the sticky flags");

            ctx->vu0_status = 0u;
            PS2_VMUL_FLAGS(ctx, 0x8u, _mm_set1_ps(floatOf(0x7F000000u)), _mm_set1_ps(4.0f));
            t.Equals(ctx->vu0_mac_flags, 0x8000u, "2^127 * 4 overflows in x");
            t.Equals(static_cast<uint32_t>(ctx->vu0_status), 0x0208u, "O and its sticky copy");

            ctx->vu0_status = 0u;
            PS2_VMUL_FLAGS(ctx, 0x1u, _mm_set1_ps(floatOf(0x00800000u)), _mm_set1_ps(0.5f));
            t.Equals(ctx->vu0_mac_flags, 0x0101u, "2^-126 * 0.5 underflows to zero in w");
            PS2_VMUL_FLAGS(ctx, 0x1u, _mm_set1_ps(floatOf(0x00800000u)), _mm_set1_ps(floatOf(0x80800000u)));
            t.Equals(ctx->vu0_mac_flags, 0x0111u, "a product too small for the host to show underflows as well, with its sign");
            PS2_VMUL_FLAGS(ctx, 0x1u, _mm_set1_ps(0.0f), _mm_set1_ps(5.0f));
            t.Equals(ctx->vu0_mac_flags, 0x0001u, "0 * 5 is a zero, not an underflow");
        });

        tc.Run("functions that read the VU0 flags get them from the operations before", [](TestCase &t)
        {
            // The test of a sphere against a box in Bully: two subtractions whose results go nowhere, then CFC2.
            const uint32_t words[] = {0x48C08000u, 0x4BC2202Cu, 0x4A0002FFu, 0x48488000u, 0x03E00008u, 0x00000000u}; // ctc2 $0,$vi16; vsub.xyz vf0,vf4,vf2; vnop; cfc2 $t0,$vi16; jr $ra; nop
            const auto generate = [&](bool reads)
            {
                R5900Decoder decoder;
                std::vector<Instruction> instructions;
                for (uint32_t i = 0u; i < 6u; ++i)
                    instructions.push_back(decoder.decodeInstruction(0x100000u + i * 4u, i == 3u && !reads ? 0u : words[i]));
                Function function{};
                function.name = "flags";
                function.start = 0x100000u;
                function.end = 0x100018u;
                function.isRecompiled = true;
                CodeGenerator generator({}, {});
                return generator.generateFunction(function, instructions, false);
            };
            const std::string with = generate(true), without = generate(false);
            t.IsTrue(with.find("__m128 res = PS2_VSUB_FLAGS(ctx, 14u, ctx->vu0_vf[4], ctx->vu0_vf[2])") != std::string::npos,
                     "the subtraction should leave its flags for the CFC2");
            t.IsTrue(with.find("PS2_VU0_WRITE_STATUS(ctx, GPR_U32(ctx, 0))") != std::string::npos, "CTC2 should only write the sticky flags");
            t.IsTrue(without.find("__m128 res = PS2_VSUB(ctx->vu0_vf[4], ctx->vu0_vf[2])") != std::string::npos,
                     "a function that does not read them should not pay for them");
        });

        tc.Run("DIV.S and RSQRT.S translate to the PS2 semantics helpers", [](TestCase &t)
        {
            CodeGenerator gen({}, {});

            // fd = f2, fs = f3, ft = f4 (all distinct so a wrong operand shows up)
            const std::string div = gen.translateInstruction(makeCop1S(COP1_S_DIV, 2, 3, 4));
            t.IsTrue(div.find("ctx->f[2] = FPU_DIV_S(ctx->f[3], ctx->f[4])") != std::string::npos,
                     "DIV.S should write fs / ft to fd but got: " + div);
            t.IsTrue(div.find("INFINITY") == std::string::npos, "DIV.S must not produce IEEE infinity but got: " + div);

            const std::string rsqrt = gen.translateInstruction(makeCop1S(COP1_S_RSQRT, 2, 3, 4));
            t.IsTrue(rsqrt.find("ctx->f[2] = FPU_RSQRT_S(ctx->f[3], ctx->f[4])") != std::string::npos,
                     "RSQRT.S should compute fs / sqrt(ft) but got: " + rsqrt);
        });

        tc.Run("FPU CVT.W.S truncates toward zero and saturates by sign", [](TestCase &t)
        {
            t.Equals(FPU_CVT_W_S(2.75f), 2, "2.75 should truncate to 2");
            t.Equals(FPU_CVT_W_S(-2.75f), -2, "-2.75 should truncate to -2");
            t.Equals(FPU_CVT_W_S(floatOf(0x4EFFFFFFu)), 2147483520, "the largest float below 2^31 should convert exactly");
            t.Equals(FPU_CVT_W_S(floatOf(0x4F000000u)), INT32_MAX, "2^31 should saturate to the largest integer");
            t.Equals(FPU_CVT_W_S(floatOf(0xCF800000u)), INT32_MIN, "-2^32 should saturate to the smallest integer");
            t.Equals(FPU_CVT_W_S(floatOf(kPlusMax)), INT32_MAX, "+max should saturate to the largest integer");
            t.Equals(FPU_CVT_W_S(floatOf(kMinusMax)), INT32_MIN, "-max should saturate to the smallest integer");
        });

        tc.Run("FPU compares order every PS2 value, including exponent 255", [](TestCase &t)
        {
            const float maxf = floatOf(kPlusMax);
            t.IsTrue(FPU_C_OLT_S(floatOf(kTwoPow128), maxf), "2^128 < +max");
            t.IsTrue(FPU_C_OLE_S(floatOf(0x4F000000u), maxf), "2^31 <= +max");
            t.IsTrue(!FPU_C_OLE_S(maxf, 35.0f), "+max is not <= 35");
            t.IsTrue(FPU_C_OLT_S(floatOf(kMinusMax), -1.0f), "-max < -1");
            t.IsTrue(FPU_C_EQ_S(maxf, maxf), "+max == +max");
            t.IsTrue(FPU_C_EQ_S(0.0f, -0.0f), "+0 == -0");
            t.IsTrue(FPU_C_EQ_S(floatOf(0x00000001u), 0.0f), "an exponent-0 operand compares as zero");
            t.IsTrue(FPU_C_LT_S(1.0f, 2.0f) && !FPU_C_LT_S(2.0f, 1.0f), "ordinary compares are unchanged");
        });

        tc.Run("FPU MIN.S and MAX.S pick by PS2 ordering", [](TestCase &t)
        {
            const float maxf = floatOf(kPlusMax), minf = floatOf(kMinusMax);
            t.Equals(bitsOf(FPU_MIN_S(maxf, 35.0f)), bitsOf(35.0f), "min(+max, 35) should be 35");
            t.Equals(bitsOf(FPU_MIN_S(35.0f, maxf)), bitsOf(35.0f), "min(35, +max) should be 35");
            t.Equals(bitsOf(FPU_MAX_S(minf, 0.0f)), bitsOf(0.0f), "max(-max, 0) should be 0");
            t.Equals(bitsOf(FPU_MAX_S(0.0f, maxf)), kPlusMax, "max(0, +max) should be +max");
            t.Equals(bitsOf(FPU_MIN_S(-2.0f, -3.0f)), bitsOf(-3.0f), "min(-2, -3) should be -3");
            t.Equals(bitsOf(FPU_MAX_S(-0.0f, 0.0f)), 0x00000000u, "+0 is above -0");
        });

        tc.Run("VU divide and square roots follow the VU interpreter", [](TestCase &t)
        {
            t.Equals(bitsOf(PS2_VU_QDIV(6.0f, 3.0f)), bitsOf(2.0f), "ordinary division");
            t.Equals(bitsOf(PS2_VU_QDIV(1.0f, 0.0f)), 0x7F7FFFFFu, "1/+0 should be +max");
            t.Equals(bitsOf(PS2_VU_QDIV(-1.0f, 0.0f)), 0xFF7FFFFFu, "-1/+0 should be -max");
            t.Equals(bitsOf(PS2_VU_QDIV(1.0f, -0.0f)), 0xFF7FFFFFu, "1/-0 should be -max");
            t.Equals(bitsOf(PS2_VU_QSQRT(-16.0f)), bitsOf(4.0f), "SQRT takes the magnitude");
            t.Equals(bitsOf(PS2_VU_QRSQRT(2.0f, 16.0f)), bitsOf(0.5f), "RSQRT is fs / sqrt(ft)");
            t.Equals(bitsOf(PS2_VU_QRSQRT(2.0f, -16.0f)), bitsOf(0.5f), "RSQRT takes the magnitude of ft");
            t.Equals(bitsOf(PS2_VU_QRSQRT(-2.0f, 0.0f)), 0xFF7FFFFFu, "x / sqrt(0) should be max with the sign of fs");
        });

        tc.Run("VCLIP flags each side of the +-|w| planes", [](TestCase &t)
        {
            // Bits: +x -x +y -y +z -z, as in the VU interpreter.
            const __m128 point = _mm_set_ps(1.0f, 0.5f, -2.0f, 2.0f); // w z y x
            t.Equals(PS2_VU_CLIP(point, 1.0f), 0x09u, "x above +w and y below -w");
            t.Equals(PS2_VU_CLIP(point, -1.0f), 0x09u, "the sign of w is ignored");
            const __m128 behind = _mm_set_ps(1.0f, -3.0f, 0.0f, -3.0f);
            t.Equals(PS2_VU_CLIP(behind, 1.0f), 0x22u, "x and z below -w");

            CodeGenerator gen({}, {});
            const R5900Decoder decoder;
            const std::string clip = gen.translateInstruction(decoder.decodeInstruction(0x100000, 0x4BC129FFu, false)); // vclipw.xyz $vf5, $vf1w
            t.IsTrue(clip.find("PS2_VU_CLIP(ctx->vu0_vf[5], ") != std::string::npos &&
                         clip.find("ctx->vu0_vf[1]") != std::string::npos,
                     "VCLIP should use the shared clip helper, got: " + clip);
        });

        tc.Run("PEXEW and PROT3W move the right words", [](TestCase &t)
        {
            const __m128i words = _mm_set_epi32(3, 2, 1, 0); // word n holds n
            const auto word = [](__m128i v, int lane)
            {
                alignas(16) int lanes[4];
                _mm_store_si128(reinterpret_cast<__m128i *>(lanes), v);
                return lanes[lane];
            };
            const int pexew[4] = {2, 1, 0, 3}, prot3w[4] = {1, 2, 0, 3};
            for (int lane = 0; lane < 4; ++lane)
            {
                t.Equals(word(PS2_PEXEW(words), lane), pexew[lane], "PEXEW exchanges words 0 and 2");
                t.Equals(word(PS2_PROT3W(words), lane), prot3w[lane], "PROT3W rotates words 0..2 and keeps word 3");
            }
        });

        tc.Run("PEXEH, PEXCH and PEXCW move the right lanes", [](TestCase &t)
        {
            // Halfword n of the register holds n, so 0..3 is the low doubleword and 4..7 the high one.
            const __m128i halves = _mm_set_epi16(7, 6, 5, 4, 3, 2, 1, 0);
            const auto half = [](__m128i v, int lane)
            {
                alignas(16) int16_t lanes[8];
                _mm_store_si128(reinterpret_cast<__m128i *>(lanes), v);
                return static_cast<int>(lanes[lane]);
            };
            // PEXEH exchanges the even halfwords (0 and 2) and PEXCH the center ones (1 and 2) of each doubleword.
            const int pexeh[8] = {2, 1, 0, 3, 6, 5, 4, 7};
            const int pexch[8] = {0, 2, 1, 3, 4, 6, 5, 7};
            for (int lane = 0; lane < 8; ++lane)
            {
                t.Equals(half(PS2_PEXEH(halves), lane), pexeh[lane], "PEXEH exchanges halfwords 0 and 2 of each doubleword");
                t.Equals(half(PS2_PEXCH(halves), lane), pexch[lane], "PEXCH exchanges halfwords 1 and 2 of each doubleword");
            }

            const __m128i words = _mm_set_epi32(3, 2, 1, 0); // word n holds n
            alignas(16) int lanes[4];
            _mm_store_si128(reinterpret_cast<__m128i *>(lanes), PS2_PEXCW(words));
            const int pexcw[4] = {0, 2, 1, 3}; // the center words 1 and 2 trade places
            for (int lane = 0; lane < 4; ++lane)
            {
                t.Equals(lanes[lane], pexcw[lane], "PEXCW exchanges words 1 and 2");
            }
        });

        tc.Run("PEXEH, PEXCH and PEXCW translate to the PS2 helpers", [](TestCase &t)
        {
            CodeGenerator gen({}, {});
            const R5900Decoder decoder;
            const auto translate = [&](uint32_t raw)
            { return gen.translateInstruction(decoder.decodeInstruction(0x100000, raw, false)); };
            const auto contains = [](const std::string &code, const char *text)
            { return code.find(text) != std::string::npos; };

            const std::string pexeh = translate(0x70021E89u); // pexeh $v1, $v0
            t.IsTrue(contains(pexeh, "SET_GPR_VEC(ctx, 3, PS2_PEXEH(GPR_VEC(ctx, 2)))"), "PEXEH got: " + pexeh);
            const std::string pexch = translate(0x70021EA9u); // pexch $v1, $v0
            t.IsTrue(contains(pexch, "SET_GPR_VEC(ctx, 3, PS2_PEXCH(GPR_VEC(ctx, 2)))"), "PEXCH got: " + pexch);
            const std::string pexcw = translate(0x70021FA9u); // pexcw $v1, $v0
            t.IsTrue(contains(pexcw, "SET_GPR_VEC(ctx, 3, PS2_PEXCW(GPR_VEC(ctx, 2)))"), "PEXCW got: " + pexcw);
        });

        tc.Run("MIN.S, MAX.S, VU roots and PROT3W translate to the PS2 helpers", [](TestCase &t)
        {
            CodeGenerator gen({}, {});
            const R5900Decoder decoder;
            const auto translate = [&](uint32_t raw)
            { return gen.translateInstruction(decoder.decodeInstruction(0x100000, raw, false)); };
            const auto contains = [](const std::string &code, const char *text)
            { return code.find(text) != std::string::npos; };

            const std::string minS = gen.translateInstruction(makeCop1S(COP1_S_MIN, 2, 3, 4));
            t.IsTrue(contains(minS, "ctx->f[2] = FPU_MIN_S(ctx->f[3], ctx->f[4])"), "MIN.S got: " + minS);
            const std::string maxS = gen.translateInstruction(makeCop1S(COP1_S_MAX, 2, 3, 4));
            t.IsTrue(contains(maxS, "ctx->f[2] = FPU_MAX_S(ctx->f[3], ctx->f[4])"), "MAX.S got: " + maxS);

            const std::string div = translate(0x4A0E63BCu); // vdiv Q, $vf12x, $vf14x
            t.IsTrue(contains(div, "ctx->vu0_q = PS2_VU_QDIV(fs, ft)"), "VDIV got: " + div);
            const std::string sqrt = translate(0x4A0103BDu); // vsqrt Q, $vf1x
            t.IsTrue(contains(sqrt, "ctx->vu0_q = PS2_VU_QSQRT(ft)"), "VSQRT got: " + sqrt);
            const std::string rsqrt = translate(0x4AC32BBEu); // vrsqrt Q, $vf5z, $vf3y
            t.IsTrue(contains(rsqrt, "ctx->vu0_q = PS2_VU_QRSQRT(fs, ft)") &&
                         contains(rsqrt, "_mm_shuffle_ps(ctx->vu0_vf[5], ctx->vu0_vf[5], _MM_SHUFFLE(0,0,0,2))") &&
                         contains(rsqrt, "_mm_shuffle_ps(ctx->vu0_vf[3], ctx->vu0_vf[3], _MM_SHUFFLE(0,0,0,1))"),
                     "VRSQRT should divide fs by sqrt(ft), got: " + rsqrt);
            const std::string rotate = translate(0x700217C9u); // prot3w $v0, $v0
            t.IsTrue(contains(rotate, "PS2_PROT3W(GPR_VEC(ctx, 2))"), "PROT3W got: " + rotate);
        });
    });
}
