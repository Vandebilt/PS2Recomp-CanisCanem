#pragma once

#include <algorithm>
#include <chrono>
#include <mutex>
#include <thread>

#if defined(_WIN32)
extern "C"
{
    // As windows.h declares them; it cannot be included next to raylib.
    __declspec(dllimport) void *__stdcall CreateWaitableTimerExW(void *, const wchar_t *, unsigned long, unsigned long);
    __declspec(dllimport) int __stdcall SetWaitableTimer(void *, const void *, long, void *, void *, int);
    __declspec(dllimport) unsigned long __stdcall WaitForSingleObject(void *, unsigned long);
    __declspec(dllimport) int __stdcall CloseHandle(void *);
}
#endif

// A wait of a condition variable ends as late as the timers of the system are coarse, and on Windows that is, now and then, fifteen
// thousandths of a second, whatever it was asked for: a vertical blank that late is a picture that stays for too long.
namespace ee_pacing
{
    inline void sleepFor(std::chrono::nanoseconds time)
    {
#if defined(_WIN32)
        constexpr unsigned long kHighResolution = 0x2u, kAllAccess = 0x1F0003u;
        struct Timer
        {
            void *handle = CreateWaitableTimerExW(nullptr, nullptr, kHighResolution, kAllAccess); // since Windows 10
            ~Timer()
            {
                if (handle != nullptr)
                    CloseHandle(handle);
            }
        };
        thread_local Timer t_timer;
        const long long from = -static_cast<long long>(time.count() / 100); // tenths of a microsecond, from now on
        if (t_timer.handle != nullptr && SetWaitableTimer(t_timer.handle, &from, 0, nullptr, nullptr, 0) != 0)
        {
            WaitForSingleObject(t_timer.handle, 50u);
            return;
        }
#endif
        std::this_thread::sleep_for(time);
    }

    // Until `deadline`, or until awake() is true, which is looked at with `lock` taken every thousandth of a second or so. Returns
    // whether it was that.
    template <class Awake>
    bool waitUntil(std::unique_lock<std::mutex> &lock, std::chrono::steady_clock::time_point deadline, Awake &&awake)
    {
        using namespace std::chrono_literals;
        while (!awake())
        {
            const std::chrono::nanoseconds left = deadline - std::chrono::steady_clock::now();
            if (left <= 0ns)
                return false;
            lock.unlock();
            if (left > 800us)
                sleepFor(std::min<std::chrono::nanoseconds>(left - 600us, 1ms));
            else
                std::this_thread::yield();
            lock.lock();
        }
        return true;
    }
}
