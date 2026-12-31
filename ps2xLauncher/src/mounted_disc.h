#pragma once

#include "game_info.h"

#include <windows.h>

#include <virtdisk.h>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

namespace launcher
{
    // An image as a drive of Windows. That asks nobody for permission, and the disc goes away with the last handle to it: the game gets one
    // too, so its disc stays there for as long as it runs.
    // Windows is asked not to give it a letter: for each disc that arrives with one it opens a window with its files, over whatever one was
    // doing. The letter that the game needs is defined here, only for this user, and nobody is told of it.
    class MountedDisc
    {
    public:
        MountedDisc() = default;
        MountedDisc(const MountedDisc &) = delete;
        MountedDisc &operator=(const MountedDisc &) = delete;
        ~MountedDisc() { close(); }

        HANDLE handle() const { return m_disk; }

        // Where its files are, or nothing when Windows could not mount it.
        std::filesystem::path mount(const std::filesystem::path &image)
        {
            forgetOldLetters();
            VIRTUAL_STORAGE_TYPE type{VIRTUAL_STORAGE_TYPE_DEVICE_ISO, {0xec984aec, 0xa0f9, 0x47e9, {0x90, 0x1f, 0x71, 0x41, 0x5a, 0x66, 0x34, 0x5b}}}; // of Microsoft
            if (OpenVirtualDisk(&type, image.c_str(), VIRTUAL_DISK_ACCESS_ATTACH_RO | VIRTUAL_DISK_ACCESS_GET_INFO, OPEN_VIRTUAL_DISK_FLAG_NONE, nullptr, &m_disk) != ERROR_SUCCESS)
                m_disk = nullptr;
            wchar_t device[MAX_PATH]{};
            ULONG size = sizeof(device);
            if (m_disk != nullptr && AttachVirtualDisk(m_disk, nullptr, ATTACH_VIRTUAL_DISK_FLAG_READ_ONLY | ATTACH_VIRTUAL_DISK_FLAG_NO_DRIVE_LETTER, 0u, nullptr, nullptr) == ERROR_SUCCESS &&
                GetVirtualDiskPhysicalPath(m_disk, &size, device) == ERROR_SUCCESS)
            {
                m_device = L"\\Device\\" + std::wstring(device).substr(4u); // \\.\CDROM1 is \Device\CdRom1
                const DWORD taken = GetLogicalDrives();
                for (wchar_t letter = L'Z'; letter > L'C' && m_letter.empty(); --letter)
                {
                    const std::wstring name = {letter, L':'};
                    if ((taken >> (letter - L'A') & 1u) == 0u && DefineDosDeviceW(DDD_RAW_TARGET_PATH | DDD_NO_BROADCAST_SYSTEM, name.c_str(), m_device.c_str()))
                        m_letter = name;
                }
                const std::wstring root = m_letter + L"\\";
                for (int tries = 0; tries < 100 && !m_letter.empty(); ++tries, Sleep(100u)) // it takes a moment to be ready
                {
                    if (GetFileAttributesW((root + L"SYSTEM.CNF").c_str()) != INVALID_FILE_ATTRIBUTES)
                        return root;
                }
            }
            close();
            return {};
        }

    private:
        static void forget(const std::wstring &letter, const std::wstring &device) { DefineDosDeviceW(DDD_REMOVE_DEFINITION | DDD_RAW_TARGET_PATH | DDD_EXACT_MATCH_ON_REMOVE | DDD_NO_BROADCAST_SYSTEM, letter.c_str(), device.c_str()); }

        // Those of a launcher that somebody ended by force: letters of a disc drive that is not there any more.
        static void forgetOldLetters()
        {
            for (wchar_t letter[] = L"D:"; letter[0] <= L'Z'; ++letter[0])
            {
                wchar_t device[MAX_PATH]{};
                if (QueryDosDeviceW(letter, device, MAX_PATH) == 0u || _wcsnicmp(device, L"\\Device\\CdRom", 13u) != 0)
                    continue;
                const HANDLE drive = CreateFileW((L"\\\\.\\" + std::wstring(letter)).c_str(), 0u, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0u, nullptr);
                if (drive != INVALID_HANDLE_VALUE)
                    CloseHandle(drive);
                else if (GetLastError() == ERROR_FILE_NOT_FOUND || GetLastError() == ERROR_PATH_NOT_FOUND)
                    forget(letter, device);
            }
        }

        void close()
        {
            if (!m_letter.empty())
                forget(m_letter, m_device);
            m_letter.clear();
            if (m_disk != nullptr)
                CloseHandle(m_disk);
            m_disk = nullptr;
        }

        HANDLE m_disk = nullptr;
        std::wstring m_letter, m_device;
    };

    // A drive that has the disc already: the image is mounted, or it is the disc itself.
    inline std::filesystem::path driveWith(const GameInfo &game)
    {
        for (wchar_t root[] = L"A:\\"; root[0] <= L'Z'; ++root[0])
        {
            if (GetDriveTypeW(root) != DRIVE_CDROM)
                continue;
            std::ifstream in(std::filesystem::path(root) / game.program, std::ios::binary);
            const std::vector<char> program((std::istreambuf_iterator<char>(in)), {});
            if (!program.empty() && hexOf(sha256(program.data(), program.size())) == game.programHash)
                return root;
        }
        return {};
    }
}
