#include "MiniTest.h"
#include "ps2_runtime.h"
#include "ps2_syscalls.h"
#include "ps2_stubs.h"
#include "ps2_iop_host.h"
#include "emulator/core/iop_cpu.h"
#include "emulator/core/iop_kernel.h"
#include "emulator/core/iop_memory.h"
#include "emulator/imports/iop_cdvd.h"
#include "ps2x/iop/disc_replacements.h"

#include <ctime>
#include <filesystem>
#include <fstream>
#include <string>
#include <utility>
#include <vector>
#include <cstring>
#include <cstdlib>
#include <chrono>

using namespace ps2_syscalls;

namespace
{
    // Guest memory address ranges for test data
    constexpr uint32_t GUEST_STRING_AREA_START = 0x1000;
    constexpr uint32_t GUEST_BUFFER_AREA_START = 0x2000;
    constexpr uint32_t GUEST_STACK_AREA_START = 0x6000;
    constexpr uint32_t GUEST_MC_SYNC_CMD_ADDR = GUEST_BUFFER_AREA_START + 0x1C00;
    constexpr uint32_t GUEST_MC_SYNC_RESULT_ADDR = GUEST_BUFFER_AREA_START + 0x1C04;
    constexpr uint32_t GUEST_MC_TABLE_ADDR = GUEST_BUFFER_AREA_START + 0x2000;
    
    // Common file I/O flag combinations
    constexpr uint32_t PS2_FIO_WRITE_CREATE_TRUNC = 
        PS2_FIO_O_WRONLY | PS2_FIO_O_CREAT | PS2_FIO_O_TRUNC;

    struct SceMcStDateTime
    {
        uint8_t resv2;
        uint8_t sec;
        uint8_t min;
        uint8_t hour;
        uint8_t day;
        uint8_t month;
        uint16_t year;
    };

    struct SceMcTblGetDir
    {
        SceMcStDateTime create;
        SceMcStDateTime modify;
        uint32_t fileSizeByte;
        uint16_t attrFile;
        uint16_t reserve1;
        uint32_t reserve2;
        uint32_t pdaAplNo;
        char entryName[32];
    };

    static_assert(sizeof(SceMcTblGetDir) == 64, "sceMcTblGetDir size mismatch");

    struct GuestIoStat
    {
        uint32_t mode;
        uint32_t attr;
        uint32_t size;
        uint8_t ctime[8];
        uint8_t atime[8];
        uint8_t mtime[8];
        uint32_t hisize;
    };

    static_assert(sizeof(GuestIoStat) == 40u);

    void setRegU32(R5900Context &ctx, int reg, uint32_t value)
    {
        ctx.r[reg] = _mm_set_epi64x(0, static_cast<int64_t>(value));
    }

    int32_t getRegS32(const R5900Context *ctx, int reg)
    {
        return static_cast<int32_t>(::getRegU32(ctx, reg));
    }

    void writeGuestString(uint8_t *rdram, uint32_t addr, const std::string &value)
    {
        std::memcpy(rdram + addr, value.c_str(), value.size() + 1);
    }

    void writeGuestU32(uint8_t *rdram, uint32_t addr, uint32_t value)
    {
        std::memcpy(rdram + addr, &value, sizeof(value));
    }

    int32_t readGuestS32(const uint8_t *rdram, uint32_t addr)
    {
        int32_t value = 0;
        std::memcpy(&value, rdram + addr, sizeof(value));
        return value;
    }

    uint32_t readGuestU32(const uint8_t *rdram, uint32_t addr)
    {
        uint32_t value = 0;
        std::memcpy(&value, rdram + addr, sizeof(value));
        return value;
    }

    void clearContext(R5900Context &ctx)
    {
        std::memset(&ctx, 0, sizeof(ctx));
    }

    int32_t syncMc(std::vector<uint8_t> &rdram, int32_t *cmdOut = nullptr)
    {
        R5900Context syncCtx{};
        setRegU32(syncCtx, 4, 0u);
        setRegU32(syncCtx, 5, GUEST_MC_SYNC_CMD_ADDR);
        setRegU32(syncCtx, 6, GUEST_MC_SYNC_RESULT_ADDR);
        ps2_stubs::sceMcSync(rdram.data(), &syncCtx, nullptr);

        if (cmdOut)
        {
            *cmdOut = readGuestS32(rdram.data(), GUEST_MC_SYNC_CMD_ADDR);
        }
        return readGuestS32(rdram.data(), GUEST_MC_SYNC_RESULT_ADDR);
    }

    struct TempPaths
    {
        std::filesystem::path base;
        std::filesystem::path mcRoot;
        std::filesystem::path cdRoot;

        ~TempPaths()
        {
            std::error_code ec;
            std::filesystem::remove_all(base, ec);
        }
    };

    TempPaths makeTempPaths()
    {
        TempPaths paths;
        const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
        paths.base = std::filesystem::temp_directory_path()
                   / ("ps2recomp-mc0-" + std::to_string(now));
        paths.mcRoot = paths.base / "mcroot";
        paths.cdRoot = paths.base / "cdroot";
        std::filesystem::create_directories(paths.mcRoot);
        std::filesystem::create_directories(paths.cdRoot);
        return paths;
    }

    struct TestContext
    {
        TempPaths paths;
        std::vector<uint8_t> rdram;
        R5900Context ctx;
        PS2Runtime runtime;

        TestContext() : paths(makeTempPaths()), rdram(PS2_RAM_SIZE, 0)
        {
            PS2Runtime::IoPaths ioPaths;
            ioPaths.elfDirectory = paths.cdRoot;
            ioPaths.hostRoot = paths.cdRoot;
            ioPaths.cdRoot = paths.cdRoot;
            ioPaths.mcRoot = paths.mcRoot;
            PS2Runtime::setIoPaths(ioPaths);
        }
    };
}

void register_ps2_runtime_io_tests()
{
    MiniTest::Case("PS2RuntimeIO", [](TestCase &tc)
    {
#if AGRESSIVE_LOGS
        tc.Run("Generated-function call tracing is opt-in", [](TestCase &t)
        {
            if (std::getenv("PS2X_TRACE_CALLS") != nullptr)
                return;
            t.IsFalse(ps2_log::trace_calls_enabled(), "call tracing must stay off without PS2X_TRACE_CALLS");
            const int before = ps2_log::depth();
            {
                PS_LOG_ENTRY("trace_probe");
                t.Equals(ps2_log::depth(), before, "a disabled trace must not track call depth");
            }
            t.Equals(ps2_log::depth(), before, "a disabled trace must not unwind call depth");
        });
#endif

        tc.Run("ROM0 ROMVER is exposed as the 14-byte firmware pseudo-file", [](TestCase &t)
        {
            TestContext test;
            constexpr uint32_t kPathAddr = GUEST_STRING_AREA_START;
            constexpr uint32_t kBufferAddr = GUEST_BUFFER_AREA_START;
            constexpr char kExpectedRomVersion[] = "0200AC20040614";
            static_assert(sizeof(kExpectedRomVersion) - 1u == 14u);

            writeGuestString(test.rdram.data(), kPathAddr, "rom0:ROMVER");
            std::memset(test.rdram.data() + kBufferAddr, 0xA5, 16u);
            setRegU32(test.ctx, 4, kPathAddr);
            setRegU32(test.ctx, 5, PS2_FIO_O_RDONLY);
            fioOpen(test.rdram.data(), &test.ctx, &test.runtime);
            const int32_t fd = getRegS32(&test.ctx, 2);
            t.IsTrue(fd >= 0, "fioOpen should recognize rom0:ROMVER without a host file");

            setRegU32(test.ctx, 4, static_cast<uint32_t>(fd));
            setRegU32(test.ctx, 5, kBufferAddr);
            setRegU32(test.ctx, 6, 14u);
            fioRead(test.rdram.data(), &test.ctx, &test.runtime);
            t.Equals(getRegS32(&test.ctx, 2), 14, "fioRead should return the complete ROMVER payload");
            t.IsTrue(std::memcmp(test.rdram.data() + kBufferAddr,
                                 kExpectedRomVersion,
                                 sizeof(kExpectedRomVersion) - 1u) == 0,
                     "ROMVER should use the normal consumer-console format");
            t.Equals(static_cast<uint32_t>(test.rdram[kBufferAddr + 14u]), 0xA5u,
                     "ROMVER reads must not append a terminator");

            setRegU32(test.ctx, 4, static_cast<uint32_t>(fd));
            fioClose(test.rdram.data(), &test.ctx, &test.runtime);
            t.Equals(getRegS32(&test.ctx, 2), 0, "fioClose should release the ROMVER descriptor");
        });

        tc.Run("ROM0 profiles can extend and override files without a BIOS", [](TestCase &t)
        {
            PS2RomProfile profile;
            profile.id = "runtime-io-test";
            profile.provider = "test-extension";
            profile.matcher.elfName = "rom_profile_test.elf";
            profile.files["CONFIG"] = {'p', 'r', 'o', 'f', 'i', 'l', 'e'};
            profile.files["ROMVER"] = {'9', '9', '9', '9', 'T', '2', '0', '2', '6', '0', '8', '2', '4', 'X'};
            PS2RomDevice::registerProfile(std::move(profile));

            TestContext test;
            std::string error;
            t.IsTrue(test.runtime.romDevice().configure({"rom_profile_test.elf", 0u, 0u}, &error),
                     "a uniquely matched ROM0 profile should configure");
            t.Equals(std::string(test.runtime.romDevice().activeProvider()), std::string("test-extension"),
                     "the selected ROM0 profile should expose its provider");

            constexpr uint32_t kPathAddr = GUEST_STRING_AREA_START;
            constexpr uint32_t kBufferAddr = GUEST_BUFFER_AREA_START;
            writeGuestString(test.rdram.data(), kPathAddr, "rom0:CONFIG");
            setRegU32(test.ctx, 4, kPathAddr);
            setRegU32(test.ctx, 5, PS2_FIO_O_RDONLY);
            fioOpen(test.rdram.data(), &test.ctx, &test.runtime);
            const int32_t fd = getRegS32(&test.ctx, 2);
            t.IsTrue(fd >= 0, "a profile-provided ROM0 file should open through normal FileIO");

            setRegU32(test.ctx, 4, static_cast<uint32_t>(fd));
            setRegU32(test.ctx, 5, kBufferAddr);
            setRegU32(test.ctx, 6, 7u);
            fioRead(test.rdram.data(), &test.ctx, &test.runtime);
            t.Equals(getRegS32(&test.ctx, 2), 7, "profile-provided ROM0 bytes should be readable");
            t.IsTrue(std::memcmp(test.rdram.data() + kBufferAddr, "profile", 7u) == 0,
                     "ROM0 profile contents should reach the guest unchanged");

            setRegU32(test.ctx, 4, static_cast<uint32_t>(fd));
            fioClose(test.rdram.data(), &test.ctx, &test.runtime);
        });

        tc.Run("ROM0 uses VFS stat and per-runtime descriptors", [](TestCase &t)
        {
            TestContext owner;
            TestContext other;
            constexpr uint32_t kPathAddr = GUEST_STRING_AREA_START;
            constexpr uint32_t kBufferAddr = GUEST_BUFFER_AREA_START;
            constexpr uint32_t kStatAddr = GUEST_BUFFER_AREA_START + 0x100u;
            writeGuestString(owner.rdram.data(), kPathAddr, "rom0:ROMVER");

            setRegU32(owner.ctx, 4, kPathAddr);
            setRegU32(owner.ctx, 5, PS2_FIO_O_RDONLY);
            fioOpen(owner.rdram.data(), &owner.ctx, &owner.runtime);
            const int32_t fd = getRegS32(&owner.ctx, 2);
            t.IsTrue(fd >= 3, "ROM0 should return a normal VFS descriptor");

            setRegU32(owner.ctx, 4, static_cast<uint32_t>(fd));
            setRegU32(owner.ctx, 5, kBufferAddr);
            setRegU32(owner.ctx, 6, 4u);
            fioRead(owner.rdram.data(), &owner.ctx, &other.runtime);
            t.Equals(getRegS32(&owner.ctx, 2), -1,
                     "a descriptor must not leak into a different runtime instance");

            setRegU32(owner.ctx, 4, kPathAddr);
            setRegU32(owner.ctx, 5, kStatAddr);
            fioGetstat(owner.rdram.data(), &owner.ctx, &owner.runtime);
            t.Equals(getRegS32(&owner.ctx, 2), 0, "fioGetstat should see ROM0 virtual files");
            GuestIoStat stat{};
            std::memcpy(&stat, owner.rdram.data() + kStatAddr, sizeof(stat));
            t.Equals(stat.size, 14u, "ROMVER stat should report its exact payload size");
            t.Equals(stat.mode & 0x38u, 0x10u, "ROMVER should be reported as an ioman regular file");

            setRegU32(owner.ctx, 4, static_cast<uint32_t>(fd));
            fioClose(owner.rdram.data(), &owner.ctx, &owner.runtime);
        });

        tc.Run("mc0 directory creation", [](TestCase &t)
        {
            TestContext test;

            const std::string dirPath = "mc0:/SAVEDATA";
            const uint32_t dirAddr = GUEST_STRING_AREA_START;
            writeGuestString(test.rdram.data(), dirAddr, dirPath);

            setRegU32(test.ctx, 4, dirAddr);
            fioMkdir(test.rdram.data(), &test.ctx, &test.runtime);
            
            const int32_t result = getRegS32(&test.ctx, 2);
            t.IsTrue(result >= 0, "fioMkdir should succeed for mc0: directory");

            const std::filesystem::path expected = test.paths.mcRoot / "SAVEDATA";
            t.IsTrue(std::filesystem::exists(expected), 
                "Directory should exist under mcRoot");
            t.IsTrue(std::filesystem::is_directory(expected), 
                "Created path should be a directory");
        });

        tc.Run("the clock of the console keeps the time of Japan", [](TestCase &t)
        {
            TestContext test;
            constexpr uint32_t kClock = 0x00200000u;
            const std::time_t before = std::time(nullptr);
            setRegU32(test.ctx, 4, kClock);
            ps2_stubs::sceCdReadClock(test.rdram.data(), &test.ctx, nullptr);
            const std::time_t after = std::time(nullptr);
            t.Equals(getRegS32(&test.ctx, 2), 1, "the clock should be read");
            const auto bcd = [&](uint32_t i) { return (test.rdram[kClock + i] >> 4) * 10 + (test.rdram[kClock + i] & 15); };
            // seconds since 1970, from a date in Japan
            int year = 2000 + bcd(7), month = bcd(6);
            const int day = bcd(5), y = month <= 2 ? year - 1 : year, m = month <= 2 ? month + 9 : month - 3;
            const int64_t days = 365ll * y + y / 4 - y / 100 + y / 400 + (153 * m + 2) / 5 + day - 1 - 719468;
            const int64_t moment = days * 86400 + bcd(3) * 3600 + bcd(2) * 60 + bcd(1) - 9 * 3600;
            t.IsTrue(moment >= static_cast<int64_t>(before) && moment <= static_cast<int64_t>(after), "nine hours ahead of Greenwich, whatever the time zone of the host");
        });

        tc.Run("the memory cards can live in a folder of their own, wherever the game is started from", [](TestCase &t)
        {
            TestContext test;
            PS2Runtime runtime;
            const std::filesystem::path cards = test.paths.base / "saved games";
#if defined(_WIN32)
            _putenv_s("PS2X_MEMORY_CARDS", cards.string().c_str());
#else
            setenv("PS2X_MEMORY_CARDS", cards.string().c_str(), 1);
#endif
            PS2Runtime::configureIoPathsFromElf((test.paths.cdRoot / "SLUS_000.00").string());
            const std::filesystem::path root = PS2Runtime::getIoPaths().mcRoot;
#if defined(_WIN32)
            _putenv_s("PS2X_MEMORY_CARDS", "");
#else
            unsetenv("PS2X_MEMORY_CARDS");
#endif
            t.IsTrue(root == (cards / "mc0").lexically_normal(), "the first card should be there: " + root.string());
            PS2Runtime::configureIoPathsFromElf((test.paths.cdRoot / "SLUS_000.00").string());
            t.IsTrue(PS2Runtime::getIoPaths().mcRoot == (test.paths.cdRoot / "mc0").lexically_normal(), "without it, next to the game as before");
        });

        tc.Run("mc0 file write operations", [](TestCase &t)
        {
            TestContext test;

            // Setup: create directory first
            const std::string dirPath = "mc0:/SAVEDATA";
            const uint32_t dirAddr = GUEST_STRING_AREA_START;
            writeGuestString(test.rdram.data(), dirAddr, dirPath);
            setRegU32(test.ctx, 4, dirAddr);
            fioMkdir(test.rdram.data(), &test.ctx, &test.runtime);

            // Test: open file for writing
            const std::string filePath = "mc0:/SAVEDATA/test.txt";
            const uint32_t fileAddr = GUEST_STRING_AREA_START + 0x100;
            writeGuestString(test.rdram.data(), fileAddr, filePath);

            setRegU32(test.ctx, 4, fileAddr);
            setRegU32(test.ctx, 5, PS2_FIO_WRITE_CREATE_TRUNC);
            fioOpen(test.rdram.data(), &test.ctx, &test.runtime);
            
            const int32_t fd = getRegS32(&test.ctx, 2);
            t.IsTrue(fd >= 0, "fioOpen should return valid file descriptor");

            // Write payload
            const std::string payload = "hello mc0";
            const uint32_t bufAddr = GUEST_BUFFER_AREA_START;
            std::memcpy(test.rdram.data() + bufAddr, payload.data(), payload.size());

            setRegU32(test.ctx, 4, static_cast<uint32_t>(fd));
            setRegU32(test.ctx, 5, bufAddr);
            setRegU32(test.ctx, 6, static_cast<uint32_t>(payload.size()));
            fioWrite(test.rdram.data(), &test.ctx, &test.runtime);
            
            const int32_t bytesWritten = getRegS32(&test.ctx, 2);
            t.Equals(bytesWritten, static_cast<int32_t>(payload.size()), 
                "fioWrite should write all bytes");

            // Close file
            setRegU32(test.ctx, 4, static_cast<uint32_t>(fd));
            fioClose(test.rdram.data(), &test.ctx, &test.runtime);
            
            const int32_t closeResult = getRegS32(&test.ctx, 2);
            t.IsTrue(closeResult >= 0, "fioClose should succeed");

            // Verify on host filesystem
            const std::filesystem::path expectedPath = 
                test.paths.mcRoot / "SAVEDATA" / "test.txt";
            t.IsTrue(std::filesystem::exists(expectedPath), 
                "File should exist under mcRoot");

            std::ifstream in(expectedPath, std::ios::binary);
            std::string readback(
                (std::istreambuf_iterator<char>(in)), 
                std::istreambuf_iterator<char>());
            t.Equals(readback, payload, "File content should match written payload");
        });

        tc.Run("mc0 file read operations", [](TestCase &t)
        {
            TestContext test;

            // Setup: create directory and write file
            const std::string dirPath = "mc0:/SAVEDATA";
            const uint32_t dirAddr = GUEST_STRING_AREA_START;
            writeGuestString(test.rdram.data(), dirAddr, dirPath);
            setRegU32(test.ctx, 4, dirAddr);
            fioMkdir(test.rdram.data(), &test.ctx, &test.runtime);

            const std::string filePath = "mc0:/SAVEDATA/test.txt";
            const uint32_t fileAddr = GUEST_STRING_AREA_START + 0x100;
            writeGuestString(test.rdram.data(), fileAddr, filePath);

            // Write data
            const std::string payload = "hello mc0 read test";
            const uint32_t writeBufAddr = GUEST_BUFFER_AREA_START;
            std::memcpy(test.rdram.data() + writeBufAddr, payload.data(), payload.size());

            setRegU32(test.ctx, 4, fileAddr);
            setRegU32(test.ctx, 5, PS2_FIO_WRITE_CREATE_TRUNC);
            fioOpen(test.rdram.data(), &test.ctx, &test.runtime);
            int32_t fd = getRegS32(&test.ctx, 2);

            setRegU32(test.ctx, 4, static_cast<uint32_t>(fd));
            setRegU32(test.ctx, 5, writeBufAddr);
            setRegU32(test.ctx, 6, static_cast<uint32_t>(payload.size()));
            fioWrite(test.rdram.data(), &test.ctx, &test.runtime);

            setRegU32(test.ctx, 4, static_cast<uint32_t>(fd));
            fioClose(test.rdram.data(), &test.ctx, &test.runtime);

            // Test: read back via fioRead
            setRegU32(test.ctx, 4, fileAddr);
            setRegU32(test.ctx, 5, PS2_FIO_O_RDONLY);
            fioOpen(test.rdram.data(), &test.ctx, &test.runtime);
            fd = getRegS32(&test.ctx, 2);
            t.IsTrue(fd >= 0, "fioOpen for reading should succeed");

            // Read into different buffer area
            const uint32_t readBufAddr = GUEST_BUFFER_AREA_START + 0x1000;
            std::memset(test.rdram.data() + readBufAddr, 0, payload.size());

            setRegU32(test.ctx, 4, static_cast<uint32_t>(fd));
            setRegU32(test.ctx, 5, readBufAddr);
            setRegU32(test.ctx, 6, static_cast<uint32_t>(payload.size()));
            fioRead(test.rdram.data(), &test.ctx, &test.runtime);

            const int32_t bytesRead = getRegS32(&test.ctx, 2);
            t.Equals(bytesRead, static_cast<int32_t>(payload.size()), 
                "fioRead should read all bytes");

            std::string readback(
                reinterpret_cast<const char*>(test.rdram.data() + readBufAddr),
                payload.size()
            );
            t.Equals(readback, payload, "fioRead content should match original");

            setRegU32(test.ctx, 4, static_cast<uint32_t>(fd));
            fioClose(test.rdram.data(), &test.ctx, &test.runtime);
        });

        tc.Run("mc0 paths isolated from cdRoot", [](TestCase &t)
        {
            TestContext test;

            const std::string dirPath = "mc0:/ISOLATED";
            const std::string filePath = "mc0:/ISOLATED/test.txt";
            const uint32_t dirAddr = GUEST_STRING_AREA_START;
            const uint32_t fileAddr = GUEST_STRING_AREA_START + 0x100;
            
            writeGuestString(test.rdram.data(), dirAddr, dirPath);
            writeGuestString(test.rdram.data(), fileAddr, filePath);

            // Create directory and file on mc0:
            setRegU32(test.ctx, 4, dirAddr);
            fioMkdir(test.rdram.data(), &test.ctx, &test.runtime);

            setRegU32(test.ctx, 4, fileAddr);
            setRegU32(test.ctx, 5, PS2_FIO_WRITE_CREATE_TRUNC);
            fioOpen(test.rdram.data(), &test.ctx, &test.runtime);
            const int32_t fd = getRegS32(&test.ctx, 2);

            const std::string payload = "isolation test";
            const uint32_t bufAddr = GUEST_BUFFER_AREA_START;
            std::memcpy(test.rdram.data() + bufAddr, payload.data(), payload.size());

            setRegU32(test.ctx, 4, static_cast<uint32_t>(fd));
            setRegU32(test.ctx, 5, bufAddr);
            setRegU32(test.ctx, 6, static_cast<uint32_t>(payload.size()));
            fioWrite(test.rdram.data(), &test.ctx, &test.runtime);

            setRegU32(test.ctx, 4, static_cast<uint32_t>(fd));
            fioClose(test.rdram.data(), &test.ctx, &test.runtime);

            // Verify isolation
            const std::filesystem::path expectedMc = 
                test.paths.mcRoot / "ISOLATED" / "test.txt";
            const std::filesystem::path unexpectedCd = 
                test.paths.cdRoot / "ISOLATED" / "test.txt";

            t.IsTrue(std::filesystem::exists(expectedMc), 
                "mc0: file should exist under mcRoot");
            t.IsFalse(std::filesystem::exists(unexpectedCd), 
                "mc0: file should NOT exist under cdRoot");

            // Verify mcRoot directory structure
            t.IsTrue(std::filesystem::exists(test.paths.mcRoot / "ISOLATED"), 
                "mc0: directory should exist under mcRoot");
            t.IsFalse(std::filesystem::exists(test.paths.cdRoot / "ISOLATED"), 
                "mc0: directory should NOT exist under cdRoot");
        });

        tc.Run("sceMc open write read and close roundtrip through sync", [](TestCase &t)
        {
            TestContext test;

            const uint32_t dirAddr = GUEST_STRING_AREA_START + 0x400;
            const uint32_t fileAddr = GUEST_STRING_AREA_START + 0x500;
            const uint32_t writeBufAddr = GUEST_BUFFER_AREA_START + 0x300;
            const uint32_t readBufAddr = GUEST_BUFFER_AREA_START + 0x500;
            const std::string payload = "libmc roundtrip";

            writeGuestString(test.rdram.data(), dirAddr, "/SAVEDATA");
            writeGuestString(test.rdram.data(), fileAddr, "/SAVEDATA/test.bin");
            std::memcpy(test.rdram.data() + writeBufAddr, payload.data(), payload.size());

            clearContext(test.ctx);
            setRegU32(test.ctx, 4, 0u);
            setRegU32(test.ctx, 5, 0u);
            setRegU32(test.ctx, 6, dirAddr);
            ps2_stubs::sceMcMkdir(test.rdram.data(), &test.ctx, nullptr);
            t.Equals(getRegS32(&test.ctx, 2), 0, "sceMcMkdir should dispatch successfully");

            int32_t cmd = 0;
            t.Equals(syncMc(test.rdram, &cmd), 0, "sceMcMkdir should finish successfully");
            t.Equals(cmd, 0x0B, "sceMcSync should report MKDIR as the last command");

            clearContext(test.ctx);
            setRegU32(test.ctx, 4, 0u);
            setRegU32(test.ctx, 5, 0u);
            setRegU32(test.ctx, 6, fileAddr);
            setRegU32(test.ctx, 7, PS2_FIO_O_RDWR | PS2_FIO_O_CREAT | PS2_FIO_O_TRUNC);
            ps2_stubs::sceMcOpen(test.rdram.data(), &test.ctx, nullptr);
            t.Equals(getRegS32(&test.ctx, 2), 0, "sceMcOpen should dispatch successfully");

            const int32_t fd = syncMc(test.rdram, &cmd);
            t.IsTrue(fd > 0, "sceMcOpen should produce a positive descriptor in sceMcSync");
            t.Equals(cmd, 0x02, "sceMcSync should report OPEN as the last command");

            clearContext(test.ctx);
            setRegU32(test.ctx, 4, static_cast<uint32_t>(fd));
            setRegU32(test.ctx, 5, writeBufAddr);
            setRegU32(test.ctx, 6, static_cast<uint32_t>(payload.size()));
            ps2_stubs::sceMcWrite(test.rdram.data(), &test.ctx, nullptr);
            t.Equals(syncMc(test.rdram, &cmd), static_cast<int32_t>(payload.size()),
                     "sceMcWrite should report the full byte count via sceMcSync");
            t.Equals(cmd, 0x06, "sceMcSync should report WRITE as the last command");

            clearContext(test.ctx);
            setRegU32(test.ctx, 4, static_cast<uint32_t>(fd));
            setRegU32(test.ctx, 5, 0u);
            setRegU32(test.ctx, 6, PS2_FIO_SEEK_SET);
            ps2_stubs::sceMcSeek(test.rdram.data(), &test.ctx, nullptr);
            t.Equals(syncMc(test.rdram, &cmd), 0, "sceMcSeek should rewind to offset zero");
            t.Equals(cmd, 0x04, "sceMcSync should report SEEK as the last command");

            std::memset(test.rdram.data() + readBufAddr, 0, payload.size());
            clearContext(test.ctx);
            setRegU32(test.ctx, 4, static_cast<uint32_t>(fd));
            setRegU32(test.ctx, 5, readBufAddr);
            setRegU32(test.ctx, 6, static_cast<uint32_t>(payload.size()));
            ps2_stubs::sceMcRead(test.rdram.data(), &test.ctx, nullptr);
            t.Equals(syncMc(test.rdram, &cmd), static_cast<int32_t>(payload.size()),
                     "sceMcRead should report the full byte count via sceMcSync");
            t.Equals(cmd, 0x05, "sceMcSync should report READ as the last command");

            std::string readback(reinterpret_cast<const char *>(test.rdram.data() + readBufAddr), payload.size());
            t.Equals(readback, payload, "sceMcRead should fill the guest buffer with the written payload");

            clearContext(test.ctx);
            setRegU32(test.ctx, 4, static_cast<uint32_t>(fd));
            ps2_stubs::sceMcClose(test.rdram.data(), &test.ctx, nullptr);
            t.Equals(syncMc(test.rdram, &cmd), 0, "sceMcClose should finish successfully");
            t.Equals(cmd, 0x03, "sceMcSync should report CLOSE as the last command");

            const std::filesystem::path hostPath = test.paths.mcRoot / "SAVEDATA" / "test.bin";
            t.IsTrue(std::filesystem::exists(hostPath), "sceMcOpen/sceMcWrite should create the host file under mcRoot");
        });

        tc.Run("sceMcGetDir includes dot entries and file metadata", [](TestCase &t)
        {
            TestContext test;

            std::filesystem::create_directories(test.paths.mcRoot / "SAVEDATA");
            const std::string hostPayload = "abc123";
            {
                std::ofstream out(test.paths.mcRoot / "SAVEDATA" / "game.dat", std::ios::binary);
                out.write(hostPayload.data(), static_cast<std::streamsize>(hostPayload.size()));
            }

            const uint32_t patternAddr = GUEST_STRING_AREA_START + 0x700;
            writeGuestString(test.rdram.data(), patternAddr, "/SAVEDATA/*");

            clearContext(test.ctx);
            setRegU32(test.ctx, 4, 0u);
            setRegU32(test.ctx, 5, 0u);
            setRegU32(test.ctx, 6, patternAddr);
            setRegU32(test.ctx, 7, 0u);
            // EE n32 ABI: arguments 5 and 6 travel in $t0/$t1
            setRegU32(test.ctx, 8, 8u);
            setRegU32(test.ctx, 9, GUEST_MC_TABLE_ADDR);

            ps2_stubs::sceMcGetDir(test.rdram.data(), &test.ctx, nullptr);

            int32_t cmd = 0;
            const int32_t entryCount = syncMc(test.rdram, &cmd);
            t.Equals(cmd, 0x0D, "sceMcSync should report GETDIR as the last command");
            t.Equals(entryCount, 3, "sceMcGetDir should return '.', '..', and the matching file");

            const auto *entries = reinterpret_cast<const SceMcTblGetDir *>(test.rdram.data() + GUEST_MC_TABLE_ADDR);
            t.Equals(std::string(entries[0].entryName), std::string("."), "sceMcGetDir should return '.' first");
            t.Equals(std::string(entries[1].entryName), std::string(".."), "sceMcGetDir should return '..' second");
            t.Equals(std::string(entries[2].entryName), std::string("game.dat"), "sceMcGetDir should include the matching file entry");
            t.Equals(entries[2].fileSizeByte, static_cast<uint32_t>(hostPayload.size()),
                     "sceMcGetDir should report the host file size");
            t.IsTrue((entries[2].attrFile & 0x0080u) != 0u,
                     "sceMcGetDir file entries should carry the closed-file attribute");
        });

        tc.Run("sceMcGetInfo reports formatted and unformatted states", [](TestCase &t)
        {
            TestContext test;

            constexpr uint32_t typeAddr = GUEST_BUFFER_AREA_START + 0x900;
            constexpr uint32_t freeAddr = GUEST_BUFFER_AREA_START + 0x904;
            constexpr uint32_t formatAddr = GUEST_BUFFER_AREA_START + 0x908;

            clearContext(test.ctx);
            setRegU32(test.ctx, 4, 0u);
            setRegU32(test.ctx, 5, 0u);
            setRegU32(test.ctx, 6, typeAddr);
            setRegU32(test.ctx, 7, freeAddr);
            // EE n32 ABI: the fifth argument travels in $t0
            setRegU32(test.ctx, 8, formatAddr);
            ps2_stubs::sceMcGetInfo(test.rdram.data(), &test.ctx, nullptr);

            int32_t cmd = 0;
            t.Equals(syncMc(test.rdram, &cmd), 0, "formatted cards should report success through sceMcSync");
            t.Equals(cmd, 0x01, "sceMcSync should report GETINFO as the last command");
            t.Equals(readGuestS32(test.rdram.data(), typeAddr), 2, "sceMcGetInfo should report a PS2 memory card");
            t.Equals(readGuestS32(test.rdram.data(), formatAddr), 1, "sceMcGetInfo should report a formatted card");

            clearContext(test.ctx);
            setRegU32(test.ctx, 4, 0u);
            setRegU32(test.ctx, 5, 0u);
            ps2_stubs::sceMcUnformat(test.rdram.data(), &test.ctx, nullptr);
            t.Equals(syncMc(test.rdram, &cmd), 0, "sceMcUnformat should complete successfully");

            clearContext(test.ctx);
            setRegU32(test.ctx, 4, 0u);
            setRegU32(test.ctx, 5, 0u);
            setRegU32(test.ctx, 6, typeAddr);
            setRegU32(test.ctx, 7, freeAddr);
            setRegU32(test.ctx, 8, formatAddr);
            ps2_stubs::sceMcGetInfo(test.rdram.data(), &test.ctx, nullptr);

            t.Equals(syncMc(test.rdram, &cmd), -2, "unformatted cards should report sceMcResNoFormat through sceMcSync");
            t.Equals(readGuestS32(test.rdram.data(), formatAddr), 0, "sceMcGetInfo should report an unformatted card after sceMcUnformat");
        });

        tc.Run("sceMcEnd resets libmc state so sync reports no active command", [](TestCase &t)
        {
            TestContext test;

            constexpr uint32_t dirAddr = GUEST_STRING_AREA_START + 0xB00;

            clearContext(test.ctx);
            ps2_stubs::sceMcInit(test.rdram.data(), &test.ctx, nullptr);
            t.Equals(getRegS32(&test.ctx, 2), 0, "sceMcInit should succeed");

            writeGuestString(test.rdram.data(), dirAddr, "/SAVEDATA");
            clearContext(test.ctx);
            setRegU32(test.ctx, 4, 0u);
            setRegU32(test.ctx, 5, 0u);
            setRegU32(test.ctx, 6, dirAddr);
            ps2_stubs::sceMcMkdir(test.rdram.data(), &test.ctx, nullptr);
            int32_t cmd = 0;
            t.Equals(syncMc(test.rdram, &cmd), 0, "sceMcMkdir should complete before teardown");
            t.Equals(cmd, 0x0B, "sceMcSync should report MKDIR before teardown");

            clearContext(test.ctx);
            ps2_stubs::sceMcEnd(test.rdram.data(), &test.ctx, nullptr);
            t.Equals(getRegS32(&test.ctx, 2), 0, "sceMcEnd should succeed");

            // libmc semantics: with no async command pending, sceMcSync returns -1
            // and leaves the cmd/result out-parameters untouched.
            R5900Context syncCtx{};
            setRegU32(syncCtx, 4, 0u);
            setRegU32(syncCtx, 5, GUEST_MC_SYNC_CMD_ADDR);
            setRegU32(syncCtx, 6, GUEST_MC_SYNC_RESULT_ADDR);
            ps2_stubs::sceMcSync(test.rdram.data(), &syncCtx, nullptr);
            t.Equals(getRegS32(&syncCtx, 2), -1,
                     "sceMcSync after sceMcEnd should report that no command is active");
        });

        tc.Run("sceIoctl cmd1 updates wait flag state", [](TestCase &t)
        {
            TestContext test;

            constexpr uint32_t statusAddr = GUEST_BUFFER_AREA_START + 0x1800;
            const uint32_t busy = 1u;
            std::memcpy(test.rdram.data() + statusAddr, &busy, sizeof(busy));

            setRegU32(test.ctx, 4, 3u);          // fd
            setRegU32(test.ctx, 5, 1u);          // cmd
            setRegU32(test.ctx, 6, statusAddr);  // arg

            ps2_stubs::sceIoctl(test.rdram.data(), &test.ctx, nullptr);

            t.Equals(getRegS32(&test.ctx, 2), 0, "sceIoctl cmd1 should return success");

            uint32_t state = 0xFFFFFFFFu;
            std::memcpy(&state, test.rdram.data() + statusAddr, sizeof(state));
            t.Equals(state, 0u, "sceIoctl cmd1 should clear wait state from busy to ready");
        });

        tc.Run("sceCdSearchFile resolves movie filenames with zero-padded host leaf", [](TestCase &t)
        {
            TestContext test;

            std::filesystem::create_directories(test.paths.cdRoot / "movie");
            {
                std::ofstream out(test.paths.cdRoot / "movie" / "mv_016.pss", std::ios::binary);
                const std::string payload = "pss";
                out.write(payload.data(), static_cast<std::streamsize>(payload.size()));
            }

            constexpr uint32_t fileAddr = GUEST_BUFFER_AREA_START + 0x1A00;
            constexpr uint32_t pathAddr = GUEST_STRING_AREA_START + 0xA00;
            writeGuestString(test.rdram.data(), pathAddr, "\\MOVIE\\MV_16.PSS;1");

            clearContext(test.ctx);
            setRegU32(test.ctx, 4, fileAddr);
            setRegU32(test.ctx, 5, pathAddr);
            ps2_stubs::sceCdSearchFile(test.rdram.data(), &test.ctx, nullptr);

            t.Equals(getRegS32(&test.ctx, 2), 1, "sceCdSearchFile should resolve the extracted movie file");
            t.Equals(readGuestU32(test.rdram.data(), fileAddr + 4), 3u,
                     "sceCdSearchFile should report the host file size");
            t.IsTrue(readGuestU32(test.rdram.data(), fileAddr + 0) >= 0x00100000u,
                     "sceCdSearchFile should assign a pseudo LSN for the resolved host file");
        });

        tc.Run("sceCdLayerSearchFile resolves host files regardless of layer", [](TestCase &t)
        {
            TestContext test;

            std::filesystem::create_directories(test.paths.cdRoot / "modules");
            {
                std::ofstream out(test.paths.cdRoot / "modules" / "ioprp310.img", std::ios::binary);
                const std::string payload = "romdir";
                out.write(payload.data(), static_cast<std::streamsize>(payload.size()));
            }

            constexpr uint32_t fileAddr = GUEST_BUFFER_AREA_START + 0x1B00;
            constexpr uint32_t pathAddr = GUEST_STRING_AREA_START + 0xB00;
            writeGuestString(test.rdram.data(), pathAddr, "\\MODULES\\IOPRP310.IMG;1");

            clearContext(test.ctx);
            setRegU32(test.ctx, 4, fileAddr);
            setRegU32(test.ctx, 5, pathAddr);
            setRegU32(test.ctx, 6, 1u); // second layer
            ps2_stubs::sceCdLayerSearchFile(test.rdram.data(), &test.ctx, nullptr);

            t.Equals(getRegS32(&test.ctx, 2), 1, "sceCdLayerSearchFile should resolve the extracted file");
            t.Equals(readGuestU32(test.rdram.data(), fileAddr + 4), 6u,
                     "sceCdLayerSearchFile should report the host file size");
        });

        tc.Run("sceCdSearchFile hands out a sector the IOP drive reads the same file from", [](TestCase &t)
        {
            // Games get the sector number on the EE side and hand it to their own IOP streaming
            // module, so both sides have to number the disc the same way.
            TestContext test;

            const std::filesystem::path directory = test.paths.cdRoot / "DRIVE";
            std::filesystem::create_directories(directory);
            const std::string payload = "intro movie payload";
            {
                // A neighbour that sorts first, so the wanted file does not start the data area.
                std::ofstream neighbour(directory / "AUDIO.BIN", std::ios::binary);
                neighbour << std::string(5000u, 'A');
                std::ofstream movie(directory / "INTRO.PSS", std::ios::binary);
                movie << payload;
            }

            constexpr uint32_t fileAddr = GUEST_BUFFER_AREA_START + 0x1D00;
            constexpr uint32_t pathAddr = GUEST_STRING_AREA_START + 0xC00;
            writeGuestString(test.rdram.data(), pathAddr, "\\DRIVE\\INTRO.PSS;1");
            clearContext(test.ctx);
            setRegU32(test.ctx, 4, fileAddr);
            setRegU32(test.ctx, 5, pathAddr);
            ps2_stubs::sceCdSearchFile(test.rdram.data(), &test.ctx, &test.runtime);
            t.Equals(getRegS32(&test.ctx, 2), 1, "sceCdSearchFile should find the file");
            const uint32_t sector = readGuestU32(test.rdram.data(), fileAddr);

            PS2IopHostAdapter host(test.runtime);
            ps2x::iop::detail::IopMemory memory;
            ps2x::iop::detail::IopKernel kernel(memory);
            kernel.reset();
            ps2x::iop::detail::IopCdvd drive(host, memory, kernel);
            drive.reset();

            // The drive only writes into IOP memory that belongs to someone.
            const uint32_t iopBuffer = memory.allocate(2048u);
            t.IsTrue(iopBuffer != 0u, "the test needs an IOP buffer");
            ps2x::iop::detail::IopCpuState cpu{};
            cpu.gpr[4] = sector;
            cpu.gpr[5] = 1u;
            cpu.gpr[6] = iopBuffer;
            t.IsTrue(drive.dispatchImport(6u, cpu), "cdvdman:6 (sceCdRead) should be handled");
            t.Equals(cpu.gpr[2], 1u, "the IOP drive should accept the sector sceCdSearchFile returned");
            std::string readBack(payload.size(), '\0');
            (void)memory.readRam(iopBuffer, readBack.data(), readBack.size());
            t.Equals(readBack, payload, "the IOP drive should read the file sceCdSearchFile found");

            constexpr uint32_t eeBuffer = GUEST_BUFFER_AREA_START + 0x2400;
            clearContext(test.ctx);
            setRegU32(test.ctx, 4, sector);
            setRegU32(test.ctx, 5, 1u);
            setRegU32(test.ctx, 6, eeBuffer);
            ps2_stubs::sceCdRead(test.rdram.data(), &test.ctx, &test.runtime);
            t.IsTrue(std::memcmp(test.rdram.data() + eeBuffer, payload.data(), payload.size()) == 0,
                     "sceCdRead on the EE side should still read the same file");
        });

        tc.Run("the memory behind that of the IOP is only for whoever asks for it by its address", [](TestCase &t)
        {
            using ps2x::iop::detail::IopMemory;
            IopMemory memory;
            const uint32_t before = memory.maxFreeMemory();
            t.Equals(memory.allocate(16u, 16u, IopMemory::HeapLimit), 0u, "the end of the memory of the console is not for anybody");
            t.Equals(memory.allocate(IopMemory::ExtraSize + 16u, 16u, IopMemory::ExtraBase), 0u, "nor is there more than there is");
            const uint32_t block = memory.allocate(0xCE000u, 16u, IopMemory::ExtraBase);
            t.Equals(block, static_cast<uint32_t>(IopMemory::ExtraBase), "who asks for it there gets it");
            t.Equals(memory.allocate(64u, 16u, IopMemory::ExtraBase + 0x1000u), 0u, "nobody else does");
            t.Equals(memory.maxFreeMemory(), before, "what is left for the rest does not change");
            t.Equals(memory.allocate(64u), static_cast<uint32_t>(IopMemory::HeapBase), "nor does where they get it from");
            t.Equals(memory.allocate(before), 0u, "nor how much there is");

            const uint32_t words[4] = {0x11112222u, 0x33334444u, 0x55556666u, 0x77778888u};
            t.IsTrue(memory.writeRam(block + 0xC0000u, words, sizeof(words)) && memory.ownsRamRange(block + 0xC0000u, sizeof(words)), "the disc writes there");
            t.Equals(memory.read32(0xA0000000u + block + 0xC0004u), words[1], "whoever reads it finds it, by any of its addresses");
            memory.write8(block + 0xC0004u, 0x99u);
            t.Equals(static_cast<uint32_t>(memory.read16(block + 0xC0004u)), 0x4499u, "whoever writes, writes");

            // from there to the memory of the sounds, as libsd does it: where to, where from, how much, and go
            memory.write16(0x1F9001A8u, 0u);
            memory.write16(0x1F9001AAu, 0x5000u);
            memory.write32(0x1F8010C0u, block + 0xC0000u);
            memory.write32(0x1F8010C4u, (1u << 16u) | 4u);
            memory.write32(0x1F8010C8u, 0x01000201u);
            t.Equals(static_cast<uint32_t>(memory.spu2().ram()[0x5000u]), 0x2222u, "the sounds are read from there");
            t.Equals(static_cast<uint32_t>(memory.spu2().ram()[0x5007u]), 0x7777u, "to the end");

            t.IsTrue(memory.freeAllocation(block), "it is given back");
            t.Equals(memory.allocate(64u, 16u, IopMemory::ExtraBase), static_cast<uint32_t>(IopMemory::ExtraBase), "and it can be asked for again");
        });

        tc.Run("a file in a folder of replacements takes the place of that of the disc, and the first folder wins", [](TestCase &t)
        {
            TestContext test;
            const std::filesystem::path directory = test.paths.cdRoot / "CONFIG", others = test.paths.base / "spanish", fixes = test.paths.base / "fixes";
            std::filesystem::create_directories(directory);
            std::filesystem::create_directories(others / "CONFIG");
            std::filesystem::create_directories(fixes / "CONFIG");
            std::ofstream(directory / "ZEBRA.IMG", std::ios::binary) << "another file";
            std::ofstream(directory / "TEXTS.IMG", std::ios::binary) << "Hello";
            const std::string longer = std::string(3000u, '.') + "Hola"; // it does not even have to take as many sectors
            std::ofstream(others / "CONFIG" / "TEXTS.IMG", std::ios::binary) << longer;
            std::ofstream(directory / "SCRIPTS.IMG", std::ios::binary) << "Wait(0)";
            std::ofstream(fixes / "CONFIG" / "SCRIPTS.IMG", std::ios::binary) << "Wait(25)";
            std::ofstream(fixes / "CONFIG" / "TEXTS.IMG", std::ios::binary) << "not this one";
            struct Restore
            {
                ~Restore() { ps2x::iop::discReplacements().clear(); }
            } restore;
            ps2x::iop::discReplacements() = {others, fixes};

            PS2IopHostAdapter host(test.runtime);
            ps2x::iop::detail::IopMemory memory;
            ps2x::iop::detail::IopKernel kernel(memory);
            kernel.reset();
            ps2x::iop::detail::IopCdvd drive(host, memory, kernel);
            drive.reset();
            const uint32_t iopBuffer = memory.allocate(4096u);

            const auto both = [&](const char *path, const std::string &expected)
            {
                constexpr uint32_t fileAddr = GUEST_BUFFER_AREA_START + 0x1D00, pathAddr = GUEST_STRING_AREA_START + 0xC00, eeBuffer = GUEST_BUFFER_AREA_START + 0x2400;
                writeGuestString(test.rdram.data(), pathAddr, path);
                clearContext(test.ctx);
                setRegU32(test.ctx, 4, fileAddr);
                setRegU32(test.ctx, 5, pathAddr);
                ps2_stubs::sceCdSearchFile(test.rdram.data(), &test.ctx, &test.runtime);
                t.Equals(getRegS32(&test.ctx, 2), 1, std::string("the game should find ") + path);
                const uint32_t sector = readGuestU32(test.rdram.data(), fileAddr);
                t.Equals(readGuestU32(test.rdram.data(), fileAddr + 4u), static_cast<uint32_t>(expected.size()), std::string("the size of ") + path);

                ps2x::iop::detail::IopCpuState cpu{};
                cpu.gpr[4] = sector;
                cpu.gpr[5] = 2u;
                cpu.gpr[6] = iopBuffer;
                t.IsTrue(drive.dispatchImport(6u, cpu) && cpu.gpr[2] == 1u, "the IOP drive should read it");
                std::string readBack(expected.size(), '\0');
                (void)memory.readRam(iopBuffer, readBack.data(), readBack.size());
                t.IsTrue(readBack == expected, std::string("what the IOP reads of ") + path);

                clearContext(test.ctx);
                setRegU32(test.ctx, 4, sector);
                setRegU32(test.ctx, 5, 2u);
                setRegU32(test.ctx, 6, eeBuffer);
                ps2_stubs::sceCdRead(test.rdram.data(), &test.ctx, &test.runtime);
                t.IsTrue(std::memcmp(test.rdram.data() + eeBuffer, expected.data(), expected.size()) == 0, std::string("what the game reads of ") + path);
            };
            both("\\CONFIG\\TEXTS.IMG;1", longer);
            both("\\CONFIG\\ZEBRA.IMG;1", "another file");
            both("\\CONFIG\\SCRIPTS.IMG;1", "Wait(25)");

            std::filesystem::path opened;
            const PS2Runtime::IoPaths &paths = PS2Runtime::getIoPaths();
            t.IsTrue(test.runtime.vfs().resolveHostPath("cdrom0:\\CONFIG\\TEXTS.IMG;1", {paths.hostRoot, paths.cdRoot, paths.mcRoot}, opened) &&
                         std::filesystem::file_size(opened) == longer.size(),
                     "and so does one that is opened by its name");
        });

        tc.Run("IOP modules can bind to the RPC servers the game registered", [](TestCase &t)
        {
            TestContext test;
            constexpr uint32_t kServerData = GUEST_BUFFER_AREA_START + 0x2800;
            constexpr uint32_t kPlaceholderData = GUEST_BUFFER_AREA_START + 0x2900;
            constexpr uint32_t kBuffer = GUEST_BUFFER_AREA_START + 0x2A00;
            constexpr uint32_t kStack = GUEST_BUFFER_AREA_START + 0x2F00;
            constexpr uint32_t kSid = 0x0BB1ABBAu;
            constexpr uint32_t kPlaceholderSid = 0x0BB1ADDAu;

            const auto registerServer = [&](uint32_t serverData, uint32_t sid, uint32_t function)
            {
                clearContext(test.ctx);
                setRegU32(test.ctx, 4, serverData);
                setRegU32(test.ctx, 5, sid);
                setRegU32(test.ctx, 6, function);
                setRegU32(test.ctx, 7, kBuffer);
                setRegU32(test.ctx, 29, kStack);
                ps2_syscalls::SifRegisterRpc(test.rdram.data(), &test.ctx, &test.runtime);
            };
            registerServer(kServerData, kSid, 0x00123400u);
            registerServer(kPlaceholderData, kPlaceholderSid, 0u);

            PS2IopHostAdapter host(test.runtime);
            const auto scope = host.enterCall(&test.ctx, test.rdram.data());
            ps2x::iop::EeRpcServer server{};
            t.IsTrue(host.findEeRpcServer(kSid, server), "a server the game registered should be found");
            t.Equals(server.serverData, kServerData, "the binding should point at the game's server data");
            t.Equals(server.buffer, kBuffer, "the binding should carry the server's buffer");
            t.IsFalse(host.findEeRpcServer(kPlaceholderSid, server), "a server without a function cannot be bound");
            t.IsFalse(host.findEeRpcServer(0x0BB1FFFFu, server), "an unknown id has no server");
        });

        tc.Run("sceCdRead reads from explicit cdImage path", [](TestCase &t)
        {
            TestContext test;

            constexpr uint32_t kSectorSize = 2048u;
            constexpr uint32_t bufAddr = GUEST_BUFFER_AREA_START + 0x1C80;
            const std::filesystem::path imagePath = test.paths.base / "disc.iso";
            {
                std::vector<uint8_t> sector(kSectorSize, 0);
                const char payload[] = "cd-image";
                std::memcpy(sector.data(), payload, sizeof(payload) - 1);

                std::ofstream out(imagePath, std::ios::binary);
                out.write(reinterpret_cast<const char *>(sector.data()),
                          static_cast<std::streamsize>(sector.size()));
            }

            PS2Runtime::IoPaths ioPaths;
            ioPaths.elfDirectory = test.paths.cdRoot;
            ioPaths.hostRoot = test.paths.cdRoot;
            ioPaths.cdRoot = test.paths.cdRoot;
            ioPaths.mcRoot = test.paths.mcRoot;
            ioPaths.cdImage = imagePath;
            PS2Runtime::setIoPaths(ioPaths);

            clearContext(test.ctx);
            setRegU32(test.ctx, 4, 0u);
            setRegU32(test.ctx, 5, 1u);
            setRegU32(test.ctx, 6, bufAddr);
            ps2_stubs::sceCdRead(test.rdram.data(), &test.ctx, nullptr);

            t.Equals(getRegS32(&test.ctx, 2), 1, "sceCdRead should succeed when cdImage is configured");
            t.Equals(std::memcmp(test.rdram.data() + bufAddr, "cd-image", 8), 0,
                     "sceCdRead should copy sector data from the configured image");
        });

        tc.Run("sceCdReadIOPm writes sectors into IOP RAM and leaves EE RAM alone", [](TestCase &t)
        {
            TestContext test;
            PS2Runtime runtime;

            constexpr uint32_t kSectorSize = 2048u;
            const std::filesystem::path imagePath = test.paths.base / "disc.iso";
            {
                std::vector<uint8_t> sector(kSectorSize, 0);
                const char payload[] = "iop-read";
                std::memcpy(sector.data(), payload, sizeof(payload) - 1);
                std::ofstream out(imagePath, std::ios::binary);
                out.write(reinterpret_cast<const char *>(sector.data()), static_cast<std::streamsize>(sector.size()));
            }

            PS2Runtime::IoPaths ioPaths;
            ioPaths.elfDirectory = test.paths.cdRoot;
            ioPaths.hostRoot = test.paths.cdRoot;
            ioPaths.cdRoot = test.paths.cdRoot;
            ioPaths.mcRoot = test.paths.mcRoot;
            ioPaths.cdImage = imagePath;
            PS2Runtime::setIoPaths(ioPaths);

            const uint32_t iopBuffer = runtime.allocateIopMemory(kSectorSize, 64u);
            t.IsTrue(iopBuffer != 0u, "the test needs an IOP buffer");
            std::memset(test.rdram.data() + iopBuffer, 0x5A, 8u);

            clearContext(test.ctx);
            setRegU32(test.ctx, 4, 0u);
            setRegU32(test.ctx, 5, 1u);
            setRegU32(test.ctx, 6, iopBuffer);
            ps2_stubs::sceCdReadIOPm(test.rdram.data(), &test.ctx, &runtime);

            char iopBytes[8] = {};
            t.Equals(getRegS32(&test.ctx, 2), 1, "sceCdReadIOPm should accept the read");
            t.IsTrue(runtime.readIopMemory(iopBuffer, iopBytes, sizeof(iopBytes)) &&
                         std::memcmp(iopBytes, "iop-read", 8) == 0,
                     "sceCdReadIOPm should copy sector data into IOP RAM");
            t.Equals(test.rdram[iopBuffer], static_cast<uint8_t>(0x5Au),
                     "sceCdReadIOPm must not write the IOP address into EE RAM");
        });
    });
}
