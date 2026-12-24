#pragma once

#if defined(_WIN32)
#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>

extern "C"
{
    // As windows.h declares them; it cannot be included next to raylib.
    __declspec(dllimport) void *__stdcall GetModuleHandleA(const char *);
    __declspec(dllimport) void *__stdcall GetProcAddress(void *, const char *);
    __declspec(dllimport) void *__stdcall GetCurrentProcess();
}
#endif

namespace ps2_host
{
    // Windows slows down the programs that it takes for idle, those with their window covered among them, and rounds up their waits.
    inline void stayAwake()
    {
#if defined(_WIN32)
        struct Throttling
        {
            uint32_t version, controlled, on;
        } none{1u, 0x1u | 0x4u, 0u}; // the speed of the processor and the timers
        constexpr int kPowerThrottling = 4;
        using SetInformation = int(__stdcall *)(void *, int, void *, unsigned long);
        if (const auto set = reinterpret_cast<SetInformation>(GetProcAddress(GetModuleHandleA("kernel32.dll"), "SetProcessInformation"))) // since Windows 8
            set(GetCurrentProcess(), kPowerThrottling, &none, sizeof(none));
#endif
    }

    // A recompiled game is hundreds of megabytes of code, and Windows leaves each page of a program on the disc until something in it
    // runs for the first time. A place of the game with much that is new stops then for a tenth of a second, reading them one by one.
    // This reads all of it when the program opens, in large pieces and out of the way.
    inline void readProgramAhead()
    {
#if defined(_WIN32)
        std::thread([]
        {
            const auto begin = std::chrono::steady_clock::now();
            struct Range
            {
                const void *address;
                size_t bytes;
            };
            using Prefetch = int(__stdcall *)(void *, uintptr_t, const Range *, unsigned long);
            const auto prefetch = reinterpret_cast<Prefetch>(GetProcAddress(GetModuleHandleA("kernel32.dll"), "PrefetchVirtualMemory")); // since Windows 8
            const auto *const program = static_cast<const uint8_t *>(GetModuleHandleA(nullptr));
            const auto number = [](const uint8_t *at, auto value) { return std::memcpy(&value, at, sizeof(value)), value; };

            // The sections, from the header that Windows loaded with the program.
            const uint8_t *const header = program + number(program + 0x3C, uint32_t{});
            const uint8_t *section = header + 24u + number(header + 20u, uint16_t{});
            constexpr uint32_t kDiscardable = 0x02000000u, kReadable = 0x40000000u;
            constexpr size_t kPiece = 8u << 20u, kPage = 4096u;
            size_t total = 0u;
            for (uint16_t left = number(header + 6u, uint16_t{}); left != 0u; --left, section += 40u)
            {
                if ((number(section + 36u, uint32_t{}) & (kDiscardable | kReadable)) != kReadable)
                    continue;
                const uint8_t *const first = program + number(section + 12u, uint32_t{});
                const size_t bytes = number(section + 8u, uint32_t{});
                for (size_t from = 0u; from < bytes; from += kPiece)
                {
                    const Range piece{first + from, std::min(kPiece, bytes - from)};
                    if (prefetch != nullptr)
                        prefetch(GetCurrentProcess(), 1u, &piece, 0u);
                    for (size_t page = 0u; page < piece.bytes; page += kPage)
                        static_cast<void>(static_cast<const volatile uint8_t *>(piece.address)[page]);
                }
                total += bytes;
            }
            if (std::getenv("PS2X_PERF_LOG") != nullptr)
                std::fprintf(stderr, "[program] %zu MB in memory after %.2f s\n", total >> 20u, std::chrono::duration<double>(std::chrono::steady_clock::now() - begin).count());
        }).detach();
#endif
    }
}
