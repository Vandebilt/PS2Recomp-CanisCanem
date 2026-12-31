#ifndef PS2_VU1_PROGRAM_H
#define PS2_VU1_PROGRAM_H

// Run-time side of the VU1 microprograms translated ahead of time (tools/vu1gen.py). A generated function runs a whole
// program: it keeps the registers in locals and knows the timing of every pair, so what is here is only the arithmetic it
// expands, the XGKICK transfer, and the reconstruction of the interpreter state when the function is left before the end.
//
// The arithmetic runs with truncation, flush-to-zero and denormals-are-zero, which is what the VU does; the interpreter gets
// the same results the long way round (it also reports the exact underflow and overflow conditions).

#include "ps2_vu1_ops.h"

#if defined(PS2X_VU1_TRANSLATED)

#include "runtime/gs/gs_frontend.h"
#include "runtime/gs/ps2_gif_arbiter.h"
#include "runtime/ps2_memory.h"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstring>
#include <immintrin.h>

#if defined(_MSC_VER)
// Whatever the rest of the project is compiled with (/fp:fast in some configurations): no reassociation and no fused
// multiply-add, a VU product is truncated before the sum. Other compilers get -ffp-contract=off (see CMakeLists.txt).
#pragma float_control(precise, on)
#pragma fp_contract(off)
#define PS2X_VU1_NOINLINE __declspec(noinline)
#else
#define PS2X_VU1_NOINLINE __attribute__((noinline))
#endif

#define VU1_BC(v, c) _mm_shuffle_ps(v, v, _MM_SHUFFLE(c, c, c, c))
#define VU1_YZXW(v) _mm_shuffle_ps(v, v, _MM_SHUFFLE(3, 0, 2, 1))
#define VU1_ZXYW(v) _mm_shuffle_ps(v, v, _MM_SHUFFLE(3, 1, 0, 2))
#define VU1_YZWX(v) _mm_shuffle_ps(v, v, _MM_SHUFFLE(0, 3, 2, 1))
#define VU1_ABS(v) _mm_and_ps(v, _mm_castsi128_ps(_mm_set1_epi32(0x7FFFFFFF)))
// Infinities and NaNs are the largest finite number to the VU. Denormals are left to the DAZ bit.
#define VU1_CLAMP(v) _mm_castsi128_ps(_mm_min_epu32(_mm_min_epi32(_mm_castps_si128(v), _mm_set1_epi32(0x7F7FFFFF)), \
                                             _mm_set1_epi32(static_cast<int>(0xFF7FFFFFu))))
// A product by one, which DAZ turns into a zero of the same sign when the operand is a denormal. The one comes from VF00 so that
// the compiler cannot drop the product.
#define VU1_FLUSH(v) _mm_mul_ps(v, one)
#define VU1_LQ(a) _mm_loadu_ps(reinterpret_cast<const float *>(mem + (a)))
#define VU1_SQ(a, v) _mm_storeu_ps(reinterpret_cast<float *>(mem + (a)), v)

struct VU1FmacOps::Program
{
    enum Op
    {
        kAdd,
        kSub,
        kMul,
        kMadd,
        kMsub
    };

    // Pipeline state at a point where a generated function can be left.
    struct Exit
    {
        uint64_t writes[3][3]; // lanes and VI registers written one, two and three cycles ago
        int32_t divide;        // cycles until the divide in flight becomes visible (0: none)
        int32_t power;         // same for the EFU operation in flight, whose result is P
        uint8_t flags;         // bit n: an FMAC issued n + 1 cycles ago
        uint8_t clips;         // same for CLIP and FCSET; bit n + 3: it was an FCSET
        uint8_t slow;          // same for the writes that take four cycles
        uint8_t branchVi;      // VI register the next pair reads, if it is a branch, as it was before the last pair
        bool end;              // the program ended
        bool pend;             // the next pair is the delay slot of a taken branch
        bool last;             // the newest FMAC is the one recorded in Live (its flags may be the ones the program leaves)
    };

    struct Live
    {
        __m128 lastA, lastB, lastAcc; // operands of the last FMAC
        uint64_t clip;
        uint32_t cyc, di, dp, st;
        uint32_t events[4]; // MAC flags of the visible FMAC and of those issued one, two and three cycles ago
        uint32_t lastOp;    // (DEST << 4) | (Op + 1); 0: none was recorded
        float qp, pp;
        int32_t branchViValue;
        uint32_t pc, target;
    };

    // The XGKICK transfer. The packet is read from VU memory when it is over; a store to the part of it that has not been
    // transferred yet (nothing does that on purpose) switches to the qword-by-qword transfer of the interpreter.
    struct Kick
    {
        uint32_t check = 0u; // cycle from which poll() has something to do
        uint32_t start = 0u, end = 0u, lo = 0u, bytes = 0u, pos = 0u;
        bool active = false, live = false;
    };

    // ---- arithmetic
    static PS2X_VU1_FORCEINLINE uint32_t signEvent(__m128 r, uint32_t dest)
    {
        return (static_cast<uint32_t>(_mm_movemask_ps(_mm_shuffle_ps(r, r, _MM_SHUFFLE(0, 1, 2, 3)))) & dest) << 4;
    }

    static PS2X_VU1_FORCEINLINE uint32_t signZeroEvent(__m128 r, uint32_t dest)
    {
        const __m128 x = _mm_shuffle_ps(r, r, _MM_SHUFFLE(0, 1, 2, 3));
        return ((static_cast<uint32_t>(_mm_movemask_ps(x)) & dest) << 4) |
               (static_cast<uint32_t>(_mm_movemask_ps(_mm_cmpeq_ps(x, _mm_setzero_ps()))) & dest);
    }

    // The current Z, S, U, O bits of the status register that go with a MAC value.
    static uint32_t statusOf(uint32_t mac)
    {
        return ((mac & 0xFu) != 0u ? 1u : 0u) | ((mac & 0xF0u) != 0u ? 2u : 0u) | ((mac & 0xF00u) != 0u ? 4u : 0u) | ((mac & 0xF000u) != 0u ? 8u : 0u);
    }

    // Every MAC bit of one operation, as VU1Interpreter::finishFmac computes them: from the exact result, that is, with doubles.
    static PS2X_VU1_NOINLINE uint32_t fullEvent(uint32_t op, __m128 a, __m128 b, __m128 acc, uint32_t dest)
    {
        const bool sums = op == kMadd || op == kMsub;
        const __m128 right = sums ? _mm_mul_ps(a, b) : b, left = sums ? acc : a;
        const __m128 x = _mm_shuffle_ps(left, left, _MM_SHUFFLE(0, 1, 2, 3)), y = _mm_shuffle_ps(right, right, _MM_SHUFFLE(0, 1, 2, 3)); // x is the highest bit
        const auto two = [op](__m128 l, __m128 r) -> uint32_t
        {
            const __m128d u = _mm_cvtps_pd(l), v = _mm_cvtps_pd(r);
            const __m128d exact = op == kMul ? _mm_mul_pd(u, v) : op == kAdd || op == kMadd ? _mm_add_pd(u, v) : _mm_sub_pd(u, v);
            const __m128d size = _mm_andnot_pd(_mm_set1_pd(-0.0), exact);
            const uint32_t nothing = static_cast<uint32_t>(_mm_movemask_pd(_mm_cmpeq_pd(size, _mm_setzero_pd())));
            const uint32_t tiny = static_cast<uint32_t>(_mm_movemask_pd(_mm_cmplt_pd(size, _mm_set1_pd(static_cast<double>(FLT_MIN)))));
            const uint32_t huge = static_cast<uint32_t>(_mm_movemask_pd(_mm_cmpgt_pd(size, _mm_set1_pd(static_cast<double>(FLT_MAX)))));
            return tiny | static_cast<uint32_t>(_mm_movemask_pd(exact)) << 4 | (tiny & ~nothing) << 8 | huge << 12; // Z, S, U and O
        };
        return (two(x, y) | two(_mm_movehl_ps(x, x), _mm_movehl_ps(y, y)) << 2) & dest * 0x1111u;
    }

    // CLIP compares magnitudes as integers; a denormal W counts as the largest denormal.
    static PS2X_VU1_FORCEINLINE uint32_t clipBits(__m128 fs, __m128 ft)
    {
        const __m128i w = _mm_and_si128(_mm_castps_si128(VU1_BC(ft, 3)), _mm_set1_epi32(0x7FFFFFFF));
        const __m128i limit = _mm_max_epi32(w, _mm_set1_epi32(0x007FFFFF));
        const __m128i x = _mm_castps_si128(fs);
        const __m128i plus = _mm_cmpgt_epi32(x, limit);
        const __m128i minus = _mm_cmpgt_epi32(_mm_xor_si128(x, _mm_set1_epi32(static_cast<int>(0x80000000u))), limit);
        const __m128i pairs = _mm_packs_epi32(_mm_unpacklo_epi32(plus, minus), _mm_unpackhi_epi32(plus, minus));
        return static_cast<uint32_t>(_mm_movemask_epi8(_mm_packs_epi16(pairs, pairs))) & 0x3Fu;
    }

    static PS2X_VU1_FORCEINLINE __m128 itof0(__m128 v) { return _mm_cvtepi32_ps(_mm_castps_si128(v)); }
    static PS2X_VU1_FORCEINLINE __m128 itof4(__m128 v) { return _mm_mul_ps(itof0(v), _mm_set1_ps(1.0f / 16.0f)); }
    static PS2X_VU1_FORCEINLINE __m128 itof12(__m128 v) { return _mm_mul_ps(itof0(v), _mm_set1_ps(1.0f / 4096.0f)); }
    static PS2X_VU1_FORCEINLINE __m128 itof15(__m128 v) { return _mm_mul_ps(itof0(v), _mm_set1_ps(1.0f / 32768.0f)); }

    // Truncation with saturation. CVTTPS2DQ gives 0x80000000 for anything out of range, which is wrong only for the
    // positive side: there every bit flips.
    static PS2X_VU1_FORCEINLINE __m128 ftoi0(__m128 v)
    {
        const __m128i over = _mm_castps_si128(_mm_cmpge_ps(v, _mm_set1_ps(2147483648.0f)));
        return _mm_castsi128_ps(_mm_xor_si128(_mm_cvttps_epi32(v), over));
    }
    static PS2X_VU1_FORCEINLINE __m128 ftoi4(__m128 v) { return ftoi0(_mm_mul_ps(v, _mm_set1_ps(16.0f))); }
    static PS2X_VU1_FORCEINLINE __m128 ftoi12(__m128 v) { return ftoi0(_mm_mul_ps(v, _mm_set1_ps(4096.0f))); }
    static PS2X_VU1_FORCEINLINE __m128 ftoi15(__m128 v) { return ftoi0(_mm_mul_ps(v, _mm_set1_ps(32768.0f))); }

    static PS2X_VU1_FORCEINLINE int32_t loadWord(const uint8_t *at)
    {
        int16_t value;
        std::memcpy(&value, at, sizeof(value));
        return value;
    }

    template <int Component>
    static PS2X_VU1_FORCEINLINE int32_t laneWord(__m128 v)
    {
        return static_cast<int16_t>(_mm_extract_epi16(_mm_castps_si128(v), Component * 2));
    }

    static PS2X_VU1_FORCEINLINE __m128 divideByZero(__m128 num, __m128 sign, uint32_t &di)
    {
        di = _mm_comieq_ss(num, _mm_setzero_ps()) ? 0x10u : 0x20u;
        const __m128 r = _mm_or_ps(_mm_and_ps(sign, _mm_castsi128_ps(_mm_set1_epi32(static_cast<int>(0x80000000u)))), _mm_set1_ps(FLT_MAX));
        return VU1_BC(r, 0);
    }

    static PS2X_VU1_FORCEINLINE __m128 divide(__m128 num, __m128 den, uint32_t &di)
    {
        if (_mm_comieq_ss(den, _mm_setzero_ps()))
            return divideByZero(num, _mm_xor_ps(num, den), di);
        di = 0u;
        const __m128 r = _mm_div_ss(num, den);
        return VU1_BC(r, 0);
    }

    // ERCPR: a zero stays as it is.
    static PS2X_VU1_FORCEINLINE __m128 reciprocal(__m128 value)
    {
        const __m128 r = _mm_comieq_ss(value, _mm_setzero_ps()) ? _mm_and_ps(value, _mm_set1_ps(-0.0f)) : _mm_div_ss(_mm_set_ss(1.0f), value);
        return VU1_BC(r, 0);
    }

    static PS2X_VU1_FORCEINLINE __m128 squareRoot(__m128 value, uint32_t &di)
    {
        di = _mm_comilt_ss(value, _mm_setzero_ps()) ? 0x10u : 0u;
        const __m128 r = _mm_sqrt_ss(VU1_ABS(value));
        return VU1_BC(r, 0);
    }

    static PS2X_VU1_FORCEINLINE __m128 divideByRoot(__m128 num, __m128 value, uint32_t &di)
    {
        const __m128 den = _mm_sqrt_ss(VU1_ABS(value));
        if (_mm_comieq_ss(den, _mm_setzero_ps()))
            return divideByZero(num, num, di);
        di = _mm_comilt_ss(value, _mm_setzero_ps()) ? 0x10u : 0u;
        const __m128 r = _mm_div_ss(num, den);
        return VU1_BC(r, 0);
    }

    // ---- XGKICK
    static void submit(VU1Interpreter &vu, const Kick &k, uint8_t *mem)
    {
        const uint8_t *data = mem + k.lo;
        if (k.lo + k.bytes > kProgramDataSize)
        {
            for (uint32_t offset = 0u; offset < k.bytes; offset += 16u)
                std::memcpy(vu.m_xgkick.packet.data() + offset, mem + ((k.lo + offset) & (kProgramDataSize - 1u)), 16u);
            data = vu.m_xgkick.packet.data();
        }
        if (vu.m_activeMemory)
            vu.m_activeMemory->submitGifPacket(GifPathId::Path1, data, k.bytes);
        else if (vu.m_activeGs)
            vu.m_activeGs->processGIFPacket(data, k.bytes);
    }

    // The packet at `lo`, issued at cycle `at`. False when the interpreter would stop on it.
    static PS2X_VU1_NOINLINE bool start(VU1Interpreter &vu, Kick &k, const uint8_t *mem, uint32_t lo, uint32_t at)
    {
        using Pipeline = VU1Interpreter::XgkickPipeline;
        static_cast<void>(vu);
        uint32_t offset = 0u;
        for (bool last = false; !last;)
        {
            if (offset > Pipeline::kBufferSize - 16u)
                return false;
            uint64_t tag = 0u;
            std::memcpy(&tag, mem + ((lo + offset) & (kProgramDataSize - 1u)), sizeof(tag));
            const uint64_t nloop = tag & 0x7FFFu;
            const uint32_t format = static_cast<uint32_t>((tag >> 58) & 3u);
            uint64_t nreg = (tag >> 60) & 0xFu;
            if (nreg == 0u)
                nreg = 16u;
            const uint64_t bytes = 16u + (format == 0u ? nloop * nreg * 16u : format == 1u ? ((nloop * nreg + 1u) & ~1ull) * 8u : nloop * 16u);
            if (bytes > Pipeline::kBufferSize - offset)
                return false;
            offset += static_cast<uint32_t>(bytes);
            last = ((tag >> 15) & 1u) != 0u;
        }
        k.active = true;
        k.live = false;
        k.start = at;
        k.lo = lo;
        k.bytes = offset;
        // One qword every two cycles; the issue cycle counts.
        k.end = at + 2u * (offset / 16u) - 1u;
        k.check = k.end;
        return true;
    }

    static void idle(Kick &k)
    {
        k.active = k.live = false;
        k.check = 0u;
        k.bytes = 0u;
    }

    static void advance(VU1Interpreter &vu, Kick &k, uint32_t at)
    {
        while (k.pos < at && vu.m_xgkick.active)
        {
            vu.progressXgkick();
            ++k.pos;
        }
    }

    // Hands the transfer to the interpreter's own state, as it is at cycle `at`.
    static void goLive(VU1Interpreter &vu, Kick &k, uint32_t at)
    {
        if (!k.live)
        {
            vu.startXgkick(k.lo / 16u);
            k.live = true;
            k.pos = k.start;
            k.check = 0u;
            k.bytes = 0x10000u; // any store may matter from now on
        }
        advance(vu, k, at);
    }

    // Ends the transfer; returns the cycle in which PATH1 became idle.
    static PS2X_VU1_NOINLINE uint32_t finish(VU1Interpreter &vu, Kick &k, uint8_t *mem)
    {
        if (!k.active)
            return 0u;
        if (k.live)
        {
            advance(vu, k, ~0u);
            k.end = k.pos;
        }
        else
            submit(vu, k, mem);
        idle(k);
        return k.end;
    }

    // True once the transfer is over.
    static PS2X_VU1_NOINLINE bool poll(VU1Interpreter &vu, Kick &k, uint8_t *mem, uint32_t at)
    {
        if (!k.active)
            return true;
        if (k.live)
        {
            advance(vu, k, at);
            if (vu.m_xgkick.active)
                return false;
        }
        else if (at < k.end)
            return false;
        else
            submit(vu, k, mem);
        idle(k);
        return true;
    }

    static PS2X_VU1_NOINLINE void touchPacket(VU1Interpreter &vu, Kick &k, uint8_t *mem, uint32_t at)
    {
        if (!k.live && at >= k.end)
        {
            submit(vu, k, mem);
            idle(k);
            return;
        }
        goLive(vu, k, at);
        if (!vu.m_xgkick.active)
            idle(k);
    }

    // Before a store at cycle `at`.
    static PS2X_VU1_FORCEINLINE void touch(VU1Interpreter &vu, Kick &k, uint8_t *mem, uint32_t address, uint32_t at)
    {
        if (((address - k.lo) & (kProgramDataSize - 1u)) < k.bytes)
            touchPacket(vu, k, mem, at);
    }

    // ---- what a generated function reads on entry
    static VU1State &state(VU1Interpreter &vu) { return vu.m_state; }
    static uint32_t clipHistory(const VU1Interpreter &vu) { return vu.m_workingClip; }

    // ---- leaving a generated function
    static bool leave(VU1Interpreter &vu, const Exit &e, const Live &l, Kick &k, uint8_t *mem)
    {
        VU1State &s = vu.m_state;
        uint32_t cyc = l.cyc;
        if (e.end)
            cyc = std::max(cyc, finish(vu, k, mem));
        const uint64_t now = vu.m_cycle + cyc;
        uint32_t events[4] = {l.events[0], l.events[1], l.events[2], l.events[3]};
        const uint32_t newest = e.end ? 0u : (e.flags & 1u) != 0u ? 1u : (e.flags & 2u) != 0u ? 2u : (e.flags & 4u) != 0u ? 3u : 0u;
        if (e.last && l.lastOp != 0u)
            events[newest] = fullEvent((l.lastOp & 0xFu) - 1u, l.lastA, l.lastB, l.lastAcc, l.lastOp >> 4);
        const bool untouched = e.last && l.lastOp == 0u; // no FMAC ran: the flags are still those of the previous program
        const uint32_t current = untouched ? s.status & 0xFu : statusOf(events[0]);
        s.mac = untouched ? s.mac : events[0];
        s.status = (s.status & 0xFC0u) | (l.st << 6) | l.di | current;
        // The history of the clip flags has six bits for each CLIP and a whole value for each FCSET.
        const auto clipBitsOf = [&e](uint32_t age)
        { return ((e.clips >> (age - 1u)) & 1u) == 0u ? 0u : ((e.clips >> (age + 2u)) & 1u) != 0u ? 24u : 6u; };
        const uint32_t clipBitsInFlight = clipBitsOf(1u) + clipBitsOf(2u) + clipBitsOf(3u);
        s.clip = static_cast<uint32_t>(l.clip >> clipBitsInFlight) & 0xFFFFFFu;
        vu.m_workingClip = static_cast<uint32_t>(l.clip) & 0xFFFFFFu;
        s.pc = l.pc;
        vu.m_cycle = now;
        vu.m_viBranchBackupValid = false;
        if (e.end)
            return true;

        vu.m_writeSlots[now & 3u] = {};
        for (uint32_t age = 1u; age <= 3u; ++age)
        {
            auto &slot = vu.m_writeSlots[(now - age) & 3u];
            slot = {e.writes[age - 1u][0], e.writes[age - 1u][1], e.writes[age - 1u][2]};
        }
        uint32_t clipBitsLeft = clipBitsInFlight;
        for (uint32_t age = 3u; age >= 1u; --age)
        {
            const uint32_t bit = 1u << (age - 1u);
            const uint64_t ready = now - age + VU1Interpreter::kFmacLatency;
            if ((e.slow & bit) != 0u)
                vu.noteRegisterWriteVisibleAt(ready);
            if (((e.flags | e.clips) & bit) == 0u)
                continue;
            auto &event = vu.newFlagEvent();
            event = {};
            event.readyCycle = ready;
            if ((e.flags & bit) != 0u)
            {
                event.mac = events[age];
                event.status = statusOf(events[age]);
                event.writesMac = event.writesStatus = true;
            }
            if ((e.clips & bit) != 0u) // an FCSET goes with an FMAC in the same pair
            {
                clipBitsLeft -= clipBitsOf(age);
                event.clip = static_cast<uint32_t>(l.clip >> clipBitsLeft) & 0xFFFFFFu;
                event.writesClip = true;
            }
        }
        if (e.divide != 0)
        {
            vu.m_fdiv = {};
            vu.m_fdiv.valid = true;
            vu.m_fdiv.readyCycle = now + static_cast<uint32_t>(e.divide);
            vu.m_fdiv.value = l.qp;
            vu.m_fdiv.statusDi = l.dp;
        }
        if (e.power != 0)
        {
            vu.m_efu[0] = {};
            vu.m_efu[0].valid = true;
            vu.m_efu[0].readyCycle = now + static_cast<uint32_t>(e.power);
            vu.m_efu[0].value = l.pp;
            vu.m_efuValidMask = 1u;
            vu.m_efuResourceReady = vu.m_efu[0].readyCycle - 1u;
        }
        vu.recomputeNextEvent();
        if (e.branchVi != 0u)
        {
            vu.m_viBranchBackupReg = e.branchVi;
            vu.m_viBranchBackupValue = l.branchViValue;
            vu.m_viBranchBackupValid = true;
        }
        if (e.pend)
        {
            s.branchPending = true;
            s.branchTarget = l.target;
            s.branchDelay = 0u;
        }
        if (k.active)
        {
            goLive(vu, k, cyc);
            idle(k);
        }
        return false;
    }

    // Conditions under which a generated function can be entered: nothing in flight, and the sticky status bits an FMAC can
    // set already set, so that no instruction has to keep them. When nothing in micro memory reads the status register nobody
    // can tell, and the bits may be as they are: some of them take minutes to come, or do not come at all.
    static bool canEnter(const VU1Interpreter &vu, bool statusIsRead)
    {
        const VU1State &s = vu.m_state;
        return !vu.m_stopRequested && !vu.m_fdiv.valid && !vu.m_xgkick.active && vu.m_flagHead == vu.m_flagTail &&
               vu.m_cycle >= vu.m_registerWriteHorizon && !vu.m_viBranchBackupValid && !s.branchPending && !s.ebit && !s.haltAfterDelaySlot &&
               (vu.m_efuValidMask | vu.m_vfWriteValidMask | vu.m_viWriteValidMask | vu.m_accWriteValidMask) == 0u &&
               (!statusIsRead || (s.status & 0x3C0u) == 0x3C0u);
    }

    // Runs the program from the current PC. True when it ended; otherwise the interpreter goes on from the state left behind.
    static bool run(VU1Interpreter &vu, const VU1TranslatedProgram &program, uint8_t *vuData, uint32_t cycles)
    {
        const unsigned control = _mm_getcsr();
        _mm_setcsr(control | 0x8040u); // flush-to-zero, denormals-are-zero; run() has selected truncation
        const bool ended = program.run(vu, vuData, cycles - program.reach);
        _mm_setcsr(control);
        return ended;
    }
};

using VU1Program = VU1FmacOps::Program;

#endif // PS2X_VU1_TRANSLATED
#endif // PS2_VU1_PROGRAM_H
