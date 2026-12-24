#pragma once

#if defined(_WIN32)
extern "C"
{
    // As windows.h declares them; it cannot be included next to raylib.
    __declspec(dllimport) void *__stdcall GetCurrentThread(void);
    __declspec(dllimport) int __stdcall SetThreadPriority(void *, int);
}
#endif

namespace ps2_host
{
    // For the threads that every picture waits for: they get a processor before the other programs of the computer, which otherwise
    // take some hundredths of a second from the game now and then.
    inline void goFirst()
    {
#if defined(_WIN32)
        constexpr int kHighest = 2; // THREAD_PRIORITY_HIGHEST
        SetThreadPriority(GetCurrentThread(), kHighest);
#endif
    }
}
