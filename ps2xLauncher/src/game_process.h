#pragma once

#include <windows.h>

#include <algorithm>
#include <cwchar>
#include <filesystem>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace launcher
{
    struct WithoutCase
    {
        bool operator()(const std::wstring &one, const std::wstring &other) const { return CompareStringOrdinal(one.c_str(), -1, other.c_str(), -1, TRUE) == CSTR_LESS_THAN; }
    };
    using Variables = std::map<std::wstring, std::wstring, WithoutCase>;

    // Those of Windows and `own`. What somebody left set for the runtime does not get to the game.
    inline std::wstring environmentWith(const Variables &own)
    {
        Variables all = own;
        wchar_t *const block = GetEnvironmentStringsW();
        for (const wchar_t *at = block; at != nullptr && *at != 0; at += std::wcslen(at) + 1u)
        {
            const std::wstring_view line(at);
            const size_t equals = line.find(L'=', 1u);
            if (equals != std::wstring_view::npos && !line.starts_with(L"PS2X_"))
                all.emplace(line.substr(0u, equals), line.substr(equals + 1u));
        }
        FreeEnvironmentStringsW(block);
        std::wstring text;
        for (const auto &[name, value] : all)
            (text += name + L'=' + value) += L'\0';
        return text += L'\0';
    }

    // The game reads its paths in the code page of Windows. One with letters from outside of it goes by its short name.
    inline std::filesystem::path forTheGame(const std::filesystem::path &path)
    {
        BOOL lost = FALSE;
        wchar_t brief[MAX_PATH];
        if (GetACP() == CP_UTF8 || WideCharToMultiByte(CP_ACP, WC_NO_BEST_FIT_CHARS, path.c_str(), -1, nullptr, 0, nullptr, &lost) == 0 || !lost)
            return path;
        const DWORD length = GetShortPathNameW(path.c_str(), brief, MAX_PATH);
        return length != 0u && length < MAX_PATH ? std::filesystem::path(brief) : path;
    }

    class GameProcess
    {
    public:
        GameProcess() = default;
        GameProcess(const GameProcess &) = delete;
        GameProcess &operator=(const GameProcess &) = delete;
        ~GameProcess()
        {
            if (m_process.hProcess != nullptr)
                CloseHandle(m_process.hProcess);
        }

        // In `folder`, where what it says is left. `disk`: a handle for it to keep.
        bool start(const std::filesystem::path &executable, const std::filesystem::path &program, const std::filesystem::path &folder, const Variables &variables, HANDLE disk)
        {
            SECURITY_ATTRIBUTES shared{sizeof(shared), nullptr, TRUE};
            const auto open = [&](const std::filesystem::path &path, DWORD access, DWORD how)
            { return CreateFileW(path.c_str(), access, FILE_SHARE_READ | FILE_SHARE_WRITE, &shared, how, FILE_ATTRIBUTE_NORMAL, nullptr); };
            std::vector<HANDLE> handles = {open(L"NUL", GENERIC_READ, OPEN_EXISTING), open(folder / "stdout.log", GENERIC_WRITE, CREATE_ALWAYS), open(folder / "stderr.log", GENERIC_WRITE, CREATE_ALWAYS)};
            const bool opened = std::ranges::find(handles, INVALID_HANDLE_VALUE) == handles.end();
            if (disk != nullptr && SetHandleInformation(disk, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT))
                handles.push_back(disk);

            // Only these handles, and none of the others that the launcher may have.
            SIZE_T size = 0u;
            InitializeProcThreadAttributeList(nullptr, 1u, 0u, &size);
            std::vector<uint8_t> room(size);
            STARTUPINFOEXW startup{};
            startup.StartupInfo.cb = sizeof(startup);
            startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
            startup.StartupInfo.hStdInput = handles[0];
            startup.StartupInfo.hStdOutput = handles[1];
            startup.StartupInfo.hStdError = handles[2];
            startup.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(room.data());
            std::wstring command = L"\"" + executable.wstring() + L"\" \"" + program.wstring() + L"\"", environment = environmentWith(variables);
            const bool started = opened && InitializeProcThreadAttributeList(startup.lpAttributeList, 1u, 0u, &size) &&
                                 UpdateProcThreadAttribute(startup.lpAttributeList, 0u, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, handles.data(), handles.size() * sizeof(HANDLE), nullptr, nullptr) &&
                                 CreateProcessW(executable.c_str(), command.data(), nullptr, nullptr, TRUE, EXTENDED_STARTUPINFO_PRESENT | CREATE_UNICODE_ENVIRONMENT | CREATE_NO_WINDOW, environment.data(), folder.c_str(), &startup.StartupInfo, &m_process);
            for (size_t i = 0u; i < 3u; ++i)
            {
                if (handles[i] != INVALID_HANDLE_VALUE)
                    CloseHandle(handles[i]);
            }
            if (started)
            {
                CloseHandle(m_process.hThread);
                AllowSetForegroundWindow(m_process.dwProcessId);
            }
            return started;
        }

        // True when it has ended, and then `code` is how: 0 when somebody closed it.
        bool ended(DWORD patience, DWORD &code) const { return WaitForSingleObject(m_process.hProcess, patience) == WAIT_OBJECT_0 && GetExitCodeProcess(m_process.hProcess, &code); }

        HWND window() const
        {
            std::pair<DWORD, HWND> wanted{m_process.dwProcessId, nullptr};
            EnumWindows([](HWND window, LPARAM data) -> BOOL
                        {
                            auto &[process, found] = *reinterpret_cast<std::pair<DWORD, HWND> *>(data);
                            DWORD owner = 0u;
                            GetWindowThreadProcessId(window, &owner);
                            if (owner == process && IsWindowVisible(window))
                                found = window;
                            return found == nullptr; }, reinterpret_cast<LPARAM>(&wanted));
            return wanted.second;
        }

    private:
        PROCESS_INFORMATION m_process{};
    };
}
