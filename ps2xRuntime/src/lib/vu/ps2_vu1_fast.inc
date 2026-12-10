// Fixed-schedule execution of translated blocks. Included inside struct VU1FmacOps (ps2_vu1_ops.h).
//
// VU1FmacOps::issue() works out at run time, pair by pair, how long each pair waits and which MAC/status events are
// still in flight. For a straight block entered with nothing pending that it reads, all of that is a function of the
// instruction words alone, so it is computed here at compile time (the idea of PCSX2's microVU first pass) and the
// generated code only does the arithmetic. The state left behind is the one the pair-by-pair path would leave, so the
// two can follow each other freely. Blocks with anything not covered here (XGKICK, EFU, E/D/T bits, FSSET, FCSET,
// a branch anywhere but next to last) stay on the pair-by-pair path.

template <size_t N>
struct FastPlan
{
    bool eligible = false;
    bool endsInBranch = false;
    bool needsIdleDivide = false;             // waits for, or starts, a divide before starting one itself
    uint32_t total = 0;                       // cycles from the issue of the first pair to the end of the block
    uint32_t horizon = 0;                     // cycle at which the last register write lands; 0 with no writes
    uint64_t viClear = 0;                     // VI registers with a one-cycle write in the block
    std::array<uint32_t, N> issue{};          // cycle at which each pair issues, from the start of the block
    std::array<bool, N> flagsLive{};          // the FMAC flag event of the pair can be observed
    std::array<bool, N> recordsBranchVi{};    // the next pair may read the old value of the VI this one writes
    std::array<std::array<uint64_t, 3>, 3> entryReads{}; // [d]: lanes that must not have been written d+1 cycles ago
    std::array<std::array<uint64_t, 3>, 3> exitWrites{}; // [d]: lanes written d+1 cycles before the end
};

template <size_t N>
static constexpr FastPlan<N> planBlock(const std::array<DecodedInstructionPair, N> &pairs, uint32_t pc)
{
    FastPlan<N> plan{};
    if (pc + 8u * N >= kProgramCodeSize)
        return plan;

    // Longest possible block: every pair waits for a 13-cycle divide.
    std::array<std::array<uint64_t, 3>, N * 14u + 4u> issued{};
    uint32_t cycle = 0;
    uint32_t divideReady = 0;
    bool divideStarted = false;
    for (size_t i = 0; i < N; ++i)
    {
        const DecodedInstructionPair &d = pairs[i];
        const uint32_t lowerHigh = (d.lower >> 25) & 0x7Fu;
        const InstructionUsage &lower = d.lowerUsage;
        if (d.reserved || d.endOrHaltBit)
            return plan;
        if (!d.iBit)
        {
            if (lower.pipeline == PipelineXgkick || lower.pipeline == PipelineEfu || lower.waitP ||
                lowerHigh == 0x11u || lowerHigh == 0x15u)
                return plan;
            if (lower.pipeline == PipelineBranch)
            {
                if (i + 2u != N)
                    return plan;
                plan.endsInBranch = true;
            }
        }

        uint32_t wait = 0;
        for (uint32_t distance = 1; distance <= 3u && distance <= cycle; ++distance)
        {
            for (uint32_t word = 0; word < 3u; ++word)
            {
                if ((d.readLanes[word] & issued[cycle - distance][word]) != 0u && wait < 4u - distance)
                    wait = 4u - distance;
            }
        }
        cycle += wait;

        const bool usesDivider = !d.iBit && (lower.pipeline == PipelineFdiv || lower.waitQ);
        if (usesDivider)
        {
            if (!divideStarted)
                plan.needsIdleDivide = true;
            else if (divideReady > cycle)
                cycle = divideReady;
            if (lower.pipeline == PipelineFdiv)
            {
                divideStarted = true;
                divideReady = cycle + lower.latency;
            }
        }

        plan.issue[i] = cycle;
        for (uint32_t distance = 0; distance < 3u; ++distance)
        {
            // An entry write d + 1 cycles old still blocks a pair that issues less than 3 - d cycles in.
            if (cycle + distance < 3u)
            {
                for (uint32_t word = 0; word < 3u; ++word)
                    plan.entryReads[distance][word] |= d.readLanes[word];
            }
        }
        if (d.viClearMask != 0u)
        {
            plan.viClear |= d.viClearMask;
            for (uint32_t back = 1; back <= 3u && back <= cycle; ++back)
                issued[cycle - back][2] &= ~static_cast<uint64_t>(d.viClearMask);
        }
        issued[cycle] = d.writeLanes;
        if (d.writesVf || (d.viWriteReg != 0u && d.viWriteLatency > 1u))
        {
            const uint32_t latency = d.writesVf ? kFmacLatency : d.viWriteLatency;
            if (cycle + latency > plan.horizon)
                plan.horizon = cycle + latency;
        }
        if (!d.iBit && d.viWriteReg != 0u && lower.delaysNextBranchRead)
            plan.recordsBranchVi[i] = i + 1u == N || (!pairs[i + 1u].iBit && pairs[i + 1u].lowerUsage.pipeline == PipelineBranch);
        ++cycle;
    }
    plan.total = cycle;
    for (uint32_t distance = 0; distance < 3u && distance < cycle; ++distance)
        plan.exitWrites[distance] = issued[cycle - 1u - distance];

    // A MAC/status event matters when some reader sees it as the newest one, or when it is the newest visible one at
    // the end of the block or still in flight then. The others only contribute sticky bits, which are carried to the
    // next event that matters.
    const auto writesFlags = [&pairs](size_t i)
    { return !pairs[i].upperNop && pairs[i].fmacValid && pairs[i].fmacDest != 0u; };
    const auto markNewestBefore = [&](uint32_t at)
    {
        for (size_t i = N; i-- > 0u;)
        {
            if (writesFlags(i) && plan.issue[i] + kFmacLatency <= at)
            {
                plan.flagsLive[i] = true;
                return;
            }
        }
    };
    for (size_t i = 0; i < N; ++i)
    {
        if (pairs[i].readsFlags)
            markNewestBefore(plan.issue[i]);
        if (writesFlags(i) && plan.issue[i] + kFmacLatency > plan.total)
            plan.flagsLive[i] = true;
    }
    markNewestBefore(plan.total);

    plan.eligible = true;
    return plan;
}

template <uint32_t Pc, uint64_t... Words>
struct FastCode
{
    static constexpr size_t kCount = sizeof...(Words);
    static constexpr std::array<DecodedInstructionPair, kCount> kPairs{
        decodePair(static_cast<uint32_t>(Words), static_cast<uint32_t>(Words >> 32), false)...};
    static constexpr FastPlan<kCount> kPlan = planBlock(kPairs, Pc);
    static constexpr std::array<uint64_t, kCount> kWords{Words...};
};

// The upper half. `carry` holds the sticky bits of the events that were not materialised.
template <class Code, size_t I>
static PS2X_VU1_FORCEINLINE void fastUpper(VU1Interpreter &vu, uint32_t &carry)
{
    constexpr uint64_t word = Code::kWords[I];
    const DecodedInstructionPair &decoded =
        PairConst<static_cast<uint32_t>(word >> 32), static_cast<uint32_t>(word)>::value;
    if constexpr (Code::kPairs[I].fmacValid)
    {
        FmacOut out;
        if (fmacCompute(static_cast<FmacOp>(decoded.fmacOp), fmacLeft(vu, decoded), fmacRight(vu, decoded),
                        vu.m_state.acc, decoded.fmacDest, out))
        {
            if constexpr (Code::kPairs[I].fmacDest != 0u)
            {
                const uint32_t status = (out.zeros != 0u ? 1u : 0u) | (out.negative != 0u ? 2u : 0u);
                if constexpr (Code::kPlan.flagsLive[I])
                {
                    vu.pushFmacFlags(decoded.fmacDest, fmacMac(out), status, out.extraSticky | carry);
                    carry = 0u;
                }
                else
                    carry |= status | out.extraSticky;
            }
            vuStoreMaskedReg(decoded.fmacToAcc ? vu.m_state.acc : vu.m_state.vf[decoded.fmacFd], out.res, decoded.fmacDest);
            return;
        }
    }
    // Upper NOP (op >= 0x3C, selector 0x2F/0x30): execUpper does nothing and flags nothing; ~30 % of the uppers.
    constexpr uint32_t upperWord = static_cast<uint32_t>(word >> 32);
    if constexpr ((upperWord & 0x3Fu) >= 0x3Cu &&
                  (((upperWord & 0x3u) | ((upperWord >> 4) & 0x7Cu)) == 0x2Fu ||
                   ((upperWord & 0x3u) | ((upperWord >> 4) & 0x7Cu)) == 0x30u))
    {
        return;
    }
    // MAX/MINI, ABS, ITOF/FTOI and CLIP: same results as execUpper (which normalises both operands up front), with
    // only the operands each of them reads. None of them produces a MAC/status event.
    {
        constexpr uint32_t op = upperWord & 0x3Fu;
        constexpr uint32_t special = (upperWord & 0x3u) | ((upperWord >> 4) & 0x7Cu);
        constexpr uint8_t fs = static_cast<uint8_t>((upperWord >> 11) & 0x1Fu);
        constexpr uint8_t ft = static_cast<uint8_t>((upperWord >> 16) & 0x1Fu);
        constexpr uint8_t fd = static_cast<uint8_t>((upperWord >> 6) & 0x1Fu);
        constexpr uint8_t dest = static_cast<uint8_t>((upperWord >> 21) & 0xFu);
        constexpr bool maxMini = (op >= 0x10u && op <= 0x17u) || op == 0x1Du || op == 0x1Fu || op == 0x2Bu || op == 0x2Fu;
        constexpr bool isSpecial = op >= 0x3Cu;
        constexpr bool convert = isSpecial && special >= 0x10u && special <= 0x17u;
        constexpr bool absOp = isSpecial && special == 0x1Du;
        constexpr bool clipOp = isSpecial && special == 0x1Fu;
        if constexpr (maxMini || convert || absOp)
        {
            __m128 result;
            float *target = vu.m_state.vf[maxMini ? fd : ft];
            if constexpr (maxMini)
            {
                const __m128 vs = vuNormalizeFour(_mm_loadu_ps(vu.m_state.vf[fs]));
                __m128 other;
                if constexpr (op == 0x1Du || op == 0x1Fu)
                    other = _mm_set1_ps(vuNormalizeScalar(vu.m_state.i));
                else if constexpr (op == 0x2Bu || op == 0x2Fu)
                    other = vuNormalizeFour(_mm_loadu_ps(vu.m_state.vf[ft]));
                else
                    other = _mm_set1_ps(vuNormalizeScalar(vu.m_state.vf[ft][op & 3u]));
                constexpr bool isMax = (op >= 0x10u && op <= 0x13u) || op == 0x1Du || op == 0x2Bu;
                // (a > b) ? a : b and (a < b) ? a : b are exactly what MAXPS and MINPS compute.
                result = isMax ? _mm_max_ps(vs, other) : _mm_min_ps(vs, other);
            }
            else if constexpr (absOp)
            {
                const __m128 vs = vuNormalizeFour(_mm_loadu_ps(vu.m_state.vf[fs]));
                result = _mm_and_ps(vs, _mm_castsi128_ps(_mm_set1_epi32(0x7FFFFFFF)));
            }
            else if constexpr (special < 0x14u) // ITOF0/4/12/15: the raw words, not normalised
            {
                constexpr float scale = special == 0x10u ? 1.0f : special == 0x11u ? 1.0f / 16.0f
                                                         : special == 0x12u        ? 1.0f / 4096.0f
                                                                                   : 1.0f / 32768.0f;
                result = _mm_mul_ps(_mm_cvtepi32_ps(_mm_loadu_si128(reinterpret_cast<const __m128i *>(vu.m_state.vf[fs]))),
                                    _mm_set1_ps(scale));
            }
            else // FTOI0/4/12/15: truncate the scaled value, saturating
            {
                constexpr float scale = special == 0x14u ? 1.0f : special == 0x15u ? 16.0f
                                                         : special == 0x16u        ? 4096.0f
                                                                                   : 32768.0f;
                const __m128 scaled = _mm_mul_ps(vuNormalizeFour(_mm_loadu_ps(vu.m_state.vf[fs])), _mm_set1_ps(scale));
                __m128i converted = _mm_cvttps_epi32(scaled); // 0x80000000 below range, which is the right answer
                const __m128i over = _mm_castps_si128(_mm_cmpge_ps(scaled, _mm_set1_ps(2147483648.0f)));
                converted = _mm_or_si128(_mm_andnot_si128(over, converted), _mm_and_si128(over, _mm_set1_epi32(0x7FFFFFFF)));
                result = _mm_castsi128_ps(converted);
            }
            vuStoreMaskedReg(target, result, dest);
            return;
        }
        else if constexpr (clipOp)
        {
            uint32_t wBits = 0u;
            std::memcpy(&wBits, &vu.m_state.vf[ft][3], sizeof(wBits));
            const int32_t limit = (wBits & 0x7F800000u) != 0u ? static_cast<int32_t>(wBits & 0x7FFFFFFFu) : 0x007FFFFF;
            uint32_t flags = 0u;
            for (uint32_t axis = 0; axis < 3u; ++axis)
            {
                uint32_t bits = 0u;
                std::memcpy(&bits, &vu.m_state.vf[fs][axis], sizeof(bits));
                int32_t plus = 0;
                int32_t minus = 0;
                const uint32_t minusBits = bits ^ 0x80000000u;
                std::memcpy(&plus, &bits, sizeof(plus));
                std::memcpy(&minus, &minusBits, sizeof(minus));
                if (plus > limit)
                    flags |= 1u << (axis * 2u);
                if (minus > limit)
                    flags |= 2u << (axis * 2u);
            }
            vu.queueClip(flags);
            return;
        }
    }
    // Everything else, and the lanes the fast arithmetic cannot do exactly. An event pushed here takes the carry.
    const uint32_t tail = vu.m_flagTail;
    vu.execUpper(decoded.upper);
    if (carry != 0u && vu.m_flagTail != tail)
    {
        auto &event = vu.m_flagRing[(vu.m_flagTail - 1u) & (VU1Interpreter::kFlagRingSize - 1u)];
        if (event.writesStatus)
        {
            event.extraSticky = static_cast<uint8_t>(event.extraSticky | carry);
            carry = 0u;
        }
    }
}

template <class Code, uint32_t Pc, size_t I>
static PS2X_VU1_FORCEINLINE void fastPair(VU1Interpreter &vu, const BlockCtx &c, uint64_t base, uint32_t &carry)
{
    constexpr uint64_t word = Code::kWords[I];
    const DecodedInstructionPair &decoded =
        PairConst<static_cast<uint32_t>(word >> 32), static_cast<uint32_t>(word)>::value;

    vu.m_cycle = base + Code::kPlan.issue[I];
    if (vu.m_cycle >= vu.m_nextEvent) // only a divide can be pending
        vu.commitReadyPipelines();
    if constexpr (Code::kPairs[I].readsFlags)
        vu.syncFlags(vu.m_cycle);

    constexpr uint8_t writtenVi = Code::kPairs[I].viWriteReg;
    int32_t oldVi = 0;
    if constexpr (Code::kPlan.recordsBranchVi[I])
        oldVi = vu.m_state.vi[writtenVi];

    constexpr bool iBit = Code::kPairs[I].iBit;
    constexpr uint8_t shadowReg = (iBit || Code::kPairs[I].lowerNop) ? 0u : Code::kPairs[I].upperVfShadowReg;
    float oldVf[4];
    if constexpr (shadowReg != 0u)
        std::memcpy(oldVf, vu.m_state.vf[shadowReg], sizeof(oldVf));
    if constexpr (!Code::kPairs[I].upperNop)
        fastUpper<Code, I>(vu, carry);
    if constexpr (iBit)
    {
        float immediate = 0.0f;
        std::memcpy(&immediate, &decoded.lower, sizeof(immediate));
        vu.m_state.i = vu.normalizeOperand(immediate);
    }
    else if constexpr (!Code::kPairs[I].lowerNop)
    {
        float upperVf[4];
        if constexpr (shadowReg != 0u)
        {
            std::memcpy(upperVf, vu.m_state.vf[shadowReg], sizeof(upperVf));
            std::memcpy(vu.m_state.vf[shadowReg], oldVf, sizeof(oldVf));
        }
        if constexpr (Code::kPairs[I].lowerUsage.pipeline == PipelineBranch)
            vu.m_state.pc = Pc + 8u * static_cast<uint32_t>(I);
        if (!lowerHot(vu, decoded.lower, c.vuData, kProgramDataSize))
            vu.execLower(decoded.lower, c.vuData, kProgramDataSize, *c.gs, c.memory, decoded.upper);
        if constexpr (shadowReg != 0u)
            std::memcpy(vu.m_state.vf[shadowReg], upperVf, sizeof(upperVf));
    }

    // The backup a pair leaves is only seen by the one right after it.
    if constexpr (I == 0u)
        vu.m_viBranchBackupValid = false;
    else if constexpr (Code::kPlan.recordsBranchVi[I - 1u])
        vu.m_viBranchBackupValid = false;
    // A load's value is stored right away: whoever reads it waits for it either way.
    if constexpr (writtenVi != 0u)
        vu.m_state.vi[writtenVi] = static_cast<int16_t>(vu.m_state.vi[writtenVi]);
    if constexpr (Code::kPlan.recordsBranchVi[I])
        vu.recordViWriteForBranch(writtenVi, oldVi);

    _mm_storeu_ps(vu.m_state.vf[0], _mm_set_ps(1.0f, 0.0f, 0.0f, 0.0f));
    vu.m_state.vi[0] = 0;
}

template <class Code, uint32_t Pc, size_t... I>
static PS2X_VU1_FORCEINLINE void fastPairs(VU1Interpreter &vu, const BlockCtx &c, uint64_t base, std::index_sequence<I...>)
{
    uint32_t carry = 0u;
    (fastPair<Code, Pc, I>(vu, c, base, carry), ...);
}

// Words are the pairs of the block as they are in micro memory (lower | upper << 32). Returns false, with nothing
// changed, when the block has to go pair by pair.
template <uint32_t Pc, uint64_t... Words>
static PS2X_VU1_FORCEINLINE bool fastBlock(VU1Interpreter &vu, const BlockCtx &c)
{
    using Code = FastCode<Pc, Words...>;
    if constexpr (!Code::kPlan.eligible)
    {
        static_cast<void>(vu);
        static_cast<void>(c);
        return false;
    }
    else
    {
        const uint64_t base = vu.m_cycle;
        // Entry guard: nothing pending but possibly a divide, no write in flight to what the first pairs read, and
        // the whole block fits before the cycle budget's end.
        if (base + Code::kPlan.total > c.endCycle || !vu.m_floatFmacOk || vu.m_stopRequested || vu.m_xgkick.active ||
            vu.m_state.branchPending || vu.m_state.ebit || vu.m_state.haltAfterDelaySlot ||
            (vu.m_efuValidMask | vu.m_vfWriteValidMask | vu.m_viWriteValidMask | vu.m_accWriteValidMask) != 0u)
            return false;
        if constexpr (Code::kPlan.needsIdleDivide)
        {
            if (vu.m_fdiv.valid)
                return false;
        }
        uint64_t blocked = 0u;
        for (uint32_t distance = 0; distance < 3u; ++distance)
        {
            const auto &slot = vu.m_writeSlots[(base - 1u - distance) & 3u];
            for (uint32_t word = 0; word < 3u; ++word)
                blocked |= slot[word] & Code::kPlan.entryReads[distance][word];
        }
        if (blocked != 0u)
            return false;

        fastPairs<Code, Pc>(vu, c, base, std::make_index_sequence<Code::kCount>{});

        const uint64_t end = base + Code::kPlan.total;
        for (uint32_t distance = 0; distance < 3u; ++distance)
        {
            if (distance < Code::kPlan.total)
                vu.m_writeSlots[(end - 1u - distance) & 3u] = Code::kPlan.exitWrites[distance];
            else
                vu.m_writeSlots[(end - 1u - distance) & 3u][2] &= ~Code::kPlan.viClear;
        }
        if constexpr (Code::kPlan.horizon != 0u)
            vu.noteRegisterWriteVisibleAt(base + Code::kPlan.horizon);

        vu.m_state.pc = Pc + 8u * static_cast<uint32_t>(Code::kCount);
        if constexpr (Code::kPlan.endsInBranch)
        {
            if (vu.m_state.branchPending)
            {
                vu.m_state.pc = vu.m_state.branchTarget & vu.microAddressMask();
                vu.m_state.branchPending = false;
                vu.m_state.branchDelay = 0u;
            }
        }
        vu.m_cycle = end;
        if (vu.m_cycle >= vu.m_nextEvent)
            vu.commitReadyPipelines();
        return true;
    }
}
