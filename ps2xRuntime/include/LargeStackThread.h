#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <thread>
#include <utility>

// Declares the few Win32 entry points it needs by hand (as ThreadNaming.h does) because raylib and <windows.h>
// cannot share a translation unit.
#if defined(_WIN32)
#include <process.h>
#ifndef WINAPI
#define WINAPI __stdcall
#endif

extern "C"
{
    typedef void *HANDLE;

    __declspec(dllimport) unsigned long WINAPI WaitForSingleObject(HANDLE hHandle, unsigned long dwMilliseconds);
    __declspec(dllimport) int WINAPI CloseHandle(HANDLE hObject);
}
#elif defined(__APPLE__) || defined(__linux__)
#include <pthread.h>
#endif

// A joinable thread with an explicit stack reservation.
//
// Recompiled guest code is generated C++ whose functions can have very large host frames (MSVC does not share stack
// slots between the temporaries of a function with thousands of instructions), and every guest call nests on the host
// stack. The default thread stack (1 MB on Windows, 512 KB for macOS secondary threads) therefore overflows in real
// games, so the thread that runs the guest asks for much more. The memory is only reserved; pages are committed as the
// stack actually grows.
class LargeStackThread
{
public:
    LargeStackThread() = default;

    LargeStackThread(size_t stackBytes, std::function<void()> body)
    {
        start(stackBytes, std::move(body));
    }

    LargeStackThread(const LargeStackThread &) = delete;
    LargeStackThread &operator=(const LargeStackThread &) = delete;

    ~LargeStackThread()
    {
        join();
    }

    bool joinable() const
    {
        return m_started;
    }

    void join()
    {
        if (!m_started)
            return;
        m_started = false;

        if (m_fallback.joinable())
        {
            m_fallback.join();
            return;
        }
#if defined(_WIN32)
        if (m_handle != nullptr)
        {
            WaitForSingleObject(m_handle, 0xFFFFFFFFul);
            CloseHandle(m_handle);
            m_handle = nullptr;
        }
#elif defined(__APPLE__) || defined(__linux__)
        pthread_join(m_thread, nullptr);
#endif
    }

private:
    using Body = std::function<void()>;

    void start(size_t stackBytes, Body body)
    {
        auto *payload = new Body(std::move(body));
#if defined(_WIN32)
        constexpr unsigned kStackSizeParamIsAReservation = 0x00010000u;
        const uintptr_t handle = _beginthreadex(nullptr, static_cast<unsigned>(stackBytes), &LargeStackThread::winEntry,
                                                payload, kStackSizeParamIsAReservation, nullptr);
        if (handle != 0u)
        {
            m_handle = reinterpret_cast<HANDLE>(handle);
            m_started = true;
            return;
        }
#elif defined(__APPLE__) || defined(__linux__)
        pthread_attr_t attr;
        if (pthread_attr_init(&attr) == 0)
        {
            const bool sized = pthread_attr_setstacksize(&attr, stackBytes) == 0;
            const int created = sized ? pthread_create(&m_thread, &attr, &LargeStackThread::posixEntry, payload) : -1;
            pthread_attr_destroy(&attr);
            if (created == 0)
            {
                m_started = true;
                return;
            }
        }
#else
        (void)stackBytes;
#endif
        // The platform refused the requested stack (or has no native path): run on an ordinary thread instead.
        m_fallback = std::thread([payload]()
                                 {
            std::unique_ptr<Body> owned(payload);
            (*owned)(); });
        m_started = true;
    }

#if defined(_WIN32)
    static unsigned WINAPI winEntry(void *arg)
    {
        std::unique_ptr<Body> body(static_cast<Body *>(arg));
        (*body)();
        return 0u;
    }
#elif defined(__APPLE__) || defined(__linux__)
    static void *posixEntry(void *arg)
    {
        std::unique_ptr<Body> body(static_cast<Body *>(arg));
        (*body)();
        return nullptr;
    }
#endif

    bool m_started = false;
    std::thread m_fallback;
#if defined(_WIN32)
    HANDLE m_handle = nullptr;
#elif defined(__APPLE__) || defined(__linux__)
    pthread_t m_thread{};
#endif
};
