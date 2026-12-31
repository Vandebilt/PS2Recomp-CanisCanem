#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

// Single-producer/single-consumer ring of stereo 16-bit frames: the IOP mixes into it on the EE
// thread and the host audio callback drains it, so neither side ever blocks the other.
class Spu2FrameRing
{
public:
    // `reserveFrames` (0 disables it) is what should be left in the queue at its emptiest. All that waits in it is heard as
    // delay, but the game makes sound in bursts, one for each vblank, the device takes it in others, and the 48 kHz of the
    // game are not quite those of the device: the consumer takes out or repeats a few milliseconds here and there, where the sound
    // looks like itself, and plays faster or slower by too little for the pitch to be heard, to keep the queue as short as
    // that allows. After running dry it keeps in reserve what it lacked, and lets go of it when all has been calm for a while.
    Spu2FrameRing(size_t capacityFrames, size_t prebufferFrames, size_t maxLatencyFrames, size_t reserveFrames = 0u);

    // Producer side. Frames that do not fit are dropped: the host is behind and old audio is stale anyway.
    size_t push(const int16_t *samples, size_t frames);

    // Consumer side. Always fills `frames`. When it runs dry the last sound dies away backwards, which is heard much less
    // than a cut, and it waits for `prebufferFrames` over the reserve before resuming, so a slow producer gives gaps instead
    // of a buzz of tiny chunks; beyond `maxLatencyFrames` queued, the oldest frames are skipped to keep audio in sync.
    // Returns the frames produced.
    size_t pop(int16_t *out, size_t frames);

    [[nodiscard]] size_t available() const noexcept;
    [[nodiscard]] uint64_t underruns() const noexcept { return m_underruns.load(std::memory_order_relaxed); }
    [[nodiscard]] uint64_t latencyDroppedFrames() const noexcept { return m_latencyDroppedFrames.load(std::memory_order_relaxed); }
    // 1 when it plays as fast as the sound was made.
    [[nodiscard]] double speed() const noexcept { return m_speed.load(std::memory_order_relaxed); }
    [[nodiscard]] size_t reserve() const noexcept { return m_reserve.load(std::memory_order_relaxed); }
    // The last time that it ran dry: how long after sound came, and after some was taken, in microseconds.
    [[nodiscard]] uint32_t dryAfterPush() const noexcept { return m_dryAfterPush.load(std::memory_order_relaxed); }
    [[nodiscard]] uint32_t dryAfterPop() const noexcept { return m_dryAfterPop.load(std::memory_order_relaxed); }

private:
    void dieAway(int16_t *out, size_t frames);
    void steer(size_t left, size_t played);
    void learn(size_t lacked);
    int likest(size_t read, size_t queued, size_t frames, int wanted) const;

    std::vector<int16_t> m_samples;
    size_t m_capacity;
    size_t m_prebuffer;
    size_t m_maxLatency;
    size_t m_reserveLeast;
    std::atomic<size_t> m_reserve; // now; the consumer's, as all that follows
    std::atomic<double> m_speed{1.0};
    double m_drift = 0.0; // how much faster than the device the game has turned out to make sound
    double m_phase = 0.0; // fractional read position for resampling
    size_t m_lowest = ~size_t{0}; // since the speed was last looked at
    size_t m_sinceLook = 0;
    unsigned m_looks = 0;
    unsigned m_patience = 12;    // looks without needing something before letting go of it
    unsigned m_sinceLetGo = ~0u; // looks
    size_t m_spare = ~size_t{0}; // what was left at the worst moment of the last looks
    size_t m_letGo = 0;          // how much of the reserve has turned out not to be needed
    size_t m_lacked = 0;         // since it ran dry, while nothing comes
    int m_tooLong = 0;           // frames to take out, or to repeat when less than 0
    size_t m_sinceSplice = 0;
    size_t m_died = 1u << 30, m_lastFrame = 0; // frames of the last sound played backwards, and where it ends in the ring
    size_t m_rising = 1u << 30;                // frames since there is sound again
    std::atomic<int64_t> m_pushedAt{0}; // nanoseconds of the steady clock
    int64_t m_poppedAt = 0;
    std::atomic<uint32_t> m_dryAfterPush{0}, m_dryAfterPop{0};
    std::atomic<size_t> m_readIndex{0};
    std::atomic<size_t> m_writeIndex{0};
    bool m_starving = true;
    std::atomic<uint64_t> m_underruns{0};
    std::atomic<uint64_t> m_latencyDroppedFrames{0};
};

// Counters of the active host audio ring for the perf log: callbacks that found it empty, and frames
// skipped because the game ran more than the latency budget ahead of the device. Both are audible.
uint64_t spu2AudioPushedFrames();
uint64_t spu2AudioUnderruns();
uint64_t spu2AudioLatencyDroppedFrames();

// The queue of the active ring since the last call, in milliseconds.
struct Spu2AudioQueue
{
    double least = 0.0, average = 0.0, reserve = 0.0;
    double dryAfterPush = 0.0, dryAfterPop = 0.0; // see Spu2FrameRing
    double speed = 1.0;
};
Spu2AudioQueue spu2AudioQueue();

// Plays SPU2 output through the host audio device.
class Spu2AudioOutput
{
public:
    Spu2AudioOutput();
    ~Spu2AudioOutput();

    Spu2AudioOutput(const Spu2AudioOutput &) = delete;
    Spu2AudioOutput &operator=(const Spu2AudioOutput &) = delete;

    void submit(const int16_t *samples, size_t frames);

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};
