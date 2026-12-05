#ifndef PS2_VU1_H
#define PS2_VU1_H

#include <array>
#include <cstdint>

class GS;
class PS2Memory;
struct VU1FmacOps;

struct VU1State
{
    float vf[32][4];
    int32_t vi[16];
    float acc[4];
    float q;
    float p;
    float i;
    uint32_t r;
    uint32_t pc;
    uint32_t mac;
    uint32_t clip;
    uint32_t status;
    uint64_t cycles;
    bool ebit;
    bool haltAfterDelaySlot;
    bool dBitEnabled;
    bool tBitEnabled;
    bool stoppedByD;
    bool stoppedByT;
    uint32_t top;  // VIF TOP visible to XTOP
    uint32_t itop; // VIF ITOP visible to XITOP

    bool branchPending;
    uint32_t branchTarget;
    uint32_t branchDelay;
};

class VU1Interpreter
{
public:
    enum class Unit : uint8_t
    {
        VU0,
        VU1
    };

    explicit VU1Interpreter(Unit unit = Unit::VU1);

    void reset();

    void execute(uint8_t *vuCode, uint32_t codeSize,
                 uint8_t *vuData, uint32_t dataSize,
                 GS &gs, PS2Memory *memory = nullptr,
                 uint32_t startPC = 0, uint32_t top = 0, uint32_t itop = 0,
                 uint32_t maxCycles = 65536);

    void resume(uint8_t *vuCode, uint32_t codeSize,
                uint8_t *vuData, uint32_t dataSize,
                GS &gs, PS2Memory *memory = nullptr,
                uint32_t top = 0, uint32_t itop = 0, uint32_t maxCycles = 65536);

    VU1State &state() { return m_state; }
    const VU1State &state() const { return m_state; }

    // Number of cycles at the end of a run budget during which VF/ACC results are held in the write
    // pipelines instead of being stored at issue (see kPipelinedWriteWindow). 0 stores every result at
    // issue, a huge value keeps all of them in the pipelines; tests use both to compare the two models.
    void setPipelinedWriteWindow(uint32_t cycles) { m_pipelinedWriteWindow = cycles; }

private:
    friend struct VU1FmacOps;

    enum Pipeline : uint8_t
    {
        PipelineNone = 0,
        PipelineFmac,
        PipelineLsu,
        PipelineFdiv,
        PipelineEfu,
        PipelineIalu,
        PipelineBranch,
        PipelineXgkick
    };

    struct VfAccess
    {
        uint8_t reg = 0;
        uint8_t lanes = 0;
    };

    struct InstructionUsage
    {
        std::array<VfAccess, 2> vfRead{};
        VfAccess vfWrite{};
        uint8_t vfReadCount = 0;
        uint16_t viRead = 0;
        uint16_t viWrite = 0;
        uint8_t accRead = 0;
        uint8_t accWrite = 0;
        uint8_t latency = 0;
        uint8_t vfLatency = 0;
        uint8_t viLatency = 0;
        Pipeline pipeline = PipelineNone;
        bool waitQ = false;
        bool waitP = false;
        bool readsClip = false;
        bool writesClip = false;
        bool delaysNextBranchRead = false;
        bool reserved = false;
    };

    struct DecodedInstructionPair
    {
        uint32_t lower = 0;
        uint32_t upper = 0;
        InstructionUsage lowerUsage{};
        InstructionUsage upperUsage{};
        bool iBit = false;
        bool eBit = false;
        bool mBit = false;
        bool dBit = false;
        bool tBit = false;
        uint8_t upperVfShadowReg = 0;
        uint8_t suppressedLowerVf = 0;
        // VI register the lower half writes (0 = none) and the latency of that write. One-cycle writes are
        // stored at issue (no reader can tell the difference), longer ones go through the VI write pipeline.
        uint8_t viWriteReg = 0;
        uint8_t viWriteLatency = 0;
        // The lower half reads MAC, status or clip, so the lazily applied flag events have to be up to date.
        bool readsFlags = false;
        // The upper half is a plain FMAC (ADD/SUB/MUL/MADD/MSUB with a VF, broadcast, Q or I operand, writing a VF
        // or ACC): the fields the FMAC executor of the pair loop (VU1FmacOps) needs. fmacValid false means the
        // general executor runs it.
        bool fmacValid = false;
        bool fmacToAcc = false;
        uint8_t fmacOp = 0;  // FmacOp
        uint8_t fmacSrc = 0; // 0-3: the broadcast field of VFt, otherwise one of the kFmacSrc values
        uint8_t fmacFs = 0;
        uint8_t fmacFt = 0;
        uint8_t fmacFd = 0;
        uint8_t fmacDest = 0;
        // Register hazard summary of the pair (both halves merged). Words 0 and 1 hold one bit per lane
        // (bit reg * 4 + component of VF0-15 / VF16-31, x being component 0), word 2 holds the VI registers
        // (bit reg). readLanes are the registers the pair reads; writeLanes are the ones it writes with a
        // result that takes kFmacLatency cycles to become visible (every VF write and the VI loads).
        std::array<uint64_t, 3> readLanes{};
        std::array<uint64_t, 3> writeLanes{};
        // VI registers written with a one-cycle latency: such a write cancels an older write still in flight.
        uint16_t viClearMask = 0;
        bool writesVf = false;
        // Conditions that depend on pipeline occupancy rather than on register readiness (divide, EFU,
        // XGKICK, WAITQ/WAITP).
        bool needsSpecialReadyCheck = false;
        // Either half is a reserved encoding (the run stops there).
        bool reserved = false;
        // Halves that execute nothing: the VU NOP forms. lowerNop is never set for a pair whose lower word is the
        // I-bit immediate.
        bool upperNop = false;
        bool lowerNop = false;
        // The E, D or T bit is set: the end-of-program / halt bookkeeping has to look at this pair.
        bool endOrHaltBit = false;
    };

    // One MAC/status/clip update of an FMAC, CLIP, FSSET or FCSET instruction. Every such update becomes
    // visible exactly kFmacLatency cycles after it issued, so the events are kept in issue order (which is
    // also visibility order) and applied lazily: when an instruction reads the flags, when a divide result
    // lands (it also touches the status register), and when a run ends.
    struct FlagEvent
    {
        uint64_t readyCycle = 0; // issue cycle + kFmacLatency
        uint32_t mac = 0;
        uint32_t status = 0;
        uint32_t clip = 0;
        uint8_t extraSticky = 0;
        bool writesMac = false;
        bool writesStatus = false;
        bool writesSticky = false;
        bool writesClip = false;
    };

    struct ScalarPipelineEntry
    {
        uint64_t readyCycle = 0;
        float value = 0.0f;
        uint32_t statusDi = 0;
        bool valid = false;
    };

    struct PendingVfWrite
    {
        uint64_t readyCycle = 0;
        uint64_t sequence = 0;
        std::array<float, 4> value{};
        uint8_t reg = 0;
        uint8_t laneMask = 0;
        bool valid = false;
    };

    struct PendingViWrite
    {
        uint64_t readyCycle = 0;
        uint64_t sequence = 0;
        int32_t value = 0;
        uint8_t reg = 0;
        bool valid = false;
    };

    struct PendingAccWrite
    {
        uint64_t readyCycle = 0;
        uint64_t sequence = 0;
        std::array<float, 4> value{};
        uint8_t laneMask = 0;
        bool valid = false;
    };

    struct XgkickPipeline
    {
        static constexpr uint32_t kBufferSize = 0x10000u;
        std::array<uint8_t, kBufferSize> packet{};
        uint32_t sourceAddress = 0;
        uint32_t totalBytes = 0;
        uint32_t copiedBytes = 0;
        uint32_t currentTagEnd = 0;
        uint32_t cycleCredit = 0;
        uint64_t issueCycle = 0;
        bool active = false;
        bool currentTagEop = false;
    };

    static constexpr uint32_t kFmacLatency = 4u;
    static constexpr uint8_t kFmacSrcQ = 4u;
    static constexpr uint8_t kFmacSrcI = 5u;
    static constexpr uint8_t kFmacSrcVector = 6u;
    static constexpr uint32_t kAccForwardLatency = 1u;
    // Capacity of the flag event ring (a power of two). A full ring is drained of the events that already
    // became visible; at most two events issue per cycle and each waits kFmacLatency cycles, so there is
    // always room afterwards.
    static constexpr uint32_t kFlagRingSize = 64u;
    static constexpr uint32_t kMaxPendingVfWrites = 16u;
    static constexpr uint32_t kMaxPendingViWrites = 8u;
    static constexpr uint32_t kMaxPendingAccWrites = 8u;
    static constexpr uint32_t kMaxDecodedPairs = 0x4000u / 8u;
    // Commit calendar: bucket (readyCycle & (kCalendarSize - 1)) holds, per pipeline, the bitmask of
    // entries that become visible at that cycle. Every latency is far below kCalendarSize, so a bucket
    // never mixes two cycles; each cycle commits exactly its own bucket instead of scanning every entry
    // that is in flight.
    static constexpr uint32_t kCalendarSize = 64u;
    // VF/ACC writes are normally stored the moment their instruction executes (see
    // m_registerWriteHorizon). In the last kPipelinedWriteWindow cycles of a run() budget they are instead
    // held in the write pipelines until their visibility cycle, so a run that stops on its budget leaves the
    // register file showing exactly the results that are architecturally visible at that cycle. The window
    // only has to exceed the longest VF/ACC write latency (4 cycles).
    static constexpr uint32_t kPipelinedWriteWindow = 16u;

    struct CalendarBucket
    {
        uint16_t vf = 0u;
        uint8_t vi = 0u;
        uint8_t acc = 0u;
    };

    Unit m_unit;
    VU1State m_state;
    std::array<DecodedInstructionPair, kMaxDecodedPairs> m_decodedCodeCache{};
    const uint8_t *m_cachedVuCode = nullptr;
    const PS2Memory *m_cachedMemory = nullptr;
    uint32_t m_cachedCodeSize = 0;
    uint64_t m_cachedCodeGeneration = 0;
    bool m_decodedCodeCacheValid = false;

    std::array<FlagEvent, kFlagRingSize> m_flagRing{};
    // Ring cursors (they only grow; the slot is the cursor modulo kFlagRingSize). Events in
    // [m_flagHead, m_flagTail) have been issued but not yet applied to the architectural flags.
    uint32_t m_flagHead = 0u;
    uint32_t m_flagTail = 0u;
    ScalarPipelineEntry m_fdiv{};
    std::array<ScalarPipelineEntry, 2> m_efu{};
    std::array<PendingVfWrite, kMaxPendingVfWrites> m_vfWritePipeline{};
    std::array<PendingViWrite, kMaxPendingViWrites> m_viWritePipeline{};
    std::array<PendingAccWrite, kMaxPendingAccWrites> m_accWritePipeline{};
    // Occupancy bitmasks (bit n set == entry n of the matching pipeline is valid). They mirror the
    // per-entry `valid` flags so the per-cycle commit only visits entries that are in flight.
    uint32_t m_vfWriteValidMask = 0u;
    uint32_t m_viWriteValidMask = 0u;
    uint32_t m_accWriteValidMask = 0u;
    uint32_t m_efuValidMask = 0u;
    std::array<CalendarBucket, kCalendarSize> m_calendar{};
    // Outside the pipelined-write window, VF and ACC results are stored into the register file as soon
    // as their instruction executes. The delay a real VU1 has before they become visible is modelled by
    // the register boards below: a reader waits for them before it can execute, so it never sees a register
    // between issue and ready. This is the last cycle at which any such result becomes visible; the
    // pipelines count as busy until then (flushPipelines), which keeps the cycle count of a finished
    // program exactly what the write pipelines produce.
    uint64_t m_registerWriteHorizon = 0;
    uint32_t m_pipelinedWriteWindow = kPipelinedWriteWindow;
    // True while a run executes with truncating arithmetic and denormals kept, the conditions under which the
    // float-domain FMAC classification (VU1FmacOps) reproduces the exact one.
    bool m_floatFmacOk = false;
    // Storage for pairs decoded on the fly (untracked code or unaligned PC).
    DecodedInstructionPair m_fetchedPair{};
    XgkickPipeline m_xgkick{};
    // Register writes in flight, by the cycle in which they issued: slot (cycle & 3) holds the lanes written by
    // the pair that issued in that cycle (see DecodedInstructionPair::readLanes for the bit layout; a cycle in
    // which nothing issued leaves its slot empty). A write becomes visible kFmacLatency (4) cycles after it
    // issued, so a pair issuing at cycle t looks at the slots of cycles t-1 (3 cycles left until the write is
    // visible), t-2 (2 left) and t-3 (1 left); the slot of cycle t still holds the writes of cycle t-4, which
    // are visible already, until the pair issuing now replaces them. ACC results and one-cycle VI writes are
    // visible to the next pair and are not tracked.
    std::array<std::array<uint64_t, 3>, 4> m_writeSlots{};
    std::array<std::array<uint64_t, 4>, 32> m_vfLatestWrite{};
    std::array<uint64_t, 16> m_viLatestWrite{};
    std::array<uint64_t, 4> m_accLatestWrite{};

    uint64_t m_cycle = 0;
    // First cycle at which a pipeline entry (VF/VI/ACC write, divide or EFU result) becomes visible; the
    // per-cycle commit only runs once m_cycle reaches it. UINT64_MAX when nothing is in flight.
    uint64_t m_nextEvent = ~0ull;
    uint64_t m_nextWriteSequence = 0;
    uint64_t m_efuResourceReady = 0;
    uint32_t m_workingClip = 0;
    int32_t m_viBranchBackupValue = 0;
    uint8_t m_viBranchBackupReg = 0;
    bool m_viBranchBackupValid = false;
    uint8_t *m_activeVuData = nullptr;
    uint32_t m_activeVuDataSize = 0;
    GS *m_activeGs = nullptr;
    PS2Memory *m_activeMemory = nullptr;
    bool m_stopRequested = false;
    bool m_pendingHaltD = false;
    bool m_pendingHaltT = false;

    void run(uint8_t *vuCode, uint32_t codeSize,
             uint8_t *vuData, uint32_t dataSize,
             GS &gs, PS2Memory *memory, uint32_t maxCycles);
    // The pair-issue loop of run(): issues pairs until endCycle and returns true when the program ended. With
    // kPipelined false it covers the cycles before the pipelined-write window (VF/ACC results are stored by the
    // instructions themselves), with kPipelined true the window (results are held in the write pipelines).
    template <bool kPipelined>
    bool runPairs(const uint8_t *vuCode, uint32_t codeSize, uint8_t *vuData, uint32_t dataSize, GS &gs,
                  PS2Memory *memory, bool useDecodeCache, uint32_t cachedCodeLimit, uint64_t endCycle,
                  uint64_t pipelinedWindowStart);

    InstructionUsage decodeUpperUsage(uint32_t upper) const;
    InstructionUsage decodeLowerUsage(uint32_t lower) const;
    static void addVfRead(InstructionUsage &usage, uint8_t reg, uint8_t lanes);
    static void addVfWrite(InstructionUsage &usage, uint8_t reg, uint8_t lanes);
    static uint8_t vfReadLanes(const InstructionUsage &usage, uint8_t reg);
    static void summarizeHazards(DecodedInstructionPair &decoded);
    DecodedInstructionPair decodeInstructionPair(const uint8_t *vuCode, uint32_t pc) const;
    const DecodedInstructionPair &getDecodedInstructionPairForPc(const uint8_t *vuCode, uint32_t codeSize, PS2Memory *memory, uint32_t pc);
    void rebuildDecodedCodeCache(const uint8_t *vuCode, uint32_t codeSize, const PS2Memory *memory, uint64_t generation);

    void execUpper(uint32_t instr);
    void execLower(uint32_t instr, uint8_t *vuData, uint32_t dataSize, GS &gs, PS2Memory *memory, uint32_t upperInstr);
    bool execLowerHot(uint32_t instr, uint8_t *vuData, uint32_t dataSize);

    void applyDest(float *dst, const float *result, uint8_t dest);
    void applyDestAcc(const float *result, uint8_t dest);
    enum class FmacOp : uint8_t
    {
        Add,
        Sub,
        Mul,
        Madd,
        Msub
    };
    void execFmac(FmacOp op, float *dst, const float *vs, const float *acc,
                  const float *b, uint32_t bStride, uint8_t dest);
    void execFmacCross(bool accumulate, float *dst, const float *vs, const float *vt,
                       const float *acc, uint8_t dest);
    void finishFmac(float *dst, float result[4], const long double exact[4],
                    const long double product[4], uint8_t dest, bool productSum);
    uint8_t normalizeFmacExactResult(float &value, long double exactResult) const;
    void updateFmacFlags(const uint8_t laneFlags[4], uint8_t dest, uint32_t extraSticky);
    void pushFmacFlags(uint8_t dest, uint32_t mac, uint32_t status, uint32_t extraSticky);
    FlagEvent &newFlagEvent();
    void applyFlagEvent(const FlagEvent &event);
    void syncFlags(uint64_t cycle);
    void resetXgkick();
    CalendarBucket &calendarBucket(uint64_t readyCycle);
    void noteEventAt(uint64_t cycle);
    void recomputeNextEvent();
    void queueFsset(uint16_t immediate);
    void queueClip(uint32_t clip);
    void queueFcset(uint32_t clip);
    void queueQ(float value, uint32_t latency, uint32_t statusDi);
    void queueP(float value, uint32_t latency);
    void queueVfWrite(uint8_t reg, uint8_t laneMask, const float value[4], uint32_t latency);
    void queueViWrite(uint8_t reg, int32_t value, uint32_t latency);
    void queueAccWrite(uint8_t laneMask, const float value[4], uint32_t latency);
    void drainPipelinedRegisterWrites();
    void startXgkick(uint32_t qwordAddress);

    void resetScheduler();
    void commitReadyPipelines();
    void advanceOneCycle();
    void advancePairCycle(const std::array<uint64_t, 3> &issuedWrites);
    void afterCycleAdvance();
    bool registersBlock(const DecodedInstructionPair &decoded) const;
    void advanceTo(uint64_t targetCycle);
    void flushPipelines();
    void progressXgkick();
    void finishXgkick();
    uint64_t calculatePairReadyCycle(const DecodedInstructionPair &decoded) const;
    void noteRegisterWriteVisibleAt(uint64_t cycle);
    bool pipelinesPending() const;

    float normalizeOperand(float value) const;
    float normalizeResult(float value, uint32_t &laneFlags) const;
    uint32_t microAddressMask() const;
    int32_t readBranchVi(uint8_t reg) const;
    void recordViWriteForBranch(uint8_t reg, int32_t oldValue);
    void reportReservedInstruction(bool upper, uint32_t instruction);
    float broadcast(const float *vf, uint8_t bc);
};

#endif
