#pragma once

#include <cstdint>
#include <cstring>

// Bully (SLUS-21269) asks for the same click when the menu opens as when it closes, and in its next picture it stops every voice, the
// one of the click among them. On the console that was 33 ms later and the click was heard; at 144 pictures per second it is 7 ms and
// it is not. So the game goes on as if the voices had stopped, and they stop when the click is over.
namespace ps2_host
{
    inline uint32_t pauseClickMs = 170u; // the click lasts 150

    class PauseClick
    {
    public:
        // Where the game compares what the voices should be (`wanted`: stopped) with what they are, which this returns: it only does
        // something when they differ. `sound`: the one that looks after them, the time and what they are in it.
        uint32_t stopped(uint8_t *ram, uint32_t sound, bool wanted)
        {
            constexpr uint32_t kMenu = 0x5E6FD4u, kMap = 0x5E6FD8u; // open or not; whatever else stops the voices does it at once
            uint8_t &are = ram[(sound + 0x61u) & 0x1FFFFFFu];
            uint32_t now;
            std::memcpy(&now, ram + ((sound + 0x37E8u) & 0x1FFFFFFu), sizeof(now));
            if (!wanted)
            {
                if (m_waiting)
                    are = 0u; // closed before they stopped: there is nothing to start again
                m_waiting = false;
            }
            else if (are == 0u && (ram[kMenu] | ram[kMap]) != 0u)
            {
                are = 1u;
                m_waiting = true;
                m_since = now;
            }
            else if (m_waiting && now - m_since >= pauseClickMs)
            {
                m_waiting = false;
                return 0u;
            }
            return are;
        }

    private:
        bool m_waiting = false;
        uint32_t m_since = 0u;
    };

    // For the code of the game, where tools/bully_physics_patch.py puts it.
    inline uint32_t voicesStopped(uint8_t *ram, uint32_t sound, uint32_t wanted)
    {
        static PauseClick click;
        return click.stopped(ram, sound, wanted != 0u);
    }
}
