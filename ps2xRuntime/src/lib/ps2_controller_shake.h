#pragma once

// The motors of the controller that is plugged in, as the game sets them (ps2_host_vibration.h). Through XInput, which is what the controllers of
// a PC have; the window library reads the controller but does not move its motors.

#include "runtime/ps2_host_vibration.h"

#include <cstdint>

#ifdef _WIN32
extern "C" // windows.h does not get on with raylib
{
    __declspec(dllimport) void *__stdcall LoadLibraryA(const char *);
    __declspec(dllimport) void *__stdcall GetProcAddress(void *, const char *);
}
#endif

class ControllerShake
{
public:
    ControllerShake()
    {
#ifdef _WIN32
        for (const char *name : {"xinput1_4.dll", "xinput9_1_0.dll"})
        {
            if (void *const library = LoadLibraryA(name); library != nullptr && m_set == nullptr)
                m_set = reinterpret_cast<Set>(GetProcAddress(library, "XInputSetState"));
        }
#endif
    }

    ~ControllerShake() { set(0u); } // it would go on shaking

    void set(uint32_t motors)
    {
        if (motors == m_now || m_set == nullptr)
            return;
        m_now = motors;
        Motors now{static_cast<uint16_t>((motors & 0xFFu) * 257u), static_cast<uint16_t>((motors & 0x100u) != 0u ? 0xC000u : 0u)};
        if (m_slot < 4u && m_set(m_slot, &now) == 0u)
            return;
        for (m_slot = 0u; m_slot < 4u && m_set(m_slot, &now) != 0u; ++m_slot) // where it is plugged in: only when it is not where it was
            ;
    }

private:
    struct Motors
    {
        uint16_t slow, fast; // the big one and the small one
    };
#ifdef _WIN32
    using Set = unsigned long(__stdcall *)(unsigned long, Motors *);
#else
    using Set = unsigned long (*)(unsigned long, Motors *);
#endif
    Set m_set = nullptr;
    uint32_t m_now = 0u;
    unsigned long m_slot = 4u;
};

static void shakeController(bool inUse)
{
    static ControllerShake shake;
    shake.set(inUse ? ps2_host::g_motors.load(std::memory_order_relaxed) : 0u);
}
