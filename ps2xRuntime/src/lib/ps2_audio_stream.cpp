#include "ps2_audio_stream.h"

#include "ps2_host_backend.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <utility>

namespace
{
    constexpr size_t kDying = 1440u, kRise = 144u; // frames: 30 ms, 3 ms
    constexpr size_t kBlend = 240u;                // of a splice: 5 ms
    constexpr int kShortest = 240, kLongest = 960; // what it takes out or repeats: 5 ms to 20 ms, a turn of the lowest sounds

    int64_t nowNs() { return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
}

Spu2FrameRing::Spu2FrameRing(size_t capacityFrames, size_t prebufferFrames, size_t maxLatencyFrames, size_t reserveFrames)
    : m_samples((capacityFrames + 1u) * 2u),
      m_capacity(capacityFrames + 1u),
      m_prebuffer(std::min(prebufferFrames, capacityFrames)),
      m_maxLatency(std::min(maxLatencyFrames, capacityFrames)),
      m_reserveLeast(reserveFrames),
      m_reserve(reserveFrames)
{
}

size_t Spu2FrameRing::available() const noexcept
{
    const size_t write = m_writeIndex.load(std::memory_order_acquire);
    const size_t read = m_readIndex.load(std::memory_order_acquire);
    return (write + m_capacity - read) % m_capacity;
}

size_t Spu2FrameRing::push(const int16_t *samples, size_t frames)
{
    const size_t write = m_writeIndex.load(std::memory_order_relaxed);
    const size_t read = m_readIndex.load(std::memory_order_acquire);
    const size_t free = m_capacity - 1u - (write + m_capacity - read) % m_capacity;
    const size_t count = std::min(frames, free);
    for (size_t i = 0; i < count;)
    {
        const size_t index = (write + i) % m_capacity;
        const size_t run = std::min(count - i, m_capacity - index);
        std::memcpy(&m_samples[index * 2u], samples + i * 2u, run * 2u * sizeof(int16_t));
        i += run;
    }
    m_writeIndex.store((write + count) % m_capacity, std::memory_order_release);
    m_pushedAt.store(nowNs(), std::memory_order_relaxed);
    return count;
}

// The producer does not get to the frames before the last one until the ring is nearly full.
void Spu2FrameRing::dieAway(int16_t *out, size_t frames)
{
    for (size_t i = 0; i < frames; ++i, ++m_died)
    {
        const float left = m_died < std::min(kDying, m_capacity / 4u) ? 1.0f - static_cast<float>(m_died) / static_cast<float>(kDying) : 0.0f;
        for (size_t channel = 0; channel < 2u; ++channel)
            out[i * 2u + channel] = left > 0.0f ? static_cast<int16_t>(static_cast<float>(m_samples[(m_lastFrame + m_capacity - m_died) % m_capacity * 2u + channel]) * left) : int16_t{0};
    }
}

// How far from `read` the sound goes on most as it does there, up to `wanted` frames later (earlier, when less than 0). 0 when there is no room.
int Spu2FrameRing::likest(size_t read, size_t queued, size_t frames, int wanted) const
{
    const int most = std::min(std::abs(wanted), kLongest);
    constexpr size_t kWindow = 480u;
    if (most < kShortest || queued < kWindow + (wanted > 0 ? static_cast<size_t>(most) + frames : 0u) || m_capacity < queued + static_cast<size_t>(kLongest) + 2u)
        return 0;
    const auto at = [&](int frame) { const size_t i = (read + m_capacity + static_cast<size_t>(frame + kLongest) - static_cast<size_t>(kLongest)) % m_capacity * 2u;
                                     return static_cast<float>(m_samples[i]) + static_cast<float>(m_samples[i + 1u]); };
    int best = 0;
    float bestLike = -1.0e30f;
    for (int far = kShortest; far <= most; far += 4)
    {
        const int from = wanted > 0 ? far : -far;
        float both = 0.0f, other = 1.0f;
        for (int i = 0; i < static_cast<int>(kWindow); i += 4)
        {
            const float there = at(from + i);
            both += at(i) * there;
            other += there * there;
        }
        const float like = both / std::sqrt(other);
        if (like > bestLike)
        {
            bestLike = like;
            best = from;
        }
    }
    return best;
}

size_t Spu2FrameRing::pop(int16_t *out, size_t frames)
{
    size_t read = m_readIndex.load(std::memory_order_relaxed);
    const size_t write = m_writeIndex.load(std::memory_order_acquire);
    size_t queued = (write + m_capacity - read) % m_capacity;
    const int64_t now = nowNs(), poppedAt = std::exchange(m_poppedAt, now);

    if (m_lacked != 0u)
    {
        if (queued == 0u)
            m_lacked += frames;
        else
            learn(std::exchange(m_lacked, size_t{0}));
    }
    if (m_starving && queued < std::min(m_prebuffer + reserve(), m_maxLatency))
    {
        dieAway(out, frames);
        return 0u;
    }
    if (std::exchange(m_starving, false) && underruns() != 0u)
        m_rising = 0u;

    if (queued > m_maxLatency)
    {
        m_latencyDroppedFrames.fetch_add(queued - m_maxLatency, std::memory_order_relaxed);
        read = (read + queued - m_maxLatency) % m_capacity;
        queued = m_maxLatency;
    }

    // Between two frames, the curve that goes through them and their neighbours. The one before the first is the last that was
    // played: the producer never writes over it.
    const double speed = m_speed.load(std::memory_order_relaxed);
    size_t produced = 0u;
    double phase = m_phase;
    m_sinceSplice += frames;
    const int jump = m_tooLong != 0 && m_sinceSplice >= 2400u && frames >= kBlend ? likest(read, queued, frames, m_tooLong) : 0;
    if (jump != 0)
    {
        // From here to there little by little, and on from there.
        const auto at = [&](int frame, size_t channel) { return static_cast<float>(m_samples[(read + m_capacity * 2u + static_cast<size_t>(frame + kLongest) - static_cast<size_t>(kLongest)) % m_capacity * 2u + channel]); };
        for (; produced < kBlend; ++produced)
        {
            const float part = (static_cast<float>(produced) + 0.5f) / static_cast<float>(kBlend);
            for (size_t channel = 0; channel < 2u; ++channel)
                out[produced * 2u + channel] = static_cast<int16_t>(std::lrint(at(static_cast<int>(produced), channel) * (1.0f - part) + at(static_cast<int>(produced) + jump, channel) * part));
        }
        phase = 0.0;
        read = (read + m_capacity + static_cast<size_t>(static_cast<int>(m_capacity) + jump + static_cast<int>(kBlend))) % m_capacity;
        queued = static_cast<size_t>(static_cast<int>(queued) - jump - static_cast<int>(kBlend));
        m_tooLong = 0;
        m_sinceSplice = 0u;
        m_lowest = ~size_t{0};
        m_sinceLook = 0u;
    }
    while (produced < frames)
    {
        const size_t base = static_cast<size_t>(phase);
        const float t = static_cast<float>(phase - static_cast<double>(base));
        if (base >= queued || (t > 0.0f && base + 1u >= queued))
            break;
        const auto at = [&](size_t frame, size_t channel) { return m_samples[(read + frame) % m_capacity * 2u + channel]; };
        for (size_t channel = 0; channel < 2u; ++channel)
        {
            int16_t &sample = out[produced * 2u + channel];
            sample = at(base, channel);
            if (t > 0.0f)
            {
                const float before = at(base + m_capacity - 1u, channel), here = sample, next = at(base + 1u, channel);
                const float after = base + 2u < queued ? static_cast<float>(at(base + 2u, channel)) : next;
                const float value = here + 0.5f * t * (next - before + t * (2.0f * before - 5.0f * here + 4.0f * next - after +
                                                                            t * (3.0f * (here - next) + after - before)));
                sample = static_cast<int16_t>(std::lrint(std::clamp(value, -32768.0f, 32767.0f)));
            }
        }
        ++produced;
        phase += speed;
    }
    for (size_t i = 0u; m_rising < kRise && m_reserveLeast != 0u && i < produced; ++i, ++m_rising)
    {
        int16_t dying[2]; // what was still heard of the sound before
        dieAway(dying, 1u);
        for (size_t channel = 0; channel < 2u; ++channel)
            out[i * 2u + channel] = static_cast<int16_t>((out[i * 2u + channel] * static_cast<int>(m_rising) + dying[channel] * static_cast<int>(kRise - m_rising)) / static_cast<int>(kRise));
    }
    const bool dry = produced < frames;
    const size_t consumed = dry ? queued : std::min(static_cast<size_t>(phase), queued);
    m_phase = std::min(phase - static_cast<double>(consumed), 1.0);
    m_readIndex.store((read + consumed) % m_capacity, std::memory_order_release);

    if (dry)
    {
        m_lastFrame = (read + consumed + m_capacity - 1u) % m_capacity;
        m_died = m_reserveLeast != 0u ? 0u : m_capacity;
        dieAway(out + produced * 2u, frames - produced);
        m_dryAfterPush.store(static_cast<uint32_t>((now - m_pushedAt.load(std::memory_order_relaxed)) / 1000), std::memory_order_relaxed);
        m_dryAfterPop.store(static_cast<uint32_t>((now - poppedAt) / 1000), std::memory_order_relaxed);
        m_starving = true;
        m_lacked = frames - produced;
        m_phase = 0.0;
        m_underruns.fetch_add(1u, std::memory_order_relaxed);
    }
    steer(queued - consumed, frames);
    return produced;
}

// There is sound again. A game that stops for longer than the longest reserve is loading something, and nobody could wait for that.
void Spu2FrameRing::learn(size_t lacked)
{
    constexpr size_t kMost = 2400u, kMargin = 96u; // frames: 50 ms, 2 ms
    constexpr unsigned kSoon = 80u, kLongest = 240u; // looks: 20 s, a minute
    if (m_reserveLeast == 0u || lacked > kMost)
        return;
    if (std::exchange(m_sinceLetGo, ~0u) < kSoon) // it was needed after all
        m_patience = std::min(m_patience * 2u, kLongest);
    m_reserve.store(std::min(reserve() + lacked + kMargin, std::max(kMost, m_reserveLeast)), std::memory_order_relaxed);
    m_looks = 0u;
    m_spare = ~size_t{0};
    m_letGo = 0u;
}

// Looked at four times a second: how much was left when there was least, which is the delay that nobody needed.
void Spu2FrameRing::steer(size_t left, size_t played)
{
    constexpr size_t kLook = 12000u, kLess = 144u;     // frames: 0.25 s, 3 ms
    constexpr double kGone = 72000.0, kBack = 19200.0; // frames in which what is over, or missing, would not be so: 1.5 s, 0.4 s
    constexpr double kLearn = 1.0 / 1800000.0, kMostDrift = 0.002, kMostSpeed = 0.003, kSame = 0.0002; // 5 cents of a tone at most
    if (m_reserveLeast == 0u)
        return;
    const size_t reserve = m_reserve.load(std::memory_order_relaxed);
    const auto lookAgain = [this]()
    {
        m_lowest = ~size_t{0};
        m_sinceLook = 0u;
    };
    if (m_starving)
    {
        m_speed.store(1.0 + m_drift, std::memory_order_relaxed);
        lookAgain();
        return;
    }
    m_lowest = std::min(m_lowest, left);
    m_sinceLook += played;
    if (m_sinceLook < kLook && m_lowest * 2u >= m_reserveLeast)
        return;
    const double over = static_cast<double>(m_lowest) - static_cast<double>(reserve);
    m_tooLong = std::abs(over) >= static_cast<double>(kShortest) ? static_cast<int>(over) : 0;
    if (m_lowest * 2u < m_reserveLeast)
        m_tooLong = std::min(m_tooLong, -kLongest / 2); // almost dry
    m_drift = std::clamp(m_drift + over * kLearn * (over < 0.0 ? 4.0 : 1.0), -kMostDrift, kMostDrift);
    const double change = std::clamp(over / (over < 0.0 ? kBack : kGone) + m_drift, -kMostSpeed, kMostSpeed);
    m_speed.store(std::abs(change) < kSame ? 1.0 : 1.0 + change, std::memory_order_relaxed);
    if (m_sinceLook < kLook)
        return; // almost dry: it slows down without waiting for the end of the look
    // What was put aside and not even the worst moment needed goes back, little by little.
    m_spare = std::min(m_spare, m_lowest);
    if (m_sinceLetGo != ~0u)
        ++m_sinceLetGo;
    if (++m_looks >= m_patience)
    {
        m_letGo = m_spare - std::min(m_spare, m_reserveLeast);
        m_looks = 0u;
        m_spare = ~size_t{0};
    }
    if (m_letGo != 0u && reserve > m_reserveLeast)
    {
        const size_t less = std::min({kLess, m_letGo, reserve - m_reserveLeast});
        m_reserve.store(reserve - less, std::memory_order_relaxed);
        m_letGo -= less;
        m_sinceLetGo = 0u;
    }
    lookAgain();
}

namespace
{
    constexpr unsigned int kSpu2SampleRate = 48000u;
    // 250 ms of headroom, 20 ms over the reserve to (re)start, 12 ms in reserve while all goes well, and never more than
    // 120 ms behind the game.
    constexpr size_t kRingFrames = kSpu2SampleRate / 4u;
    constexpr size_t kPrebufferFrames = kSpu2SampleRate / 50u;
    constexpr size_t kReserveFrames = kSpu2SampleRate * 3u / 250u;
    constexpr size_t kMaxLatencyFrames = kSpu2SampleRate / 25u * 3u;

    // raylib audio callbacks carry no user pointer.
    std::atomic<Spu2FrameRing *> g_activeRing{nullptr};
    std::atomic<uint64_t> g_waiting{0u}, g_taken{0u}; // frames that each callback found, all together, and callbacks
    std::atomic<size_t> g_least{~size_t{0}};

#if !defined(PLATFORM_VITA)
    // A game that stops its voices leaves them at the last value that they had. The console's output has a capacitor that takes that away.
    void withoutDc(int16_t *samples, unsigned int frames)
    {
        static float s_in[2] = {}, s_out[2] = {};
        for (unsigned int i = 0u; i < frames * 2u; ++i)
        {
            const float in = samples[i];
            float &out = s_out[i & 1u];
            out = in - std::exchange(s_in[i & 1u], in) + 0.9990f * out; // from 8 Hz up
            samples[i] = static_cast<int16_t>(std::lrint(std::clamp(out, -32768.0f, 32767.0f)));
        }
    }

    void fillHostAudio(void *buffer, unsigned int frames)
    {
        Spu2FrameRing *ring = g_activeRing.load(std::memory_order_acquire);
        if (!ring)
        {
            std::memset(buffer, 0, static_cast<size_t>(frames) * 2u * sizeof(int16_t));
            return;
        }
        g_waiting.fetch_add(ring->available(), std::memory_order_relaxed);
        g_taken.fetch_add(1u, std::memory_order_relaxed);
        ring->pop(static_cast<int16_t *>(buffer), frames);
        withoutDc(static_cast<int16_t *>(buffer), frames);
        g_least.store(std::min(g_least.load(std::memory_order_relaxed), ring->available()), std::memory_order_relaxed);
    }
#endif
}

namespace
{
    std::atomic<uint64_t> g_pushedFrames{0};
}

uint64_t spu2AudioPushedFrames()
{
    return g_pushedFrames.load(std::memory_order_relaxed);
}

uint64_t spu2AudioUnderruns()
{
    const Spu2FrameRing *ring = g_activeRing.load(std::memory_order_acquire);
    return ring ? ring->underruns() : 0u;
}

uint64_t spu2AudioLatencyDroppedFrames()
{
    const Spu2FrameRing *ring = g_activeRing.load(std::memory_order_acquire);
    return ring ? ring->latencyDroppedFrames() : 0u;
}

Spu2AudioQueue spu2AudioQueue()
{
    Spu2AudioQueue queue;
    const Spu2FrameRing *ring = g_activeRing.load(std::memory_order_acquire);
    const uint64_t waiting = g_waiting.exchange(0u, std::memory_order_relaxed), taken = g_taken.exchange(0u, std::memory_order_relaxed);
    const size_t least = g_least.exchange(~size_t{0}, std::memory_order_relaxed);
    if (ring == nullptr || taken == 0u)
        return queue;
    constexpr double kPerMs = kSpu2SampleRate / 1000.0;
    queue.least = least == ~size_t{0} ? 0.0 : static_cast<double>(least) / kPerMs;
    queue.average = static_cast<double>(waiting) / static_cast<double>(taken) / kPerMs;
    queue.reserve = static_cast<double>(ring->reserve()) / kPerMs;
    queue.speed = ring->speed();
    queue.dryAfterPush = ring->dryAfterPush() / 1000.0;
    queue.dryAfterPop = ring->dryAfterPop() / 1000.0;
    return queue;
}

struct Spu2AudioOutput::Impl
{
    Spu2FrameRing ring{kRingFrames, kPrebufferFrames, kMaxLatencyFrames, kReserveFrames};
    bool started = false;
    bool unavailable = false;
#if !defined(PLATFORM_VITA)
    AudioStream stream{};
#endif

    void start()
    {
#if defined(PLATFORM_VITA)
        unavailable = true;
#else
        // The device is opened with the window; until then audio is dropped, like on a muted TV.
        if (!IsAudioDeviceReady())
            return;
        stream = LoadAudioStream(kSpu2SampleRate, 16u, 2u);
        if (!IsAudioStreamValid(stream))
        {
            unavailable = true;
            return;
        }
        g_activeRing.store(&ring, std::memory_order_release);
        SetAudioStreamCallback(stream, &fillHostAudio);
        PlayAudioStream(stream);
        started = true;
#endif
    }

    ~Impl()
    {
#if !defined(PLATFORM_VITA)
        if (started)
        {
            StopAudioStream(stream);
            g_activeRing.store(nullptr, std::memory_order_release);
            UnloadAudioStream(stream);
        }
#endif
    }
};

Spu2AudioOutput::Spu2AudioOutput() : m_impl(std::make_unique<Impl>())
{
}

Spu2AudioOutput::~Spu2AudioOutput() = default;

namespace
{
    // PS2X_AUDIO_CAPTURE=<file.wav> records the SPU2 mix as the runtime produces it, independent
    // of the host device, so audio regressions can be compared offline.
    class Spu2WavCapture
    {
    public:
        Spu2WavCapture()
        {
            const char *path = std::getenv("PS2X_AUDIO_CAPTURE");
            if (!path || !*path)
                return;
            m_file = std::fopen(path, "wb");
            if (!m_file)
            {
                std::fprintf(stderr, "[audio] PS2X_AUDIO_CAPTURE: cannot open '%s' for writing\n", path);
                return;
            }
            writeHeader();
        }

        ~Spu2WavCapture()
        {
            if (m_file)
                std::fclose(m_file);
        }

        void append(const int16_t *samples, size_t frames)
        {
            if (!m_file || frames == 0u)
                return;
            std::fwrite(samples, sizeof(int16_t) * 2u, frames, m_file);
            m_dataBytes += static_cast<uint32_t>(frames * sizeof(int16_t) * 2u);
            // Keep the header valid so a killed process still leaves a playable file.
            writeHeader();
            std::fseek(m_file, 0, SEEK_END);
        }

    private:
        static void put32(uint8_t *p, uint32_t v)
        {
            p[0] = static_cast<uint8_t>(v);
            p[1] = static_cast<uint8_t>(v >> 8u);
            p[2] = static_cast<uint8_t>(v >> 16u);
            p[3] = static_cast<uint8_t>(v >> 24u);
        }

        void writeHeader()
        {
            uint8_t h[44] = {'R', 'I', 'F', 'F', 0, 0, 0, 0, 'W', 'A', 'V', 'E', 'f', 'm', 't', ' ',
                             16, 0, 0, 0, 1, 0, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 4, 0, 16, 0,
                             'd', 'a', 't', 'a', 0, 0, 0, 0};
            put32(h + 4, 36u + m_dataBytes);
            put32(h + 24, kSpu2SampleRate);
            put32(h + 28, kSpu2SampleRate * 4u);
            put32(h + 40, m_dataBytes);
            std::fseek(m_file, 0, SEEK_SET);
            std::fwrite(h, 1, sizeof(h), m_file);
        }

        std::FILE *m_file = nullptr;
        uint32_t m_dataBytes = 0u;
    };
}

void Spu2AudioOutput::submit(const int16_t *samples, size_t frames)
{
    static Spu2WavCapture capture;
    capture.append(samples, frames);
    if (!m_impl->started && !m_impl->unavailable)
        m_impl->start();
    if (m_impl->started)
    {
        g_pushedFrames.fetch_add(frames, std::memory_order_relaxed);
        m_impl->ring.push(samples, frames);
    }
}
