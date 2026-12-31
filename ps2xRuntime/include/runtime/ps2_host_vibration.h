#pragma once

// The motors of the first controller, as the game sets them. A controller that has them gets them, and without one the screen says it where it is
// the only sign: The Warriors, mugging somebody, asks to find a point by the vibration alone, and nobody could with a keyboard.

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>

namespace ps2_host
{
    // The small motor, which is on or off, in bit 8; the big one, from 0 to 255, below.
    inline std::atomic<uint32_t> g_motors{0u};

    // Which byte of what a game sends goes to which motor: the game itself says so before (scePadSetActAlign), 0 the small one, 1 the big one.
    class ActuatorMap
    {
    public:
        static constexpr size_t kBytes = 6u;

        void align(const uint8_t *bytes) { std::copy_n(bytes, kBytes, m_motor.begin()); }

        [[nodiscard]] uint32_t motors(const uint8_t *bytes) const
        {
            uint32_t motors = 0u;
            for (size_t i = 0u; i < kBytes; ++i)
            {
                if (m_motor[i] == 0u && (bytes[i] & 1u) != 0u)
                    motors |= 0x100u;
                else if (m_motor[i] == 1u)
                    motors |= bytes[i];
            }
            return motors;
        }

    private:
        std::array<uint8_t, kBytes> m_motor{0u, 1u, 0xFFu, 0xFFu, 0xFFu, 0xFFu};
    };

    // From 0 to 1. The small motor is felt less than the big one at its most.
    inline float vibrationStrength(uint32_t motors)
    {
        return std::max(static_cast<float>(motors & 0xFFu) / 255.0f, (motors & 0x100u) != 0u ? 0.5f : 0.0f);
    }

    // The sign on the screen. A jolt does not bring it up; a vibration that goes on is the game saying "here". Mugging, in The Warriors, it goes
    // on for about a second, and then the point is another one.
    class VibrationSign
    {
    public:
        static constexpr double kLasting = 0.1, kGap = 0.15; // seconds

        // How strong it is, or 0 if there is nothing to show.
        float update(uint32_t motors, double now)
        {
            if (motors != 0u)
            {
                if (m_since < 0.0)
                    m_since = now;
                m_last = now;
                m_strength = vibrationStrength(motors);
            }
            else if (m_since >= 0.0 && now - m_last > kGap)
            {
                m_since = -1.0;
            }
            return m_since >= 0.0 && now - m_since >= kLasting ? m_strength : 0.0f;
        }

    private:
        double m_since = -1.0, m_last = -1.0;
        float m_strength = 0.0f;
    };
}
