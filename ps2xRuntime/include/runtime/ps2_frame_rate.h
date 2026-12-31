#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>

// What the player gets, as opposed to how often the window redraws (always the monitor's rate): how many guest
// vblanks run each second (60 is full speed) and how many of those put a new picture on screen.
namespace ps2perf
{
    struct FrameRates
    {
        double vblanksPerSecond = 0.0;
        double picturesPerSecond = 0.0;
    };

    class FrameRateMeter
    {
    public:
        // The EE thread, once per guest vblank, with the frame buffer pages the display circuits show. A game puts up
        // a new picture by flipping them; one that draws into the page on screen is not seen.
        void onVblank(uint32_t shownBuffers)
        {
            if (shownBuffers != m_shownBuffers)
            {
                m_shownBuffers = shownBuffers;
                m_pictures.fetch_add(1u, std::memory_order_relaxed);
            }
            m_vblanks.fetch_add(1u, std::memory_order_relaxed);
            m_vblankAt = std::chrono::steady_clock::now();
        }

        // How long ago the last vblank was, for the EE thread.
        double sinceVblank() const { return std::chrono::duration<double>(std::chrono::steady_clock::now() - m_vblankAt).count(); }

        // How many pictures the game has put up.
        uint64_t pictures() const { return m_pictures.load(std::memory_order_relaxed); }

        // One other thread: the rates since its previous call, which was `seconds` ago.
        FrameRates sample(double seconds)
        {
            FrameRates rates;
            if (seconds <= 0.0)
                return rates;
            const uint64_t vblanks = m_vblanks.load(std::memory_order_relaxed);
            const uint64_t pictures = m_pictures.load(std::memory_order_relaxed);
            rates.vblanksPerSecond = static_cast<double>(vblanks - m_sampledVblanks) / seconds;
            rates.picturesPerSecond = static_cast<double>(pictures - m_sampledPictures) / seconds;
            m_sampledVblanks = vblanks;
            m_sampledPictures = pictures;
            return rates;
        }

    private:
        std::atomic<uint64_t> m_vblanks{0u};
        std::atomic<uint64_t> m_pictures{0u};
        uint32_t m_shownBuffers = 0u;   // the EE thread's
        std::chrono::steady_clock::time_point m_vblankAt{};
        uint64_t m_sampledVblanks = 0u; // the sampling thread's
        uint64_t m_sampledPictures = 0u;
    };

    inline FrameRateMeter &frameRate()
    {
        static FrameRateMeter meter;
        return meter;
    }
}
