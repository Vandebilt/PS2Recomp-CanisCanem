#pragma once

#if defined(_WIN32)
extern "C" __declspec(dllimport) unsigned long __stdcall SetThreadExecutionState(unsigned long); // as windows.h declares it
#endif

namespace ps2_host
{
    // Windows turns the screen off when nobody has touched the keyboard or the mouse for a while, and neither a pad nor a long scene that
    // somebody is watching counts. Then everything that draws stops for seconds. While the window is in use the screen stays on; behind
    // others, or out of sight, it is up to Windows.
    class ScreenAwake
    {
    public:
        using Say = unsigned long (*)(unsigned long);

        explicit ScreenAwake(Say say = tellWindows) : m_say(say) {}

        // The thread of the window, in each of its turns: Windows remembers it for as long as the thread lives.
        void keep(bool inUse)
        {
            if (inUse == m_kept)
                return;
            constexpr unsigned long kFromNowOn = 0x80000000u, kComputer = 1u, kScreen = 2u;
            m_kept = inUse;
            m_say(inUse ? kFromNowOn | kComputer | kScreen : kFromNowOn);
        }

    private:
        static unsigned long tellWindows([[maybe_unused]] unsigned long what)
        {
#if defined(_WIN32)
            return SetThreadExecutionState(what);
#else
            return 0u;
#endif
        }

        Say m_say;
        bool m_kept = false;
    };
}
