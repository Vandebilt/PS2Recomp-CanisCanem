#pragma once

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <vector>

#if defined(_WIN32)
extern "C"
{
    // As windows.h declares them; it cannot be included next to raylib.
    __declspec(dllimport) void *__stdcall MonitorFromWindow(void *, unsigned long);
    __declspec(dllimport) int __stdcall GetMonitorInfoW(void *, void *);
    __declspec(dllimport) int __stdcall EnumDisplaySettingsW(const wchar_t *, unsigned long, void *);
    __declspec(dllimport) long __stdcall ChangeDisplaySettingsExW(const wchar_t *, void *, void *, unsigned long, void *);
    __declspec(dllimport) long __stdcall SetWindowLongW(void *, int, long);
    __declspec(dllimport) int __stdcall SetWindowPos(void *, void *, int, int, int, int, unsigned int);
}
#endif

namespace ps2_host
{
    // The refreshes per second that a monitor should have so that each picture is seen for as long as the others, or 0 when those it has
    // will do or there is nothing better: at 180 a second, of 120 pictures one of each two would last twice as long as the other.
    inline int monitorRateFor(int pictures, int now, const std::vector<int> &rates)
    {
        const auto fits = [pictures](int rate) { return rate % pictures == 0 || (rate + 1) % pictures == 0; }; // 59 is said of 59.94
        if (pictures < 60 || now <= 0 || fits(now))
            return 0;
        int best = 0;
        for (const int rate : rates)
            best = fits(rate) ? std::max(best, rate) : best;
        return best;
    }

    // For tests while somebody uses the computer: a hidden window goes on the screen, so that it has the refreshes of the monitor, with only two
    // of its points in the corner, without a button in the task bar and without the keyboard.
    inline bool placeInCorner(void *window, int width, int height, int screenWidth, int screenHeight)
    {
#if defined(_WIN32)
        constexpr int kExtendedStyle = -20;
        constexpr long kToolWindow = 0x80l, kNoActivate = 0x08000000l;
        constexpr unsigned int kNoActivation = 0x10u, kShow = 0x40u;
        SetWindowLongW(window, kExtendedStyle, kToolWindow | kNoActivate);
        void *const topmost = reinterpret_cast<void *>(static_cast<intptr_t>(-1));
        return SetWindowPos(window, topmost, screenWidth - 2, screenHeight - 2, width, height, kNoActivation | kShow) != 0;
#else
        return static_cast<void>(window), static_cast<void>(width), static_cast<void>(height), static_cast<void>(screenWidth), static_cast<void>(screenHeight), false;
#endif
    }

    // Puts the monitor of the game at such a rate while it takes the whole screen. The change is of the kind that Windows undoes by itself when
    // the program ends, however it ends.
    class MonitorPace
    {
    public:
        // `pictures` 0: as the user has it. True when something changed. `onlyAsk`: only says whether it could be done.
        bool match(void *window, int pictures, bool onlyAsk = false)
        {
#if defined(_WIN32)
            struct Info // MONITORINFOEXW
            {
                uint32_t size;
                int32_t monitor[4], work[4];
                uint32_t flags;
                wchar_t device[32];
            } info = {sizeof(Info), {}, {}, 0u, {}};
            if (pictures == m_for || !GetMonitorInfoW(MonitorFromWindow(window, 2u), &info)) // the nearest
                return false;
            Mode now = blank(), other = blank();
            if (!EnumDisplaySettingsW(info.device, 0xFFFFFFFFu, &now)) // the current one
                return false;
            std::vector<int> rates;
            for (unsigned long i = 0u; EnumDisplaySettingsW(info.device, i, &other); ++i)
            {
                if (other.width == now.width && other.height == now.height && other.bits == now.bits)
                    rates.push_back(static_cast<int>(other.rate));
            }
            const int rate = monitorRateFor(pictures, static_cast<int>(now.rate), rates);
            constexpr unsigned long kTest = 2u, kTemporary = 4u;
            if (onlyAsk)
            {
                now.fields = kFields;
                now.rate = static_cast<uint32_t>(rate);
                return rate != 0 && ChangeDisplaySettingsExW(info.device, &now, nullptr, kTest, nullptr) == 0;
            }
            m_for = pictures;
            if (rate == 0 && !m_changed)
                return false;
            if (m_changed)
            {
                m_changed = false;
                ChangeDisplaySettingsExW(m_device, nullptr, nullptr, 0u, nullptr);
                m_for = -1; // and now from the user's
                return match(window, pictures) || true;
            }
            now.fields = kFields;
            now.rate = static_cast<uint32_t>(rate);
            m_changed = ChangeDisplaySettingsExW(info.device, &now, nullptr, kTemporary, nullptr) == 0;
            std::copy(std::begin(info.device), std::end(info.device), m_device);
            return m_changed;
#else
            static_cast<void>(window), static_cast<void>(pictures), static_cast<void>(onlyAsk);
            return false;
#endif
        }

        ~MonitorPace()
        {
#if defined(_WIN32)
            if (m_changed)
                ChangeDisplaySettingsExW(m_device, nullptr, nullptr, 0u, nullptr);
#endif
        }

    private:
        struct Mode // DEVMODEW
        {
            wchar_t device[32];
            uint16_t version, driver, size, extra;
            uint32_t fields, place[4];
            int16_t printer[5];
            wchar_t form[32];
            uint16_t inch;
            uint32_t bits, width, height, flags, rate, rest[8];
        };
#if defined(_WIN32)
        static_assert(sizeof(Mode) == 220u);
#endif
        static constexpr uint32_t kFields = 0x80000u | 0x100000u | 0x400000u; // width, height and rate

        static Mode blank()
        {
            Mode mode;
            std::memset(&mode, 0, sizeof(mode));
            mode.size = sizeof(Mode);
            return mode;
        }

        int m_for = 0;
        bool m_changed = false;
        wchar_t m_device[32] = {};
    };
}
