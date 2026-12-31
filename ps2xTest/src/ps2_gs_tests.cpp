#include "MiniTest.h"
#include <algorithm>
#include <cmath>
#include "runtime/ps2_memory.h"
#include "ps2_runtime.h"
#include "ps2_stubs.h"
#include "ps2_syscalls.h"
#include "runtime/gs/gs_frontend.h"
#include "runtime/gs/gs_cpu_backend.h"
#include "runtime/gs/gs_lerp.h"
#include "runtime/gs/gs_page_bits.h"
#include "runtime/ee_scheduler.h"
#include "runtime/gs/ps2_gs_memory.h"
#include "runtime/gs/ps2_gs_psmct32.h"
#include "runtime/gs/ps2_gs_psmt4.h"
#include "runtime/gs/ps2_gs_psmt8.h"
#include "Stubs/Helpers/Support.h"
#include "Stubs/GS.h"

#include <atomic>
#include <bitset>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

using namespace ps2_syscalls;

namespace
{
    std::atomic<uint32_t> g_gsSyncCallbackHits{0u};
    std::atomic<uint32_t> g_gsSyncCallbackLastTick{0u};
    std::atomic<int32_t> g_gsSyncFirstField{-1};
    std::atomic<int32_t> g_gsSyncSecondField{-1};
    std::atomic<uint32_t> g_gsSyncCallbackSp{0u};
    std::atomic<uint32_t> g_gsSyncCallbackGp{0u};
    std::atomic<uint32_t> g_gsSyncCallbackPrevious{0u};

    constexpr uint32_t kGsSyncWait0Pc = 0x0011F000u;
    constexpr uint32_t kGsSyncResume0Pc = 0x0011F010u;
    constexpr uint32_t kGsSyncWait1Pc = 0x0011F020u;
    constexpr uint32_t kGsSyncResume1Pc = 0x0011F030u;
    constexpr uint32_t kGsCallbackMainPc = 0x0011F040u;
    constexpr uint32_t kGsCallbackResumePc = 0x0011F050u;
    constexpr uint32_t kGsCallbackPc = 0x00120000u;
    constexpr uint32_t kGsCallbackGp = 0x0036A7F0u;
    constexpr uint32_t kGsCallbackCallerSp = 0x00123450u;

    static_assert(sizeof(GsImageMem) == 12, "GsImageMem size mismatch");

    void setRegU32(R5900Context &ctx, int reg, uint32_t value)
    {
        ctx.r[reg] = _mm_set_epi64x(0, static_cast<int64_t>(value));
    }

    void setRegU64(R5900Context &ctx, int reg, uint64_t value)
    {
        ctx.r[reg] = _mm_set_epi64x(0, static_cast<int64_t>(value));
    }

    uint32_t getRegU32Test(const R5900Context &ctx, int reg)
    {
        return ::getRegU32(&ctx, reg);
    }

    uint64_t getReturnU64(const R5900Context &ctx)
    {
        const uint64_t lo = static_cast<uint64_t>(getRegU32Test(ctx, 2));
        const uint64_t hi = static_cast<uint64_t>(getRegU32Test(ctx, 3));
        return lo | (hi << 32);
    }

    uint64_t makeGifTag(uint16_t nloop, uint8_t flg, uint8_t nreg, bool eop = true)
    {
        uint64_t tag = static_cast<uint64_t>(nloop & 0x7FFFu);
        if (eop)
            tag |= (1ull << 15);
        tag |= (static_cast<uint64_t>(flg & 0x3u) << 58);
        tag |= (static_cast<uint64_t>(nreg & 0xFu) << 60);
        return tag;
    }

    void appendU64(std::vector<uint8_t> &dst, uint64_t value)
    {
        const size_t pos = dst.size();
        dst.resize(pos + sizeof(uint64_t));
        std::memcpy(dst.data() + pos, &value, sizeof(uint64_t));
    }

    void appendGifAd(std::vector<uint8_t> &dst, uint64_t value, uint64_t reg)
    {
        appendU64(dst, value);
        appendU64(dst, reg);
    }

    template <typename Predicate>
    bool waitUntil(Predicate pred, std::chrono::milliseconds timeout)
    {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (std::chrono::steady_clock::now() < deadline)
        {
            if (pred())
            {
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }

        return pred();
    }

    void testGsSyncVCallback(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        (void)runtime;

        g_gsSyncCallbackLastTick.store(getRegU32(ctx, 4), std::memory_order_relaxed);
        g_gsSyncCallbackSp.store(getRegU32(ctx, 29), std::memory_order_relaxed);
        g_gsSyncCallbackGp.store(getRegU32(ctx, 28), std::memory_order_relaxed);
        g_gsSyncCallbackHits.fetch_add(1u, std::memory_order_relaxed);
        ctx->pc = 0u;
    }

    void testGsSyncWait0(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        ctx->pc = kGsSyncResume0Pc;
        ps2_stubs::sceGsSyncV(rdram, ctx, runtime);
    }

    void testGsSyncResume0(uint8_t *, R5900Context *ctx, PS2Runtime *)
    {
        g_gsSyncFirstField.store(static_cast<int32_t>(getRegU32(ctx, 2)), std::memory_order_release);
        ctx->pc = kGsSyncWait1Pc;
    }

    void testGsSyncWait1(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        ctx->pc = kGsSyncResume1Pc;
        ps2_stubs::sceGsSyncV(rdram, ctx, runtime);
    }

    void testGsSyncResume1(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
    {
        g_gsSyncSecondField.store(static_cast<int32_t>(getRegU32(ctx, 2)), std::memory_order_release);
        ctx->pc = 0u;
        runtime->requestStop();
    }

    void testGsCallbackMain(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setRegU32(*ctx, 4, kGsCallbackPc);
        setRegU32(*ctx, 28, kGsCallbackGp);
        setRegU32(*ctx, 29, kGsCallbackCallerSp);
        ctx->pc = kGsCallbackResumePc;
        ps2_stubs::sceGsSyncVCallback(rdram, ctx, runtime);
        g_gsSyncCallbackPrevious.store(getRegU32(ctx, 2), std::memory_order_release);
        ps2_syscalls::WaitVSyncTick(rdram, ctx, runtime, -1);
    }

    void testGsCallbackResume(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
    {
        ctx->pc = 0u;
        runtime->requestStop();
    }

    // Encodes the libgraph sceGsLoadImage register fields the runtime stubs decode.
    void writeGsImageTest(uint8_t *rdram, uint32_t addr, const GsImageMem &image)
    {
        uint64_t q[12] = {};
        q[2] = (static_cast<uint64_t>(image.vram_addr) << 32) | (static_cast<uint64_t>(image.vram_width) << 48) |
               (static_cast<uint64_t>(image.psm) << 56);
        q[3] = 0x50u;
        q[4] = (static_cast<uint64_t>(image.x) << 32) | (static_cast<uint64_t>(image.y) << 48);
        q[5] = 0x51u;
        q[6] = static_cast<uint64_t>(image.width) | (static_cast<uint64_t>(image.height) << 32);
        q[7] = 0x52u;
        std::memcpy(rdram + addr, q, sizeof(q));
    }

    void writeGsImageTest(std::vector<uint8_t> &rdram, uint32_t addr, const GsImageMem &image)
    {
        writeGsImageTest(rdram.data(), addr, image);
    }

    void writePSMT4Texel(std::vector<uint8_t> &vram, uint32_t tbp, uint32_t tbw, uint32_t x, uint32_t y, uint8_t index)
    {
        const uint32_t nibbleAddr = GSPSMT4::addrPSMT4(tbp, tbw, x, y);
        const uint32_t byteOff = nibbleAddr >> 1;
        uint8_t &packed = vram[byteOff];
        if ((nibbleAddr & 1u) != 0u)
        {
            packed = static_cast<uint8_t>((packed & 0x0Fu) | ((index & 0x0Fu) << 4));
        }
        else
        {
            packed = static_cast<uint8_t>((packed & 0xF0u) | (index & 0x0Fu));
        }
    }

    uint32_t referenceAddrPSMT4(uint32_t block, uint32_t width, uint32_t x, uint32_t y)
    {
        static constexpr uint8_t kBlockTable4[8][4] = {
            {0, 2, 8, 10},
            {1, 3, 9, 11},
            {4, 6, 12, 14},
            {5, 7, 13, 15},
            {16, 18, 24, 26},
            {17, 19, 25, 27},
            {20, 22, 28, 30},
            {21, 23, 29, 31},
        };

        static constexpr uint16_t kColumnTable4[16][32] = {
            {0, 8, 32, 40, 64, 72, 96, 104, 2, 10, 34, 42, 66, 74, 98, 106, 4, 12, 36, 44, 68, 76, 100, 108, 6, 14, 38, 46, 70, 78, 102, 110},
            {16, 24, 48, 56, 80, 88, 112, 120, 18, 26, 50, 58, 82, 90, 114, 122, 20, 28, 52, 60, 84, 92, 116, 124, 22, 30, 54, 62, 86, 94, 118, 126},
            {65, 73, 97, 105, 1, 9, 33, 41, 67, 75, 99, 107, 3, 11, 35, 43, 69, 77, 101, 109, 5, 13, 37, 45, 71, 79, 103, 111, 7, 15, 39, 47},
            {81, 89, 113, 121, 17, 25, 49, 57, 83, 91, 115, 123, 19, 27, 51, 59, 85, 93, 117, 125, 21, 29, 53, 61, 87, 95, 119, 127, 23, 31, 55, 63},
            {192, 200, 224, 232, 128, 136, 160, 168, 194, 202, 226, 234, 130, 138, 162, 170, 196, 204, 228, 236, 132, 140, 164, 172, 198, 206, 230, 238, 134, 142, 166, 174},
            {208, 216, 240, 248, 144, 152, 176, 184, 210, 218, 242, 250, 146, 154, 178, 186, 212, 220, 244, 252, 148, 156, 180, 188, 214, 222, 246, 254, 150, 158, 182, 190},
            {129, 137, 161, 169, 193, 201, 225, 233, 131, 139, 163, 171, 195, 203, 227, 235, 133, 141, 165, 173, 197, 205, 229, 237, 135, 143, 167, 175, 199, 207, 231, 239},
            {145, 153, 177, 185, 209, 217, 241, 249, 147, 155, 179, 187, 211, 219, 243, 251, 149, 157, 181, 189, 213, 221, 245, 253, 151, 159, 183, 191, 215, 223, 247, 255},
            {256, 264, 288, 296, 320, 328, 352, 360, 258, 266, 290, 298, 322, 330, 354, 362, 260, 268, 292, 300, 324, 332, 356, 364, 262, 270, 294, 302, 326, 334, 358, 366},
            {272, 280, 304, 312, 336, 344, 368, 376, 274, 282, 306, 314, 338, 346, 370, 378, 276, 284, 308, 316, 340, 348, 372, 380, 278, 286, 310, 318, 342, 350, 374, 382},
            {321, 329, 353, 361, 257, 265, 289, 297, 323, 331, 355, 363, 259, 267, 291, 299, 325, 333, 357, 365, 261, 269, 293, 301, 327, 335, 359, 367, 263, 271, 295, 303},
            {337, 345, 369, 377, 273, 281, 305, 313, 339, 347, 371, 379, 275, 283, 307, 315, 341, 349, 373, 381, 277, 285, 309, 317, 343, 351, 375, 383, 279, 287, 311, 319},
            {448, 456, 480, 488, 384, 392, 416, 424, 450, 458, 482, 490, 386, 394, 418, 426, 452, 460, 484, 492, 388, 396, 420, 428, 454, 462, 486, 494, 390, 398, 422, 430},
            {464, 472, 496, 504, 400, 408, 432, 440, 466, 474, 498, 506, 402, 410, 434, 442, 468, 476, 500, 508, 404, 412, 436, 444, 470, 478, 502, 510, 406, 414, 438, 446},
            {385, 393, 417, 425, 449, 457, 481, 489, 387, 395, 419, 427, 451, 459, 483, 491, 389, 397, 421, 429, 453, 461, 485, 493, 391, 399, 423, 431, 455, 463, 487, 495},
            {401, 409, 433, 441, 465, 473, 497, 505, 403, 411, 435, 443, 467, 475, 499, 507, 405, 413, 437, 445, 469, 477, 501, 509, 407, 415, 439, 447, 471, 479, 503, 511},
        };

        const uint32_t pagesPerRow = ((width >> 1u) != 0u) ? (width >> 1u) : 1u;
        const uint32_t page = (block >> 5u) + (y >> 7u) * pagesPerRow + (x >> 7u);
        const uint32_t blockId = (block & 0x1Fu) + kBlockTable4[(y >> 4u) & 7u][(x >> 5u) & 3u];
        const uint32_t pageOffset = (blockId >> 5u) << 14u;
        const uint32_t localBlock = blockId & 0x1Fu;
        return (page << 14u) + pageOffset + localBlock * 512u + kColumnTable4[y & 0x0Fu][x & 0x1Fu];
    }

    void writeReferencePSMT4Texel(std::vector<uint8_t> &vram, uint32_t tbp, uint32_t tbw, uint32_t x, uint32_t y, uint8_t index)
    {
        const uint32_t nibbleAddr = referenceAddrPSMT4(tbp, tbw, x, y);
        const uint32_t byteOff = nibbleAddr >> 1;
        uint8_t &packed = vram[byteOff];
        if ((nibbleAddr & 1u) != 0u)
        {
            packed = static_cast<uint8_t>((packed & 0x0Fu) | ((index & 0x0Fu) << 4));
        }
        else
        {
            packed = static_cast<uint8_t>((packed & 0xF0u) | (index & 0x0Fu));
        }
    }

    uint32_t referenceAddrPSMT8(uint32_t block, uint32_t width, uint32_t x, uint32_t y)
    {
        static constexpr uint8_t kBlockTable8[4][8] = {
            {0, 1, 4, 5, 16, 17, 20, 21},
            {2, 3, 6, 7, 18, 19, 22, 23},
            {8, 9, 12, 13, 24, 25, 28, 29},
            {10, 11, 14, 15, 26, 27, 30, 31},
        };

        static constexpr uint8_t kColumnTable8[16][16] = {
            {0, 4, 16, 20, 32, 36, 48, 52, 2, 6, 18, 22, 34, 38, 50, 54},
            {8, 12, 24, 28, 40, 44, 56, 60, 10, 14, 26, 30, 42, 46, 58, 62},
            {33, 37, 49, 53, 1, 5, 17, 21, 35, 39, 51, 55, 3, 7, 19, 23},
            {41, 45, 57, 61, 9, 13, 25, 29, 43, 47, 59, 63, 11, 15, 27, 31},
            {96, 100, 112, 116, 64, 68, 80, 84, 98, 102, 114, 118, 66, 70, 82, 86},
            {104, 108, 120, 124, 72, 76, 88, 92, 106, 110, 122, 126, 74, 78, 90, 94},
            {65, 69, 81, 85, 97, 101, 113, 117, 67, 71, 83, 87, 99, 103, 115, 119},
            {73, 77, 89, 93, 105, 109, 121, 125, 75, 79, 91, 95, 107, 111, 123, 127},
            {128, 132, 144, 148, 160, 164, 176, 180, 130, 134, 146, 150, 162, 166, 178, 182},
            {136, 140, 152, 156, 168, 172, 184, 188, 138, 142, 154, 158, 170, 174, 186, 190},
            {161, 165, 177, 181, 129, 133, 145, 149, 163, 167, 179, 183, 131, 135, 147, 151},
            {169, 173, 185, 189, 137, 141, 153, 157, 171, 175, 187, 191, 139, 143, 155, 159},
            {224, 228, 240, 244, 192, 196, 208, 212, 226, 230, 242, 246, 194, 198, 210, 214},
            {232, 236, 248, 252, 200, 204, 216, 220, 234, 238, 250, 254, 202, 206, 218, 222},
            {193, 197, 209, 213, 225, 229, 241, 245, 195, 199, 211, 215, 227, 231, 243, 247},
            {201, 205, 217, 221, 233, 237, 249, 253, 203, 207, 219, 223, 235, 239, 251, 255},
        };

        const uint32_t pagesPerRow = ((width >> 1u) != 0u) ? (width >> 1u) : 1u;
        const uint32_t page = (block >> 5u) + (y >> 6u) * pagesPerRow + (x >> 7u);
        const uint32_t blockId = (block & 0x1Fu) + kBlockTable8[(y >> 4u) & 3u][(x >> 4u) & 7u];
        const uint32_t pageOffset = (blockId >> 5u) << 13u;
        const uint32_t localBlock = blockId & 0x1Fu;
        return (page << 13u) + pageOffset + localBlock * 256u + kColumnTable8[y & 0x0Fu][x & 0x0Fu];
    }

    uint32_t referenceAddrPSMCT32(uint32_t block, uint32_t width, uint32_t x, uint32_t y)
    {
        static constexpr uint8_t kBlockTable32[4][8] = {
            {0, 1, 4, 5, 16, 17, 20, 21},
            {2, 3, 6, 7, 18, 19, 22, 23},
            {8, 9, 12, 13, 24, 25, 28, 29},
            {10, 11, 14, 15, 26, 27, 30, 31},
        };

        static constexpr uint8_t kColumnTable32[8][8] = {
            {0, 1, 4, 5, 8, 9, 12, 13},
            {2, 3, 6, 7, 10, 11, 14, 15},
            {16, 17, 20, 21, 24, 25, 28, 29},
            {18, 19, 22, 23, 26, 27, 30, 31},
            {32, 33, 36, 37, 40, 41, 44, 45},
            {34, 35, 38, 39, 42, 43, 46, 47},
            {48, 49, 52, 53, 56, 57, 60, 61},
            {50, 51, 54, 55, 58, 59, 62, 63},
        };

        const uint32_t pagesPerRow = (width != 0u) ? width : 1u;
        const uint32_t page = (block >> 5u) + (y >> 5u) * pagesPerRow + (x >> 6u);
        const uint32_t blockId = (block & 0x1Fu) + kBlockTable32[(y >> 3u) & 3u][(x >> 3u) & 7u];
        const uint32_t pageOffset = (blockId >> 5u) << 13u;
        const uint32_t localBlock = blockId & 0x1Fu;
        return (page << 13u) + pageOffset + localBlock * 256u +
               static_cast<uint32_t>(kColumnTable32[y & 0x7u][x & 0x7u]) * 4u;
    }

    void writeReferencePSMCT32Pixel(std::vector<uint8_t> &vram,
                                    uint32_t fbp,
                                    uint32_t fbw,
                                    uint32_t x,
                                    uint32_t y,
                                    uint32_t pixel)
    {
        const uint32_t off = referenceAddrPSMCT32(fbp, (fbw != 0u) ? fbw : 1u, x, y);
        std::memcpy(vram.data() + off, &pixel, sizeof(pixel));
    }

    uint32_t readReferencePSMCT32Pixel(const std::vector<uint8_t> &vram,
                                       uint32_t fbp,
                                       uint32_t fbw,
                                       uint32_t x,
                                       uint32_t y)
    {
        const uint32_t off = referenceAddrPSMCT32(fbp, (fbw != 0u) ? fbw : 1u, x, y);
        uint32_t pixel = 0u;
        std::memcpy(&pixel, vram.data() + off, sizeof(pixel));
        return pixel;
    }

    uint32_t frameBaseToBlock(uint32_t fbp)
    {
        return fbp << 5u;
    }

    void writeReferenceFramePSMCT32Pixel(std::vector<uint8_t> &vram,
                                         uint32_t fbp,
                                         uint32_t fbw,
                                         uint32_t x,
                                         uint32_t y,
                                         uint32_t pixel)
    {
        writeReferencePSMCT32Pixel(vram, frameBaseToBlock(fbp), fbw, x, y, pixel);
    }

    uint32_t readReferenceFramePSMCT32Pixel(const std::vector<uint8_t> &vram,
                                            uint32_t fbp,
                                            uint32_t fbw,
                                            uint32_t x,
                                            uint32_t y)
    {
        return readReferencePSMCT32Pixel(vram, frameBaseToBlock(fbp), fbw, x, y);
    }

    // Sets libgraph's CRT parameters the way the game does, through the HLE sceGsResetGraph.
    void resetGraphForTest(std::vector<uint8_t> &rdram, PS2Runtime &runtime, uint32_t interlace, uint32_t ffmode)
    {
        R5900Context ctx{};
        setRegU32(ctx, 4, 0u);
        setRegU32(ctx, 5, interlace);
        setRegU32(ctx, 6, 2u); // NTSC
        setRegU32(ctx, 7, ffmode);
        ps2_stubs::sceGsResetGraph(rdram.data(), &ctx, &runtime);
    }

    void expectGuestHeapReusable(TestCase &t, PS2Runtime &runtime, const char *message)
    {
        const uint32_t expectedBase = runtime.guestHeapBase();
        const uint32_t probe = runtime.guestMalloc(16u, 16u);
        t.Equals(probe, expectedBase, message);
        runtime.guestFree(probe);
    }

    struct GsPixelTestResult
    {
        uint32_t framebuffer = 0u;
        uint32_t depth = 0u;
    };

    GsPixelTestResult drawGsPixelForTests(uint8_t framePsm,
                                          uint64_t testReg,
                                          bool zmask,
                                          uint32_t initialFramebuffer,
                                          uint32_t initialDepth,
                                          uint8_t sourceAlpha)
    {
        constexpr uint32_t kFrameBlock = 0u;
        constexpr uint32_t kDepthBlock = 32u;
        constexpr uint32_t kSourceDepth = 0x22222222u;

        std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
        GS gs;
        gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

        gs.WriteVram(framePsm, kFrameBlock, 1u, 0u, 0u, initialFramebuffer);
        gs.WriteVram(GS_PSM_Z32, kDepthBlock, 1u, 0u, 0u, initialDepth);

        const uint64_t frame =
            (1ull << 16) |
            (static_cast<uint64_t>(framePsm) << 24);
        const uint64_t zbuf =
            1ull |
            (static_cast<uint64_t>(zmask ? 1u : 0u) << 32);
        const uint64_t rgbaq =
            (0x12ull << 0) |
            (0x34ull << 8) |
            (0x56ull << 16) |
            (static_cast<uint64_t>(sourceAlpha) << 24) |
            (0x3F800000ull << 32);

        gs.writeRegister(GS_REG_FRAME_1, frame);
        gs.writeRegister(GS_REG_ZBUF_1, zbuf);
        gs.writeRegister(GS_REG_SCISSOR_1, 0ull);
        gs.writeRegister(GS_REG_TEST_1, testReg);
        gs.writeRegister(GS_REG_PRIM, static_cast<uint64_t>(GS_PRIM_POINT));
        gs.writeRegister(GS_REG_RGBAQ, rgbaq);
        gs.writeRegister(GS_REG_XYZ2, static_cast<uint64_t>(kSourceDepth) << 32);

        return {
            gs.ReadVram(framePsm, kFrameBlock, 1u, 0u, 0u),
            gs.ReadVram(GS_PSM_Z32, kDepthBlock, 1u, 0u, 0u),
        };
    }
}

void register_ps2_gs_tests()
{
    MiniTest::Case("PS2GS", [](TestCase &tc)
    {
        tc.Run("GS CSR/IMR support coherent 64-bit and 32-bit access", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");

            constexpr uint32_t kGsCsr = 0x12001000u;
            constexpr uint32_t kGsImr = 0x12001010u;

            const uint64_t csrPattern = 0xA1B2C3D4E5F60718ull;
            mem.write64(kGsCsr, csrPattern);
            t.Equals(mem.read64(kGsCsr), csrPattern, "64-bit CSR read should match prior 64-bit write");
            t.Equals(mem.read32(kGsCsr), static_cast<uint32_t>(csrPattern & 0xFFFFFFFFull), "CSR low dword read should match");
            t.Equals(mem.read32(kGsCsr + 4u), static_cast<uint32_t>(csrPattern >> 32), "CSR high dword read should match");

            mem.write32(kGsCsr, 0x11223344u);
            t.Equals(mem.read64(kGsCsr), 0xA1B2C3D411223344ull, "32-bit low write should preserve CSR high dword");

            mem.write32(kGsCsr + 4u, 0x55667788u);
            t.Equals(mem.read64(kGsCsr), 0x5566778811223344ull, "32-bit high write should preserve CSR low dword");

            const uint64_t imrPattern = 0x0123456789ABCDEFull;
            mem.write64(kGsImr, imrPattern);
            t.Equals(mem.read64(kGsImr), imrPattern, "IMR 64-bit read should match prior write");
            t.Equals(mem.read32(kGsImr), 0x89ABCDEFu, "IMR low dword should match");
            t.Equals(mem.read32(kGsImr + 4u), 0x01234567u, "IMR high dword should match");
        });

        tc.Run("unknown GS privileged offsets are no-op and read as zero", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");

            constexpr uint32_t kKnownBusdir = 0x12001040u;
            constexpr uint32_t kUnknown = 0x12001008u; // inside GS priv range, but not mapped by gsRegPtr.

            mem.write64(kKnownBusdir, 0xCAFEBABE12345678ull);
            const uint64_t before = mem.read64(kKnownBusdir);
            mem.write32(kUnknown, 0xDEADBEEFu);
            t.Equals(mem.read32(kUnknown), 0u, "unknown GS offset should read as zero");
            t.Equals(mem.read64(kKnownBusdir), before, "unknown GS writes should not corrupt mapped GS registers");
        });

        tc.Run("GS writeIORegister increments GS write counter", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");

            constexpr uint32_t kGsPmode = 0x12000000u;
            constexpr uint32_t kGsImr = 0x12001010u;

            const uint64_t countBefore = mem.gsWriteCount();
            t.IsTrue(mem.writeIORegister(kGsPmode, 0x11u), "writeIORegister PMODE should succeed");
            t.IsTrue(mem.writeIORegister(kGsImr, 0x22u), "writeIORegister IMR should succeed");
            t.Equals(mem.gsWriteCount(), countBefore + 2ull, "GS IO writes should increment GS write counter");

            t.Equals(mem.readIORegister(kGsPmode), 0x11u, "writeIORegister PMODE value should be readable");
            t.Equals(mem.readIORegister(kGsImr), 0x22u, "writeIORegister IMR value should be readable");
        });

        tc.Run("GsPutIMR and GsGetIMR roundtrip old and new values", [](TestCase &t)
        {
            PS2Runtime runtime;
            t.IsTrue(runtime.memory().initialize(), "runtime memory initialize should succeed");
            runtime.memory().gs().imr = 0xAAAABBBBCCCCDDDDull;

            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0u);
            R5900Context ctx{};

            setRegU64(ctx, 4, 0x3333444411112222ull);
            GsPutIMR(rdram.data(), &ctx, &runtime);

            const uint64_t oldImr = getReturnU64(ctx);
            t.Equals(oldImr, 0xAAAABBBBCCCCDDDDull, "GsPutIMR should return previous IMR");
            t.Equals(runtime.memory().gs().imr, 0x3333444411112222ull, "GsPutIMR should update GS IMR");

            std::memset(&ctx, 0, sizeof(ctx));
            GsGetIMR(rdram.data(), &ctx, &runtime);
            const uint64_t currentImr = getReturnU64(ctx);
            t.Equals(currentImr, 0x3333444411112222ull, "GsGetIMR should return current GS IMR");
        });

        tc.Run("GsSetCrt updates SMODE2 for host presentation mode", [](TestCase &t)
        {
            PS2Runtime runtime;
            t.IsTrue(runtime.memory().initialize(), "runtime memory initialize should succeed");

            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0u);
            R5900Context ctx{};
            setRegU32(ctx, 4, 1u); // interlaced
            setRegU32(ctx, 5, 0u); // NTSC
            setRegU32(ctx, 6, 0u); // field mode

            runtime.memory().gs().pmode = 0u;
            runtime.memory().gs().smode2 = 0u;
            GsSetCrt(rdram.data(), &ctx, &runtime);

            t.Equals(runtime.memory().gs().smode2, 0x1ull,
                     "GsSetCrt should publish interlaced field mode through SMODE2");
            t.Equals(runtime.memory().gs().pmode & 0x3ull, 0x1ull,
                     "GsSetCrt should leave CRT1 enabled for presentation");
            t.Equals(getRegU32Test(ctx, 2), 0u,
                     "GsSetCrt should return success");
        });

        tc.Run("sceGsSetDefDBuffDc seeds display envs and swap applies the selected page", [](TestCase &t)
        {
            PS2Runtime runtime;
            t.IsTrue(runtime.memory().initialize(), "runtime memory initialize should succeed");

            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0u);
            resetGraphForTest(rdram, runtime, 0u, 0u);
            constexpr uint32_t kEnvAddr = 0x4000u;
            constexpr uint32_t kDispEnvSize = 40u;
            constexpr uint32_t kDBuffSize = 0x330u;
            constexpr uint32_t kDispFbOffset = 16u;
            constexpr uint32_t kDisplayOffset = 24u;
            constexpr uint32_t kDraw01Offset = 0x60u;
            constexpr uint32_t kFrame1Offset = kDraw01Offset + 0x00u;
            constexpr uint32_t kFrame1AddrOffset = kDraw01Offset + 0x08u;
            constexpr uint32_t kXYOffset1Offset = kDraw01Offset + 0x20u;
            constexpr uint32_t kXYOffset1AddrOffset = kDraw01Offset + 0x28u;

            R5900Context ctx{};
            setRegU32(ctx, 4, kEnvAddr);
            setRegU32(ctx, 5, 0u);
            setRegU32(ctx, 6, 640u);
            setRegU32(ctx, 7, 448u);
            std::memset(rdram.data() + kEnvAddr, 0xCD, kDBuffSize);
            ps2_stubs::sceGsSetDefDBuffDc(rdram.data(), &ctx, &runtime);

            uint64_t dispfb0 = 0u;
            uint64_t display0 = 0u;
            uint64_t frame10 = 0u;
            uint64_t frame10Addr = 0u;
            uint64_t xyoffset10 = 0u;
            uint64_t xyoffset10Addr = 0u;
            std::memcpy(&dispfb0, rdram.data() + kEnvAddr + kDispFbOffset, sizeof(dispfb0));
            std::memcpy(&display0, rdram.data() + kEnvAddr + kDisplayOffset, sizeof(display0));
            std::memcpy(&frame10, rdram.data() + kEnvAddr + kFrame1Offset, sizeof(frame10));
            std::memcpy(&frame10Addr, rdram.data() + kEnvAddr + kFrame1AddrOffset, sizeof(frame10Addr));
            std::memcpy(&xyoffset10, rdram.data() + kEnvAddr + kXYOffset1Offset, sizeof(xyoffset10));
            std::memcpy(&xyoffset10Addr, rdram.data() + kEnvAddr + kXYOffset1AddrOffset, sizeof(xyoffset10Addr));

            t.Equals((dispfb0 >> 9) & 0x3Fu, 10ull, "dbuff display env should seed FBW from width");
            t.Equals((display0 >> 32) & 0x0FFFull, 2559ull, "libgraph stretches DW to 4 x 640 VCK");
            t.Equals((display0 >> 23) & 0xFull, 3ull, "MAGH 3 maps the 2560 VCK back to 640 pixels");
            t.Equals(display0 & 0xFFFull, 636ull, "NTSC DX");
            t.Equals((display0 >> 12) & 0x7FFull, 25ull, "progressive NTSC DY");
            t.Equals((display0 >> 44) & 0x07FFull, 447ull, "dbuff display env should seed DH from height");
            t.Equals((frame10 >> 16) & 0x3Full, 10ull, "dbuff draw env should seed FRAME FBW from width");
            t.Equals(frame10Addr, 0x4Cull, "dbuff draw env should seed FRAME_1 register id");
            t.Equals(xyoffset10 & 0xFFFFull, 0x6C00ull, "dbuff draw env should seed OFX in 12.4 fixed point");
            t.Equals((xyoffset10 >> 32) & 0xFFFFull, 0x7200ull, "dbuff draw env should seed OFY in 12.4 fixed point");
            t.Equals(xyoffset10Addr, 0x18ull, "dbuff draw env should seed XYOFFSET_1 register id");

            dispfb0 = (dispfb0 & ~0x1FFull) | 150ull;
            std::memcpy(rdram.data() + kEnvAddr + kDispFbOffset, &dispfb0, sizeof(dispfb0));

            uint64_t dispfb1 = dispfb0;
            dispfb1 = (dispfb1 & ~0x1FFull) | 151ull;
            std::memcpy(rdram.data() + kEnvAddr + kDispEnvSize + kDispFbOffset, &dispfb1, sizeof(dispfb1));

            std::memset(&ctx, 0, sizeof(ctx));
            setRegU32(ctx, 4, kEnvAddr);
            setRegU32(ctx, 5, 1u);
            ps2_stubs::sceGsSwapDBuffDc(rdram.data(), &ctx, &runtime);

            t.Equals(runtime.memory().gs().dispfb1 & 0x1FFull, 151ull,
                     "sceGsSwapDBuffDc should program GS to the selected display page");
            t.Equals((runtime.memory().gs().display1 >> 32) & 0x0FFFull, 2559ull,
                     "sceGsSwapDBuffDc should preserve the display width from the seeded env");
            resetGraphForTest(rdram, runtime, 1u, 1u);
        });

        tc.Run("sceGsSetDefDispEnv writes the whole display env like libgraph", [](TestCase &t)
        {
            PS2Runtime runtime;
            t.IsTrue(runtime.memory().initialize(), "runtime memory initialize should succeed");
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0u);
            constexpr uint32_t kEnvAddr = 0x4000u;
            std::memset(rdram.data() + kEnvAddr, 0xCD, sizeof(GsDispEnvMem));

            // Mana Khemia: ResetGraph(0, 1, NTSC, 0) then SetDefDispEnv(disp, psm, 640, 448, 0, 0).
            resetGraphForTest(rdram, runtime, 1u, 0u);
            R5900Context ctx{};
            setRegU32(ctx, 4, kEnvAddr);
            setRegU32(ctx, 5, GS_PSM_CT24);
            setRegU32(ctx, 6, 640u);
            setRegU32(ctx, 7, 448u);
            ps2_stubs::sceGsSetDefDispEnv(rdram.data(), &ctx, &runtime);

            GsDispEnvMem env{};
            std::memcpy(&env, rdram.data() + kEnvAddr, sizeof(env));
            t.Equals(env.pmode, 0x66ull, "PMODE enables read circuit 2 only");
            t.Equals(env.smode2, 1ull, "SMODE2: interlaced, field mode");
            t.Equals(env.dispfb, (static_cast<uint64_t>(GS_PSM_CT24) << 15) | (10ull << 9), "DISPFB: page 0, FBW 10");
            t.Equals(env.display, 636ull | (50ull << 12) | (3ull << 23) | (2559ull << 32) | (447ull << 44),
                     "DISPLAY: interlaced NTSC position and 4x horizontal magnification");
            t.Equals(env.bgcolor, 0ull, "BGCOLOR is black");
            resetGraphForTest(rdram, runtime, 1u, 1u);
        });

        tc.Run("sceGsSetDefDBuffDc keeps the second frame buffer out of the Z buffer", [](TestCase &t)
        {
            PS2Runtime runtime;
            t.IsTrue(runtime.memory().initialize(), "runtime memory initialize should succeed");
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0u);
            constexpr uint32_t kEnvAddr = 0x4000u;

            // 640x448 CT24: 140 pages per buffer, so libgraph puts buffer 1 at page 140 and Z at 280.
            R5900Context ctx{};
            setRegU32(ctx, 4, kEnvAddr);
            setRegU32(ctx, 5, GS_PSM_CT24);
            setRegU32(ctx, 6, 640u);
            setRegU32(ctx, 7, 448u);
            setRegU32(ctx, 10, 1u); // clear
            ps2_stubs::sceGsSetDefDBuffDc(rdram.data(), &ctx, &runtime);

            GsDBuffDcMem db{};
            std::memcpy(&db, rdram.data() + kEnvAddr, sizeof(db));
            t.Equals(db.draw11.zbuf1.value & 0x1FFull, 280ull, "Z should follow both frame buffers");
            // libgraph: SwapDBuffDc(0) shows page 0 (disp[0]) and draws through draw0x into page 140.
            t.Equals(db.disp[0].dispfb & 0x1FFull, 0ull, "disp[0] shows page 0");
            t.Equals(db.disp[1].dispfb & 0x1FFull, 140ull, "disp[1] shows the second buffer");
            t.Equals(db.draw01.frame1.value & 0x1FFull, 140ull, "draw01 renders into the second buffer");
            t.Equals(db.draw02.frame2.value & 0x1FFull, 140ull, "draw02 renders into the second buffer");
            t.Equals(db.draw11.frame1.value & 0x1FFull, 0ull, "draw11 renders into page 0");
            t.Equals(db.draw12.frame2.value & 0x1FFull, 0ull, "draw12 renders into page 0");
            t.Equals(db.clear1.prim.value, static_cast<uint64_t>(GS_PRIM_SPRITE), "both clears are context-1 sprites");
        });

        tc.Run("sceGsSetDefDBuffDc shares one buffer in interlaced field mode", [](TestCase &t)
        {
            PS2Runtime runtime;
            t.IsTrue(runtime.memory().initialize(), "runtime memory initialize should succeed");
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0u);
            constexpr uint32_t kEnvAddr = 0x4000u;
            resetGraphForTest(rdram, runtime, 1u, 0u);

            R5900Context ctx{};
            setRegU32(ctx, 4, kEnvAddr);
            setRegU32(ctx, 5, GS_PSM_CT24);
            setRegU32(ctx, 6, 640u);
            setRegU32(ctx, 7, 224u);
            ps2_stubs::sceGsSetDefDBuffDc(rdram.data(), &ctx, &runtime);

            GsDBuffDcMem db{};
            std::memcpy(&db, rdram.data() + kEnvAddr, sizeof(db));
            t.Equals(db.disp[1].dispfb & 0x1FFull, 0ull, "field mode leaves disp[1] on page 0");
            t.Equals(db.draw01.frame1.value & 0x1FFull, 0ull, "field mode leaves draw01 on page 0");
            t.Equals(db.draw01.zbuf1.value & 0x1FFull, 70ull, "Z follows the single 70-page buffer");
            resetGraphForTest(rdram, runtime, 1u, 1u);
        });

        tc.Run("sceGsSetDefDBuffDc seeds a clear packet and swap clears the draw buffer", [](TestCase &t)
        {
            PS2Runtime runtime;
            t.IsTrue(runtime.memory().initialize(), "runtime memory initialize should succeed");

            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0u);
            constexpr uint32_t kEnvAddr = 0x5000u;
            constexpr uint32_t kDBuffSize = 0x330u;
            constexpr uint32_t kClear0Offset = 0x160u;
            constexpr uint32_t kTestAAddrOffset = kClear0Offset + 0x08u;
            constexpr uint32_t kPrimAddrOffset = kClear0Offset + 0x18u;
            constexpr uint32_t kRgbaqAddrOffset = kClear0Offset + 0x28u;
            constexpr uint32_t kXyz2AAddrOffset = kClear0Offset + 0x38u;
            constexpr uint32_t kXyz2BAddrOffset = kClear0Offset + 0x48u;
            constexpr uint32_t kTestBAddrOffset = kClear0Offset + 0x58u;
            constexpr uint32_t kClear1RgbaqOffset = 0x2D0u + 0x20u;
            constexpr uint32_t kClearColor = 0x80402010u;
            constexpr uint32_t kStackAddr = 0x900u;
            const uint32_t kZTest = 2u;
            const uint32_t kEnableClear = 1u;

            R5900Context ctx{};
            setRegU32(ctx, 4, kEnvAddr);
            setRegU32(ctx, 5, 0u);
            setRegU32(ctx, 6, 640u);
            setRegU32(ctx, 7, 448u);
            setRegU32(ctx, 8, kZTest);
            setRegU32(ctx, 10, kEnableClear);
            setRegU32(ctx, 29, kStackAddr);
            std::memset(rdram.data() + kEnvAddr, 0xCD, kDBuffSize);
            std::memset(runtime.memory().getGSVRAM(), 0xAB, 16u);
            ps2_stubs::sceGsSetDefDBuffDc(rdram.data(), &ctx, &runtime);

            uint64_t testAAddr = 0u;
            uint64_t primAddr = 0u;
            uint64_t rgbaqAddr = 0u;
            uint64_t xyz2AAddr = 0u;
            uint64_t xyz2BAddr = 0u;
            uint64_t testBAddr = 0u;
            std::memcpy(&testAAddr, rdram.data() + kEnvAddr + kTestAAddrOffset, sizeof(testAAddr));
            std::memcpy(&primAddr, rdram.data() + kEnvAddr + kPrimAddrOffset, sizeof(primAddr));
            std::memcpy(&rgbaqAddr, rdram.data() + kEnvAddr + kRgbaqAddrOffset, sizeof(rgbaqAddr));
            std::memcpy(&xyz2AAddr, rdram.data() + kEnvAddr + kXyz2AAddrOffset, sizeof(xyz2AAddr));
            std::memcpy(&xyz2BAddr, rdram.data() + kEnvAddr + kXyz2BAddrOffset, sizeof(xyz2BAddr));
            std::memcpy(&testBAddr, rdram.data() + kEnvAddr + kTestBAddrOffset, sizeof(testBAddr));

            t.Equals(testAAddr, 0x47ull, "dbuff clear packet should program TEST_1 before clearing");
            t.Equals(primAddr, 0x00ull, "dbuff clear packet should program PRIM before clearing");
            t.Equals(rgbaqAddr, 0x01ull, "dbuff clear packet should expose RGBAQ for runtime color updates");
            t.Equals(xyz2AAddr, 0x05ull, "dbuff clear packet should seed the first clear vertex as XYZ2");
            t.Equals(xyz2BAddr, 0x05ull, "dbuff clear packet should seed the second clear vertex as XYZ2");
            t.Equals(testBAddr, 0x47ull, "dbuff clear packet should restore TEST_1 after clearing");

            uint64_t rgbaq = static_cast<uint64_t>(kClearColor);
            std::memcpy(rdram.data() + kEnvAddr + kClear1RgbaqOffset, &rgbaq, sizeof(rgbaq));

            std::memset(&ctx, 0, sizeof(ctx));
            setRegU32(ctx, 4, kEnvAddr);
            setRegU32(ctx, 5, 1u); // buffer 1 draws into page 0
            ps2_stubs::sceGsSwapDBuffDc(rdram.data(), &ctx, &runtime);

            uint32_t clearedPixel = 0u;
            std::memcpy(&clearedPixel, runtime.memory().getGSVRAM(), sizeof(clearedPixel));
            t.Equals(clearedPixel, kClearColor,
                     "sceGsSwapDBuffDc should execute the seeded clear packet against the active draw buffer");

            constexpr uint32_t kMidX = 320u;
            constexpr uint32_t kMidY = 200u;
            const uint32_t kMidOffset = ((kMidY * 640u) + kMidX) * 4u;
            uint32_t clearedMidPixel = 0u;
            std::memcpy(&clearedMidPixel, runtime.memory().getGSVRAM() + kMidOffset, sizeof(clearedMidPixel));
            t.Equals(clearedMidPixel, kClearColor,
                     "sceGsSwapDBuffDc should clear the interior of the active draw buffer, not just the first pixel");

            // A GIF tag that stops after the two draw environments (NLOOP 16) sends no clear.
            constexpr uint32_t kGiftag1Offset = 0x1C0u;
            uint64_t giftag = 0u;
            std::memcpy(&giftag, rdram.data() + kEnvAddr + kGiftag1Offset, sizeof(giftag));
            t.Equals(giftag & 0x7FFFull, 22ull, "a clearing dbuff should send 22 A+D registers");
            giftag = (giftag & ~0x7FFFull) | 16ull;
            std::memcpy(rdram.data() + kEnvAddr + kGiftag1Offset, &giftag, sizeof(giftag));
            std::memset(runtime.memory().getGSVRAM(), 0x5A, 16u);
            std::memset(&ctx, 0, sizeof(ctx));
            setRegU32(ctx, 4, kEnvAddr);
            setRegU32(ctx, 5, 1u);
            ps2_stubs::sceGsSwapDBuffDc(rdram.data(), &ctx, &runtime);
            uint32_t keptPixel = 0u;
            std::memcpy(&keptPixel, runtime.memory().getGSVRAM(), sizeof(keptPixel));
            t.Equals(keptPixel, 0x5A5A5A5Au, "a swap whose GIF tag excludes the clear must leave the draw buffer intact");
        });

        tc.Run("sceGsSetDefDBuffDc accepts trailing args from the recompiler register ABI", [](TestCase &t)
        {
            PS2Runtime runtime;
            t.IsTrue(runtime.memory().initialize(), "runtime memory initialize should succeed");

            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0u);
            constexpr uint32_t kEnvAddr = 0x5400u;
            constexpr uint32_t kDBuffSize = 0x330u;
            constexpr uint32_t kClear0Offset = 0x160u;
            constexpr uint32_t kRgbaqAddrOffset = kClear0Offset + 0x28u;
            constexpr uint32_t kClear1RgbaqOffset = 0x2D0u + 0x20u;
            constexpr uint32_t kStackAddr = 0xA00u;
            constexpr uint32_t kClearColor = 0x40201008u;

            R5900Context ctx{};
            setRegU32(ctx, 4, kEnvAddr);
            setRegU32(ctx, 5, 0u);
            setRegU32(ctx, 6, 640u);
            setRegU32(ctx, 7, 448u);
            setRegU32(ctx, 8, 2u);
            setRegU32(ctx, 9, 58u);
            setRegU32(ctx, 10, 1u);
            setRegU32(ctx, 29, kStackAddr);
            std::memset(rdram.data() + kEnvAddr, 0xCD, kDBuffSize);
            std::memset(runtime.memory().getGSVRAM(), 0xAB, 16u);

            ps2_stubs::sceGsSetDefDBuffDc(rdram.data(), &ctx, &runtime);

            uint64_t rgbaqAddr = 0u;
            std::memcpy(&rgbaqAddr, rdram.data() + kEnvAddr + kRgbaqAddrOffset, sizeof(rgbaqAddr));
            t.Equals(rgbaqAddr, 0x01ull,
                     "sceGsSetDefDBuffDc should seed the clear packet when trailing args arrive in t0-t2");

            const uint64_t rgbaq = static_cast<uint64_t>(kClearColor);
            std::memcpy(rdram.data() + kEnvAddr + kClear1RgbaqOffset, &rgbaq, sizeof(rgbaq));

            std::memset(&ctx, 0, sizeof(ctx));
            setRegU32(ctx, 4, kEnvAddr);
            setRegU32(ctx, 5, 1u); // buffer 1 draws into page 0
            ps2_stubs::sceGsSwapDBuffDc(rdram.data(), &ctx, &runtime);

            uint32_t clearedPixel = 0u;
            std::memcpy(&clearedPixel, runtime.memory().getGSVRAM(), sizeof(clearedPixel));
            t.Equals(clearedPixel, kClearColor,
                     "sceGsSwapDBuffDc should honor a clear packet seeded from register-based trailing args");
        });

        tc.Run("clearFramebufferContext clears the requested context even if another context is active", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            constexpr uint32_t kCtx0Color = 0x11223344u;
            constexpr uint32_t kCtx1Sentinel = 0xAABBCCDDu;

            gs.writeRegister(GS_REG_FRAME_1, (1ull << 16)); // FBP=0, FBW=1, PSMCT32
            gs.writeRegister(GS_REG_SCISSOR_1, (0ull << 0) | (0ull << 16) | (1ull << 32) | (1ull << 48));
            gs.writeRegister(GS_REG_FRAME_2, 150ull | (1ull << 16));
            gs.writeRegister(GS_REG_SCISSOR_2, (0ull << 0) | (0ull << 16) | (1ull << 32) | (1ull << 48));
            gs.writeRegister(GS_REG_PRIM, static_cast<uint64_t>(GS_PRIM_POINT) | (1ull << 9));

            writeReferenceFramePSMCT32Pixel(vram, 150u, 1u, 0u, 1u, kCtx1Sentinel);

            t.IsTrue(gs.clearFramebufferContext(0u, kCtx0Color),
                     "context-targeted clear should succeed for a configured CT32 framebuffer");

            const uint32_t ctx0Pixel = readReferenceFramePSMCT32Pixel(vram, 0u, 1u, 0u, 1u);
            t.Equals(ctx0Pixel, kCtx0Color,
                     "context-targeted clear should write the requested context even when PRIM.ctxt points elsewhere");

            const uint32_t ctx1Pixel = readReferenceFramePSMCT32Pixel(vram, 150u, 1u, 0u, 1u);
            t.Equals(ctx1Pixel, kCtx1Sentinel,
                     "context-targeted clear should leave the other context framebuffer untouched");
        });

        tc.Run("sceGsSetDefClear builds a clear packet that wipes the target and restores TEST", [](TestCase &t)
        {
            PS2Runtime runtime;
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0u);
            constexpr uint32_t kClearAddr = 0x4000u;
            constexpr uint32_t kSp = 0x8000u;

            // libgraph ABI as compiled into the game: x..g in a2..t3, then b, a, z at sp+0, sp+8, sp+16.
            R5900Context ctx{};
            setRegU32(ctx, 4, kClearAddr);
            setRegU32(ctx, 5, 2u); // ztest GEQUAL
            setRegU32(ctx, 6, 0u);
            setRegU32(ctx, 7, 0u);
            setRegU32(ctx, 8, 8u);
            setRegU32(ctx, 9, 8u);
            setRegU32(ctx, 10, 0x11u);
            setRegU32(ctx, 11, 0x22u);
            setRegU32(ctx, 29, kSp);
            const uint32_t b = 0x33u, a = 0x44u, z = 0x1234u;
            std::memcpy(rdram.data() + kSp + 0u, &b, 4);
            std::memcpy(rdram.data() + kSp + 8u, &a, 4);
            std::memcpy(rdram.data() + kSp + 16u, &z, 4);
            ps2_stubs::sceGsSetDefClear(rdram.data(), &ctx, &runtime);
            t.Equals(getRegU32Test(ctx, 2), 6u, "sceGsSetDefClear should return the packet length in qwords");

            uint64_t pairs[12]{};
            std::memcpy(pairs, rdram.data() + kClearAddr, sizeof(pairs));
            t.Equals(pairs[0], 0x30000ull, "the clear should draw with ZTST ALWAYS");
            t.Equals(pairs[10], 0x50000ull, "the trailing TEST should restore the caller's ztest");
            t.Equals(pairs[11], static_cast<uint64_t>(GS_REG_TEST_1), "TEST is written to context 1");

            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0xABu);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);
            gs.writeRegister(GS_REG_FRAME_1, (1ull << 16) | (static_cast<uint64_t>(GS_PSM_CT32) << 24));
            gs.writeRegister(GS_REG_ZBUF_1, (64ull) | (1ull << 32));
            gs.writeRegister(GS_REG_SCISSOR_1, (63ull << 16) | (63ull << 48));
            gs.writeRegister(GS_REG_XYOFFSET_1, 0ull);
            for (int i = 0; i < 6; ++i)
                gs.writeRegister(static_cast<uint8_t>(pairs[i * 2 + 1]), pairs[i * 2]);

            t.Equals(gs.ReadVram(GS_PSM_CT32, 0u, 1u, 3u, 3u), 0x44332211u, "pixels inside the clear rectangle take the clear colour");
            t.Equals(gs.ReadVram(GS_PSM_CT32, 0u, 1u, 12u, 12u), 0xABABABABu, "pixels outside the rectangle are untouched");
        });

        tc.Run("sceGszbufaddr takes psm, width and height in a0-a2 and counts one buffer in field mode", [](TestCase &t)
        {
            PS2Runtime runtime;
            t.IsTrue(runtime.memory().initialize(), "runtime memory initialize should succeed");
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0u);
            auto zbufaddr = [&](uint32_t psm, uint32_t w, uint32_t h)
            {
                R5900Context ctx{};
                setRegU32(ctx, 4, psm);
                setRegU32(ctx, 5, w);
                setRegU32(ctx, 6, h);
                setRegU32(ctx, 7, 0x1234u); // not an argument
                ps2_stubs::sceGszbufaddr(rdram.data(), &ctx, &runtime);
                return getRegU32Test(ctx, 2);
            };

            resetGraphForTest(rdram, runtime, 0u, 0u);
            t.Equals(zbufaddr(GS_PSM_CT32, 640u, 448u), 280u, "progressive: Z follows two 140-page CT32 buffers");
            t.Equals(zbufaddr(GS_PSM_CT16, 640u, 448u), 140u, "CT16 uses 64-line pages: two 70-page buffers");

            resetGraphForTest(rdram, runtime, 1u, 0u);
            t.Equals(zbufaddr(GS_PSM_CT32, 640u, 448u), 140u, "interlaced field mode counts a single buffer");

            resetGraphForTest(rdram, runtime, 1u, 1u);
            t.Equals(zbufaddr(GS_PSM_CT32, 640u, 448u), 280u, "interlaced frame mode counts both buffers");
        });

        tc.Run("sceGsSetDefDrawEnv places ZBUF with the draw psm, not the env pointer", [](TestCase &t)
        {
            PS2Runtime runtime;
            t.IsTrue(runtime.memory().initialize(), "runtime memory initialize should succeed");
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0u);
            resetGraphForTest(rdram, runtime, 1u, 0u);

            // Mana Khemia's 2D layer: SetDefDrawEnv(env, PSMCT16, 640, 448, ztest, zpsm 0).
            constexpr uint32_t kEnvAddr = 0x4000u;
            R5900Context ctx{};
            setRegU32(ctx, 4, kEnvAddr);
            setRegU32(ctx, 5, GS_PSM_CT16);
            setRegU32(ctx, 6, 640u);
            setRegU32(ctx, 7, 448u);
            setRegU32(ctx, 8, 1u);
            setRegU32(ctx, 9, 0u);
            ps2_stubs::sceGsSetDefDrawEnv(rdram.data(), &ctx, &runtime);

            GsDrawEnv1Mem env{};
            std::memcpy(&env, rdram.data() + kEnvAddr, sizeof(env));
            t.Equals(env.zbuf1.value & 0x1FFull, 70ull, "ZBP should be libgraph's sceGszbufaddr(CT16, 640, 448)");
        });

        tc.Run("sceGsPutDrawEnv sends the NLOOP A+D pairs that follow the GIF tag", [](TestCase &t)
        {
            PS2Runtime runtime;
            t.IsTrue(runtime.memory().initialize(), "runtime memory initialize should succeed");
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0u);
            constexpr uint32_t kTagAddr = 0x4000u;
            constexpr uint32_t kColor = 0x80123456u;
            const uint64_t pairs[][2] = {
                {(1ull << 16) | (static_cast<uint64_t>(GS_PSM_CT32) << 24), GS_REG_FRAME_1},
                {64ull | (1ull << 32), GS_REG_ZBUF_1},
                {(7ull << 16) | (7ull << 48), GS_REG_SCISSOR_1},
                {0ull, GS_REG_XYOFFSET_1},
                {0x30000ull, GS_REG_TEST_1},
                {static_cast<uint64_t>(GS_PRIM_SPRITE), GS_REG_PRIM},
                {kColor, GS_REG_RGBAQ},
                {0ull, GS_REG_XYZ2},
                {(8ull << 4) | ((8ull << 4) << 16), GS_REG_XYZ2},
            };
            const uint64_t tag[2] = {makeGiftagAplusD(9u), 0xEull};
            std::memcpy(rdram.data() + kTagAddr, tag, sizeof(tag));
            std::memcpy(rdram.data() + kTagAddr + 16u, pairs, sizeof(pairs));

            R5900Context ctx{};
            setRegU32(ctx, 4, kTagAddr);
            ps2_stubs::sceGsPutDrawEnv(rdram.data(), &ctx, &runtime);
            t.Equals(getRegU32Test(ctx, 2), 0u, "sceGsPutDrawEnv should return 0");
            t.Equals(runtime.gs().ReadVram(GS_PSM_CT32, 0u, 1u, 3u, 3u), kColor,
                     "every pair after the tag, including the closing XYZ2, should reach the GS");
        });

        tc.Run("sceGsSetDefDrawEnv2 truncates FBW where sceGsSetDefDrawEnv rounds it up", [](TestCase &t)
        {
            PS2Runtime runtime;
            t.IsTrue(runtime.memory().initialize(), "runtime memory initialize should succeed");
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0u);
            constexpr uint32_t kEnv1 = 0x4000u;
            constexpr uint32_t kEnv2 = 0x4100u;
            R5900Context ctx{};
            setRegU32(ctx, 4, kEnv1);
            setRegU32(ctx, 5, GS_PSM_CT32);
            setRegU32(ctx, 6, 600u);
            setRegU32(ctx, 7, 448u);
            ps2_stubs::sceGsSetDefDrawEnv(rdram.data(), &ctx, &runtime);
            setRegU32(ctx, 4, kEnv2);
            ps2_stubs::sceGsSetDefDrawEnv2(rdram.data(), &ctx, &runtime);

            GsDrawEnv1Mem env1{};
            GsDrawEnv2Mem env2{};
            std::memcpy(&env1, rdram.data() + kEnv1, sizeof(env1));
            std::memcpy(&env2, rdram.data() + kEnv2, sizeof(env2));
            t.Equals((env1.frame1.value >> 16) & 0x3Full, 10ull, "FRAME_1 FBW is (600 + 63) >> 6");
            t.Equals((env2.frame2.value >> 16) & 0x3Full, 9ull, "FRAME_2 FBW is 600 >> 6");
        });

        tc.Run("sceGsSetDefDrawEnv reads ztest and zpsm from t0/t1 even when both are zero", [](TestCase &t)
        {
            PS2Runtime runtime;
            t.IsTrue(runtime.memory().initialize(), "runtime memory initialize should succeed");
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0u);
            constexpr uint32_t kEnvAddr = 0x4000u;
            constexpr uint32_t kSp = 0x8000u;
            const uint32_t staleFrame[2] = {2u, 0xAu}; // whatever the caller left at sp+16/sp+20
            std::memcpy(rdram.data() + kSp + 16u, staleFrame, sizeof(staleFrame));

            R5900Context ctx{};
            setRegU32(ctx, 4, kEnvAddr);
            setRegU32(ctx, 5, GS_PSM_CT16);
            setRegU32(ctx, 6, 640u);
            setRegU32(ctx, 7, 448u);
            setRegU32(ctx, 8, 0u);
            setRegU32(ctx, 9, 0u);
            setRegU32(ctx, 29, kSp);
            ps2_stubs::sceGsSetDefDrawEnv(rdram.data(), &ctx, &runtime);

            GsDrawEnv1Mem env{};
            std::memcpy(&env, rdram.data() + kEnvAddr, sizeof(env));
            t.Equals(env.test1.value, 0x30000ull, "ztest 0 should draw with ZTST ALWAYS");
            t.Equals(env.zbuf1.value >> 24, 0x100ull, "ztest 0 should mask Z writes with zpsm 0");
        });

        tc.Run("XYZ3 culls a triangle strip primitive without desynchronizing the vertex queue", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            constexpr uint32_t kColor = 0xFF0000FFu;
            constexpr uint64_t kFrame =
                (1ull << 16) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 24);
            constexpr uint64_t kZbuf = (1ull << 32);
            constexpr uint64_t kScissor =
                (6ull << 16) |
                (6ull << 48);

            auto xyz = [](uint32_t x, uint32_t y) -> uint64_t
            {
                return static_cast<uint64_t>(x * 16u) |
                       (static_cast<uint64_t>(y * 16u) << 16);
            };

            gs.writeRegister(GS_REG_FRAME_1, kFrame);
            gs.writeRegister(GS_REG_ZBUF_1, kZbuf);
            gs.writeRegister(GS_REG_SCISSOR_1, kScissor);
            gs.writeRegister(GS_REG_XYOFFSET_1, 0ull);
            gs.writeRegister(GS_REG_TEST_1, 0x30000ull);
            gs.writeRegister(GS_REG_PRIM, static_cast<uint64_t>(GS_PRIM_TRISTRIP));
            gs.writeRegister(GS_REG_RGBAQ, kColor);

            // ABC is rejected by XYZ3. D must then draw BCD, not stale ABC.
            gs.writeRegister(GS_REG_XYZ2, xyz(0u, 0u));
            gs.writeRegister(GS_REG_XYZ2, xyz(6u, 0u));
            gs.writeRegister(GS_REG_XYZ3, xyz(0u, 6u));
            gs.writeRegister(GS_REG_XYZ2, xyz(6u, 6u));

            gs.writeRegister(GS_REG_FINISH, 0ull); // drawing may be batched until the GS is synchronized
            t.Equals(readReferencePSMCT32Pixel(vram, 0u, 1u, 1u, 1u), 0u,
                     "XYZ3 should suppress the completed ABC triangle");
            t.Equals(readReferencePSMCT32Pixel(vram, 0u, 1u, 4u, 4u), kColor,
                     "the next XYZ2 should draw BCD from the advanced strip queue");
        });

        tc.Run("GS fog blends the shaded color toward FOGCOL before framebuffer blending", [](TestCase &t)
        {
            auto renderFoggedPoint = [](bool fogEnabled, uint8_t fog, uint32_t fogColor = 0u) -> uint32_t
            {
                std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
                GS gs;
                gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

                constexpr uint64_t kFrame =
                    (1ull << 16) |
                    (static_cast<uint64_t>(GS_PSM_CT32) << 24);
                constexpr uint64_t kZbuf = (1ull << 32);
                constexpr uint64_t kWhite = 0x80FFFFFFull;

                gs.writeRegister(GS_REG_FRAME_1, kFrame);
                gs.writeRegister(GS_REG_ZBUF_1, kZbuf);
                gs.writeRegister(GS_REG_SCISSOR_1, 0ull);
                gs.writeRegister(GS_REG_XYOFFSET_1, 0ull);
                gs.writeRegister(GS_REG_TEST_1, 0x30000ull);
                gs.writeRegister(GS_REG_FOGCOL, fogColor);
                gs.writeRegister(
                    GS_REG_PRIM,
                    static_cast<uint64_t>(GS_PRIM_POINT) |
                        (static_cast<uint64_t>(fogEnabled ? 1u : 0u) << 5));
                gs.writeRegister(GS_REG_RGBAQ, kWhite);
                gs.writeRegister(GS_REG_FOG, static_cast<uint64_t>(fog) << 56);
                gs.writeRegister(GS_REG_XYZ2, 0ull);

                gs.writeRegister(GS_REG_FINISH, 0ull); // drawing may be batched until the GS is synchronized
                return readReferencePSMCT32Pixel(vram, 0u, 1u, 0u, 0u);
            };

            t.Equals(renderFoggedPoint(false, 0x80u), 0x80FFFFFFu,
                     "FOG and FOGCOL must not affect primitives with FGE disabled");
            t.Equals(renderFoggedPoint(true, 0x80u), 0x807F7F7Fu,
                     "F=0x80 over black FOGCOL should halve the point RGB and preserve alpha");
            t.Equals(renderFoggedPoint(true, 0x00u), 0x80000000u,
                     "F=0 should replace the point RGB with black FOGCOL");
            t.Equals(renderFoggedPoint(true, 0x00u, 0x00302010u), 0x802F1F0Fu,
                     "F=0 should replace point RGB with the programmed FOGCOL");
        });

        tc.Run("PRMODE supplies primitive attributes while PRMODECONT AC is clear", [](TestCase &t)
        {
            auto renderPoint = [](bool usePrmodeAttributes) -> uint32_t
            {
                std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
                GS gs;
                gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

                constexpr uint64_t kFrame =
                    (1ull << 16) |
                    (static_cast<uint64_t>(GS_PSM_CT32) << 24);
                constexpr uint64_t kZbuf = (1ull << 32);

                gs.writeRegister(GS_REG_FRAME_1, kFrame);
                gs.writeRegister(GS_REG_ZBUF_1, kZbuf);
                gs.writeRegister(GS_REG_SCISSOR_1, 0ull);
                gs.writeRegister(GS_REG_XYOFFSET_1, 0ull);
                gs.writeRegister(GS_REG_TEST_1, 0x30000ull);
                gs.writeRegister(GS_REG_FOGCOL, 0ull);
                gs.writeRegister(GS_REG_RGBAQ, 0x80FFFFFFull);
                gs.writeRegister(GS_REG_FOG, 0ull);
                gs.writeRegister(GS_REG_PRMODE, 1ull << 5);
                gs.writeRegister(GS_REG_PRMODECONT, usePrmodeAttributes ? 0ull : 1ull);

                // FGE is clear in PRIM. AC decides whether that clear bit or
                // PRMODE's set bit supplies the effective fog enable.
                gs.writeRegister(GS_REG_PRIM, static_cast<uint64_t>(GS_PRIM_POINT));
                gs.writeRegister(GS_REG_XYZ2, 0ull);

                gs.writeRegister(GS_REG_FINISH, 0ull); // drawing may be batched until the GS is synchronized
                return readReferencePSMCT32Pixel(vram, 0u, 1u, 0u, 0u);
            };

            t.Equals(renderPoint(true), 0x80000000u,
                     "AC=0 should retain FGE from PRMODE across a PRIM write");
            t.Equals(renderPoint(false), 0x80FFFFFFu,
                     "AC=1 should source FGE from PRIM instead of PRMODE");
        });

        tc.Run("PABE bypasses alpha blend for low-alpha source pixels", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            gs.writeRegister(GS_REG_FRAME_1, (1ull << 16)); // FBW=1, PSMCT32, FBP=0
            gs.writeRegister(GS_REG_ZBUF_1, (1ull << 32));
            gs.writeRegister(GS_REG_SCISSOR_1, 0ull);
            gs.writeRegister(GS_REG_ALPHA_1, 0x6000000064ull);
            gs.writeRegister(GS_REG_TEST_1, 0x30000ull);
            gs.writeRegister(GS_REG_PRIM, static_cast<uint64_t>(GS_PRIM_POINT) | (1ull << 6));

            const uint32_t dstWhite = 0xFFFFFFFFu;
            std::memcpy(vram.data(), &dstWhite, sizeof(dstWhite));

            gs.writeRegister(GS_REG_PABE, 0ull);
            gs.writeRegister(GS_REG_RGBAQ, 0x01000000ull);
            gs.writeRegister(GS_REG_XYZ2, 0ull);

            uint32_t blendedPixel = 0u;
            gs.writeRegister(GS_REG_FINISH, 0ull); // drawing may be batched until the GS is synchronized
            std::memcpy(&blendedPixel, vram.data(), sizeof(blendedPixel));
            t.Equals(blendedPixel, 0x013F3F3Fu,
                     "without PABE, low-alpha fullscreen copies should still apply ALPHA blending");

            std::memcpy(vram.data(), &dstWhite, sizeof(dstWhite));

            gs.writeRegister(GS_REG_PRIM, static_cast<uint64_t>(GS_PRIM_POINT) | (1ull << 6));
            gs.writeRegister(GS_REG_PABE, 1ull);
            gs.writeRegister(GS_REG_RGBAQ, 0x01000000ull);
            gs.writeRegister(GS_REG_XYZ2, 0ull);

            uint32_t pabeBypassedPixel = 0u;
            gs.writeRegister(GS_REG_FINISH, 0ull); // drawing may be batched until the GS is synchronized
            std::memcpy(&pabeBypassedPixel, vram.data(), sizeof(pabeBypassedPixel));
            t.Equals(pabeBypassedPixel, 0x01000000u,
                     "with PABE enabled, low-alpha source pixels should bypass ALPHA blending and overwrite the destination");

            std::memcpy(vram.data(), &dstWhite, sizeof(dstWhite));

            gs.writeRegister(GS_REG_PRIM, static_cast<uint64_t>(GS_PRIM_POINT) | (1ull << 6));
            gs.writeRegister(GS_REG_PABE, 1ull);
            gs.writeRegister(GS_REG_RGBAQ, 0x80000000ull);
            gs.writeRegister(GS_REG_XYZ2, 0ull);

            uint32_t highAlphaPixel = 0u;
            gs.writeRegister(GS_REG_FINISH, 0ull); // drawing may be batched until the GS is synchronized
            std::memcpy(&highAlphaPixel, vram.data(), sizeof(highAlphaPixel));
            t.Equals(highAlphaPixel, 0x803F3F3Fu,
                     "with PABE enabled, high-alpha source pixels should still use the configured ALPHA blend");
        });

        tc.Run("FBA forces the framebuffer alpha high bit on CT32 writes", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            gs.writeRegister(GS_REG_FRAME_1, (1ull << 16));
            gs.writeRegister(GS_REG_ZBUF_1, (1ull) << 32);
            gs.writeRegister(GS_REG_SCISSOR_1, 0ull);
            gs.writeRegister(GS_REG_TEST_1, 0x30000ull);

            gs.writeRegister(GS_REG_PRIM, static_cast<uint64_t>(GS_PRIM_POINT));
            gs.writeRegister(GS_REG_FBA_1, 0ull);
            gs.writeRegister(GS_REG_RGBAQ, 0x01112233ull);
            gs.writeRegister(GS_REG_XYZ2, 0ull);

            uint32_t pixelWithoutFba = 0u;
            gs.writeRegister(GS_REG_FINISH, 0ull); // drawing may be batched until the GS is synchronized
            std::memcpy(&pixelWithoutFba, vram.data(), sizeof(pixelWithoutFba));
            t.Equals(pixelWithoutFba, 0x01112233u,
                     "without FBA, CT32 writes should preserve the source alpha byte");

            std::memset(vram.data(), 0, sizeof(uint32_t));

            gs.writeRegister(GS_REG_PRIM, static_cast<uint64_t>(GS_PRIM_POINT));
            gs.writeRegister(GS_REG_FBA_1, 1ull);
            gs.writeRegister(GS_REG_RGBAQ, 0x01112233ull);
            gs.writeRegister(GS_REG_XYZ2, 0ull);

            uint32_t pixelWithFba = 0u;
            gs.writeRegister(GS_REG_FINISH, 0ull); // drawing may be batched until the GS is synchronized
            std::memcpy(&pixelWithFba, vram.data(), sizeof(pixelWithFba));
            t.Equals(pixelWithFba, 0x81112233u,
                     "with FBA enabled, CT32 writes should force the framebuffer alpha high bit");
        });

        tc.Run("CT32 raster writes alias cleanly into later CT32 texture sampling", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            constexpr uint64_t kFrame1 =
                (0ull << 0) |
                (1ull << 16) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 24);
            constexpr uint64_t kZbuf1 = (1ull << 32);
            constexpr uint64_t kScissor1 =
                (0ull << 0) |
                (1ull << 16) |
                (0ull << 32) |
                (1ull << 48);
            constexpr uint64_t kFrame2 =
                (150ull << 0) |
                (1ull << 16) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 24);
            constexpr uint64_t kZbuf2 = (1ull << 32);
            constexpr uint64_t kScissor2 = 0ull;
            constexpr uint64_t kTex0_2 =
                (0ull << 0) |
                (1ull << 14) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 20) |
                (0ull << 26) |
                (1ull << 30) |
                (1ull << 34) |
                (1ull << 35);
            constexpr uint64_t kPointPrim = static_cast<uint64_t>(GS_PRIM_POINT);
            constexpr uint64_t kCopyPrim =
                static_cast<uint64_t>(GS_PRIM_SPRITE) |
                (1ull << 4) |
                (1ull << 8) |
                (1ull << 9);
            constexpr uint64_t kSourceColor = 0x80665544ull;
            constexpr uint64_t kPointXyz =
                (0ull << 0) |
                (16ull << 16);
            constexpr uint64_t kUvRow1 =
                (0ull << 0) |
                (16ull << 16);

            gs.writeRegister(GS_REG_FRAME_1, kFrame1);
            gs.writeRegister(GS_REG_ZBUF_1, kZbuf1);
            gs.writeRegister(GS_REG_SCISSOR_1, kScissor1);
            gs.writeRegister(GS_REG_XYOFFSET_1, 0ull);
            gs.writeRegister(GS_REG_TEST_1, 0x30000ull);
            gs.writeRegister(GS_REG_PRIM, kPointPrim);
            gs.writeRegister(GS_REG_RGBAQ, kSourceColor);
            gs.writeRegister(GS_REG_XYZ2, kPointXyz);

            gs.writeRegister(GS_REG_FRAME_2, kFrame2);
            gs.writeRegister(GS_REG_ZBUF_2, kZbuf2);
            gs.writeRegister(GS_REG_SCISSOR_2, kScissor2);
            gs.writeRegister(GS_REG_XYOFFSET_2, 0ull);
            gs.writeRegister(GS_REG_TEST_2, 0x30000ull);
            gs.writeRegister(GS_REG_TEX0_2, kTex0_2);
            gs.writeRegister(GS_REG_PRIM, kCopyPrim);
            gs.writeRegister(GS_REG_RGBAQ, 0x80808080ull);
            gs.writeRegister(GS_REG_UV, kUvRow1);
            gs.writeRegister(GS_REG_XYZ2, 0ull);
            gs.writeRegister(GS_REG_UV, kUvRow1);
            gs.writeRegister(GS_REG_XYZ2, 0ull);

            gs.writeRegister(GS_REG_FINISH, 0ull); // drawing may be batched until the GS is synchronized
            const uint32_t dstPixel = readReferenceFramePSMCT32Pixel(vram, 150u, 1u, 0u, 0u);
            t.Equals(dstPixel, static_cast<uint32_t>(kSourceColor),
                     "CT32 primitives should land in the same local-memory layout that later CT32 texture sampling expects");
        });

        tc.Run("FST sprite 1:1 CT32 copies preserve source texels at the right and bottom edges", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            constexpr uint32_t kTexTbp = 64u;
            constexpr uint64_t kFrame =
                (150ull << 0) |
                (1ull << 16) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 24);
            constexpr uint64_t kZbuf = (1ull << 32);
            constexpr uint64_t kScissor =
                (0ull << 0) |
                (3ull << 16) |
                (0ull << 32) |
                (3ull << 48);
            constexpr uint64_t kTex0 =
                (static_cast<uint64_t>(kTexTbp) << 0) |
                (1ull << 14) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 20) |
                (2ull << 26) |
                (2ull << 30) |
                (1ull << 34);
            constexpr uint64_t kPrim =
                static_cast<uint64_t>(GS_PRIM_SPRITE) |
                (1ull << 4) |
                (1ull << 8);
            constexpr uint64_t kXyz0 = 0ull;
            constexpr uint64_t kXyz1 =
                (static_cast<uint64_t>(4u << 4) << 0) |
                (static_cast<uint64_t>(4u << 4) << 16);
            constexpr uint64_t kUv0 = 0ull;
            constexpr uint64_t kUv1 =
                ((4ull * 16ull) << 0) |
                ((4ull * 16ull) << 16);
            constexpr uint32_t kSourcePixels[4] = {
                0x800000FFu,
                0x8000FF00u,
                0x80FF0000u,
                0x80FFFFFFu,
            };

            for (uint32_t y = 0u; y < 4u; ++y)
            {
                for (uint32_t x = 0u; x < 4u; ++x)
                {
                    writeReferencePSMCT32Pixel(vram, kTexTbp, 1u, x, y, kSourcePixels[x]);
                }
            }

            gs.writeRegister(GS_REG_FRAME_1, kFrame);
            gs.writeRegister(GS_REG_ZBUF_1, kZbuf);
            gs.writeRegister(GS_REG_SCISSOR_1, kScissor);
            gs.writeRegister(GS_REG_XYOFFSET_1, 0ull);
            gs.writeRegister(GS_REG_TEST_1, 0x30000ull);
            gs.writeRegister(GS_REG_ALPHA_1, 0ull);
            gs.writeRegister(GS_REG_TEX0_1, kTex0);
            gs.writeRegister(GS_REG_TEX1_1, 0ull);
            gs.writeRegister(GS_REG_PRIM, kPrim);
            gs.writeRegister(GS_REG_RGBAQ, 0x80808080ull);
            gs.writeRegister(GS_REG_UV, kUv0);
            gs.writeRegister(GS_REG_XYZ2, kXyz0);
            gs.writeRegister(GS_REG_UV, kUv1);
            gs.writeRegister(GS_REG_XYZ2, kXyz1);
            gs.writeRegister(GS_REG_FINISH, 0ull); // drawing may be batched until the GS is synchronized

            for (uint32_t y = 0u; y < 4u; ++y)
            {
                for (uint32_t x = 0u; x < 4u; ++x)
                {
                    const uint32_t pixel = readReferenceFramePSMCT32Pixel(vram, 150u, 1u, x, y);
                    t.Equals(pixel, kSourcePixels[x],
                             "1:1 FST sprite copies should preserve each source texel without off-by-one edge skew");
                }
            }
        });

        tc.Run("fullscreen display copy tracks the preferred presentation source frame", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            constexpr uint64_t kFrame2 =
                150ull |
                (10ull << 16) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 24);
            constexpr uint64_t kScissor2 =
                (0ull << 0) |
                (639ull << 16) |
                (0ull << 32) |
                (479ull << 48);
            constexpr uint64_t kXYOffset2 =
                (static_cast<uint64_t>(1728u << 4) << 0) |
                (static_cast<uint64_t>(1808u << 4) << 32);
            constexpr uint64_t kAlpha2 = 0x6000000064ull;
            constexpr uint64_t kTest2 = 0x30000ull;
            constexpr uint64_t kTex0_2 =
                (0ull << 0) |
                (10ull << 14) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 20) |
                (10ull << 26) |
                (9ull << 30) |
                (1ull << 34);
            constexpr uint64_t kPrimCopy =
                static_cast<uint64_t>(GS_PRIM_SPRITE) |
                (1ull << 4) |
                (1ull << 6) |
                (1ull << 8) |
                (1ull << 9);
            constexpr uint64_t kXyz0 =
                (static_cast<uint64_t>(1728u << 4) << 0) |
                (static_cast<uint64_t>(1808u << 4) << 16) |
                (256ull << 32);
            constexpr uint64_t kXyz1 =
                (static_cast<uint64_t>(2368u << 4) << 0) |
                (static_cast<uint64_t>(2288u << 4) << 16) |
                (256ull << 32);
            constexpr uint64_t kUv0 =
                (8ull << 0) |
                (8ull << 16);
            constexpr uint64_t kUv1 =
                ((8ull + (640ull * 16ull)) << 0) |
                ((8ull + (480ull * 16ull)) << 16);

            gs.writeRegister(GS_REG_FRAME_2, kFrame2);
            gs.writeRegister(GS_REG_SCISSOR_2, kScissor2);
            gs.writeRegister(GS_REG_XYOFFSET_2, kXYOffset2);
            gs.writeRegister(GS_REG_ALPHA_2, kAlpha2);
            gs.writeRegister(GS_REG_TEST_2, kTest2);
            gs.writeRegister(GS_REG_TEX0_2, kTex0_2);
            gs.writeRegister(GS_REG_PRIM, kPrimCopy);
            gs.writeRegister(GS_REG_RGBAQ, 0x80808080ull);
            gs.writeRegister(GS_REG_UV, kUv0);
            gs.writeRegister(GS_REG_XYZ2, kXyz0);
            gs.writeRegister(GS_REG_UV, kUv1);
            gs.writeRegister(GS_REG_XYZ2, kXyz1);

            GSFrameReg preferredSource{};
            uint32_t preferredDestFbp = 0u;
            t.IsTrue(gs.getPreferredDisplaySource(preferredSource, preferredDestFbp),
                     "fullscreen display-copy sprites should record their source frame for host presentation");
            t.Equals(preferredDestFbp, 150u,
                     "preferred presentation tracking should target the copied display page");
            t.Equals(preferredSource.fbp, 0u,
                     "preferred presentation tracking should expose the copy source frame base");
            t.Equals(preferredSource.fbw, 10u,
                     "preferred presentation tracking should expose the copy source width");
            t.Equals(static_cast<uint32_t>(preferredSource.psm), static_cast<uint32_t>(GS_PSM_CT32),
                     "preferred presentation tracking should expose the copy source format");

            gs.writeRegister(GS_REG_PRIM, static_cast<uint64_t>(GS_PRIM_POINT) | (1ull << 9));
            gs.writeRegister(GS_REG_RGBAQ, 0xFFFFFFFFull);
            gs.writeRegister(GS_REG_XYZ2, kXyz0);

            t.IsFalse(gs.getPreferredDisplaySource(preferredSource, preferredDestFbp),
                      "non-copy primitives that touch the display target should invalidate the preferred presentation source");
        });

        tc.Run("latched host presentation frame stays stable until the next latch", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GSRegisters regs{};
            regs.pmode = 1ull;
            regs.dispfb1 =
                150ull |
                (10ull << 9) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 15);
            regs.display1 =
                (639ull << 32) |
                (447ull << 44);

            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), &regs);

            constexpr uint32_t kDisplayPixel = 0x00332211u;
            constexpr uint32_t kSourcePixel = 0x00665544u;
            constexpr uint32_t kUpdatedSourcePixel = 0x00998877u;
            writeReferenceFramePSMCT32Pixel(vram, 150u, 10u, 0u, 0u, kDisplayPixel);
            std::memcpy(vram.data() + 0u, &kSourcePixel, sizeof(kSourcePixel));

            constexpr uint64_t kFrame2 =
                150ull |
                (10ull << 16) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 24);
            constexpr uint64_t kZbuf2 = (1ull << 32);
            constexpr uint64_t kScissor2 =
                (0ull << 0) |
                (639ull << 16) |
                (0ull << 32) |
                (479ull << 48);
            constexpr uint64_t kXYOffset2 =
                (static_cast<uint64_t>(1728u << 4) << 0) |
                (static_cast<uint64_t>(1808u << 4) << 32);
            constexpr uint64_t kAlpha2 = 0x6000000064ull;
            constexpr uint64_t kTest2 = 0x30000ull;
            constexpr uint64_t kTex0_2 =
                (0ull << 0) |
                (10ull << 14) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 20) |
                (10ull << 26) |
                (9ull << 30) |
                (1ull << 34);
            constexpr uint64_t kPrimCopy =
                static_cast<uint64_t>(GS_PRIM_SPRITE) |
                (1ull << 4) |
                (1ull << 6) |
                (1ull << 8) |
                (1ull << 9);
            constexpr uint64_t kXyz0 =
                (static_cast<uint64_t>(1728u << 4) << 0) |
                (static_cast<uint64_t>(1808u << 4) << 16) |
                (256ull << 32);
            constexpr uint64_t kXyz1 =
                (static_cast<uint64_t>(2368u << 4) << 0) |
                (static_cast<uint64_t>(2288u << 4) << 16) |
                (256ull << 32);
            constexpr uint64_t kUv0 =
                (8ull << 0) |
                (8ull << 16);
            constexpr uint64_t kUv1 =
                ((8ull + (640ull * 16ull)) << 0) |
                ((8ull + (480ull * 16ull)) << 16);

            gs.writeRegister(GS_REG_FRAME_2, kFrame2);
            gs.writeRegister(GS_REG_ZBUF_2, kZbuf2);
            gs.writeRegister(GS_REG_SCISSOR_2, kScissor2);
            gs.writeRegister(GS_REG_XYOFFSET_2, kXYOffset2);
            gs.writeRegister(GS_REG_ALPHA_2, kAlpha2);
            gs.writeRegister(GS_REG_TEST_2, kTest2);
            gs.writeRegister(GS_REG_TEX0_2, kTex0_2);
            gs.writeRegister(GS_REG_PRIM, kPrimCopy);
            gs.writeRegister(GS_REG_RGBAQ, 0x80808080ull);
            gs.writeRegister(GS_REG_UV, kUv0);
            gs.writeRegister(GS_REG_XYZ2, kXyz0);
            gs.writeRegister(GS_REG_UV, kUv1);
            gs.writeRegister(GS_REG_XYZ2, kXyz1);

            gs.latchHostPresentationFrame();

            std::vector<uint8_t> latchedFrame;
            uint32_t latchedWidth = 0u;
            uint32_t latchedHeight = 0u;
            uint32_t displayFbp = 0u;
            uint32_t sourceFbp = 0u;
            bool usedPreferred = false;
            t.IsTrue(gs.copyLatchedHostPresentationFrame(latchedFrame,
                                                         latchedWidth,
                                                         latchedHeight,
                                                         &displayFbp,
                                                         &sourceFbp,
                                                         &usedPreferred),
                     "host presentation latch should produce a readable frame");
            t.Equals(displayFbp, 150u,
                     "latched host presentation should remember the selected display page");
            t.Equals(sourceFbp, 0u,
                     "latched host presentation should switch to the fullscreen copy source");
            t.IsTrue(usedPreferred,
                     "latched host presentation should record when it used the preferred copy source");
            t.Equals(latchedWidth, 640u,
                     "latched host presentation should preserve display width");
            t.Equals(latchedHeight, 448u,
                     "latched host presentation should preserve display height");
            t.Equals(static_cast<uint32_t>(latchedFrame[0]), 0x44u,
                     "latched host presentation should expose the source frame RGB data");
            t.Equals(static_cast<uint32_t>(latchedFrame[1]), 0x55u,
                     "latched host presentation should preserve the source frame green channel");
            t.Equals(static_cast<uint32_t>(latchedFrame[2]), 0x66u,
                     "latched host presentation should preserve the source frame blue channel");
            t.Equals(static_cast<uint32_t>(latchedFrame[3]), 0xFFu,
                     "latched host presentation should normalize framebuffer alpha for host upload");

            std::memcpy(vram.data() + 0u, &kUpdatedSourcePixel, sizeof(kUpdatedSourcePixel));

            std::vector<uint8_t> staleFrame;
            uint32_t staleWidth = 0u;
            uint32_t staleHeight = 0u;
            t.IsTrue(gs.copyLatchedHostPresentationFrame(staleFrame, staleWidth, staleHeight),
                     "latched host presentation should remain readable without relatching");
            t.Equals(static_cast<uint32_t>(staleFrame[0]), 0x44u,
                     "latched host presentation should stay stable until the next latch");

            gs.latchHostPresentationFrame();

            std::vector<uint8_t> refreshedFrame;
            uint32_t refreshedWidth = 0u;
            uint32_t refreshedHeight = 0u;
            t.IsTrue(gs.copyLatchedHostPresentationFrame(refreshedFrame, refreshedWidth, refreshedHeight),
                     "latched host presentation should refresh after a new latch");
            t.Equals(static_cast<uint32_t>(refreshedFrame[0]), 0x77u,
                     "relatching should pick up the updated source frame contents");
        });

        tc.Run("latched host presentation frame is returned tightly packed for narrower display widths", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GSRegisters regs{};
            regs.pmode = 1ull;
            regs.dispfb1 =
                150ull |
                (1ull << 9) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 15);
            regs.display1 =
                (63ull << 32) |
                (63ull << 44);

            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), &regs);

            constexpr uint32_t kTopLeft = 0xFF332211u;
            constexpr uint32_t kTopRight = 0xFF665544u;
            constexpr uint32_t kBottomLeft = 0xFF998877u;
            constexpr uint32_t kBottomRight = 0xFFCCBBAAu;
            writeReferenceFramePSMCT32Pixel(vram, 150u, 1u, 0u, 0u, kTopLeft);
            writeReferenceFramePSMCT32Pixel(vram, 150u, 1u, 1u, 0u, kTopRight);
            writeReferenceFramePSMCT32Pixel(vram, 150u, 1u, 0u, 1u, kBottomLeft);
            writeReferenceFramePSMCT32Pixel(vram, 150u, 1u, 1u, 1u, kBottomRight);

            gs.latchHostPresentationFrame();

            std::vector<uint8_t> latchedFrame;
            uint32_t latchedWidth = 0u;
            uint32_t latchedHeight = 0u;
            t.IsTrue(gs.copyLatchedHostPresentationFrame(latchedFrame, latchedWidth, latchedHeight),
                     "latched host presentation should be readable for narrow display widths");
            t.Equals(latchedWidth, 64u,
                     "latched host presentation should preserve the decoded display width");
            t.Equals(latchedHeight, 64u,
                     "latched host presentation should preserve the decoded display height");
            t.Equals(static_cast<uint32_t>(latchedFrame.size()), 64u * 64u * 4u,
                     "latched host presentation should return a tightly packed RGBA buffer");

            uint32_t pixel = 0u;
            std::memcpy(&pixel, latchedFrame.data() + 0u, sizeof(pixel));
            t.Equals(pixel, kTopLeft,
                     "latched host presentation should keep the first row intact");
            std::memcpy(&pixel, latchedFrame.data() + 4u, sizeof(pixel));
            t.Equals(pixel, kTopRight,
                     "latched host presentation should pack the first row contiguously");
            std::memcpy(&pixel, latchedFrame.data() + (64u * 4u), sizeof(pixel));
            t.Equals(pixel, kBottomLeft,
                     "latched host presentation should start the second row immediately after the first");
            std::memcpy(&pixel, latchedFrame.data() + (64u * 4u) + 4u, sizeof(pixel));
            t.Equals(pixel, kBottomRight,
                     "latched host presentation should preserve subsequent rows without the internal 640-pixel stride");
        });

        tc.Run("latched host presentation line-doubles a half-height buffer shown with vertical magnification", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GSRegisters regs{};
            regs.pmode = 1ull;
            regs.dispfb1 =
                150ull |
                (10ull << 9) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 15);
            // DH+1 = 448 screen lines with MAGV = 1: the GS reads 224 buffer lines and shows each one twice
            // (field-sized buffers, as Bully's intro uses). The lines that follow the buffer in memory belong to
            // something else (the other draw buffer) and must never reach the screen.
            regs.display1 =
                (639ull << 32) |
                (447ull << 44) |
                (1ull << 27);

            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), &regs);

            constexpr uint32_t kFirstLine = 0xFF332211u;
            constexpr uint32_t kSecondLine = 0xFF665544u;
            constexpr uint32_t kLastLine = 0xFF998877u;
            constexpr uint32_t kBeyondBuffer = 0xFFCCBBAAu;
            writeReferenceFramePSMCT32Pixel(vram, 150u, 10u, 0u, 0u, kFirstLine);
            writeReferenceFramePSMCT32Pixel(vram, 150u, 10u, 0u, 1u, kSecondLine);
            writeReferenceFramePSMCT32Pixel(vram, 150u, 10u, 0u, 223u, kLastLine);
            for (uint32_t x = 0u; x < 640u; x += 64u)
                writeReferenceFramePSMCT32Pixel(vram, 150u, 10u, x, 224u, kBeyondBuffer);

            gs.latchHostPresentationFrame();

            std::vector<uint8_t> frame;
            uint32_t width = 0u;
            uint32_t height = 0u;
            t.IsTrue(gs.copyLatchedHostPresentationFrame(frame, width, height),
                     "a magnified display should still latch a readable frame");
            t.Equals(width, 640u, "magnification must not change the display width");
            t.Equals(height, 448u, "the host frame keeps the screen height of the magnified display");
            if (frame.size() < 640u * 448u * 4u)
            {
                t.IsTrue(false, "the latched frame should hold 640x448 pixels");
                return;
            }

            auto pixelAt = [&frame](uint32_t x, uint32_t y)
            {
                uint32_t pixel = 0u;
                std::memcpy(&pixel, frame.data() + (static_cast<size_t>(y) * 640u + x) * 4u, sizeof(pixel));
                return pixel;
            };
            t.Equals(pixelAt(0u, 0u), kFirstLine, "buffer line 0 fills screen line 0");
            t.Equals(pixelAt(0u, 1u), kFirstLine, "buffer line 0 is repeated on screen line 1");
            t.Equals(pixelAt(0u, 2u), kSecondLine, "buffer line 1 fills screen line 2");
            t.Equals(pixelAt(0u, 3u), kSecondLine, "buffer line 1 is repeated on screen line 3");
            t.Equals(pixelAt(0u, 446u), kLastLine, "buffer line 223 fills screen line 446");
            t.Equals(pixelAt(0u, 447u), kLastLine, "buffer line 223 is repeated on the last screen line");
            uint32_t leaked = 0u;
            for (uint32_t y = 0u; y < 448u; ++y)
                for (uint32_t x = 0u; x < 640u; x += 64u)
                    if (pixelAt(x, y) == kBeyondBuffer)
                        ++leaked;
            t.Equals(leaked, 0u, "memory past the magnified buffer must not be shown");
        });

        tc.Run("latched host presentation line-doubles a field-sized buffer in interlaced frame mode", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GSRegisters regs{};
            regs.pmode = 1ull;
            // INT=1, FFMD=1: libgraph programs DH = 2h - 1 for an h-line buffer (Bully's intro draws 640x224
            // fields into two buffers it flips every vblank), and both fields read the same lines.
            regs.smode2 = 0x3ull;
            regs.dispfb1 =
                150ull |
                (10ull << 9) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 15);
            regs.display1 =
                (639ull << 32) |
                (447ull << 44);

            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), &regs);

            constexpr uint32_t kFirstLine = 0xFF332211u;
            constexpr uint32_t kSecondLine = 0xFF665544u;
            constexpr uint32_t kLastLine = 0xFF998877u;
            constexpr uint32_t kOtherBuffer = 0xFFCCBBAAu;
            writeReferenceFramePSMCT32Pixel(vram, 150u, 10u, 0u, 0u, kFirstLine);
            writeReferenceFramePSMCT32Pixel(vram, 150u, 10u, 0u, 1u, kSecondLine);
            writeReferenceFramePSMCT32Pixel(vram, 150u, 10u, 0u, 223u, kLastLine);
            // The second draw buffer sits right after the first one: it is the other half of the screen height
            // when both are read as a single 448-line frame, which is what duplicated the whole picture.
            for (uint32_t x = 0u; x < 640u; x += 64u)
                writeReferenceFramePSMCT32Pixel(vram, 150u, 10u, x, 224u, kOtherBuffer);

            gs.latchHostPresentationFrame();

            std::vector<uint8_t> frame;
            uint32_t width = 0u;
            uint32_t height = 0u;
            t.IsTrue(gs.copyLatchedHostPresentationFrame(frame, width, height),
                     "an interlaced frame-mode display should still latch a readable frame");
            t.Equals(width, 640u, "frame mode must not change the display width");
            t.Equals(height, 448u, "the host frame keeps the screen height of the interlaced display");
            if (frame.size() < 640u * 448u * 4u)
            {
                t.IsTrue(false, "the latched frame should hold 640x448 pixels");
                return;
            }

            auto pixelAt = [&frame](uint32_t x, uint32_t y)
            {
                uint32_t pixel = 0u;
                std::memcpy(&pixel, frame.data() + (static_cast<size_t>(y) * 640u + x) * 4u, sizeof(pixel));
                return pixel;
            };
            t.Equals(pixelAt(0u, 0u), kFirstLine, "buffer line 0 fills screen line 0");
            t.Equals(pixelAt(0u, 1u), kFirstLine, "buffer line 0 is repeated on screen line 1");
            t.Equals(pixelAt(0u, 2u), kSecondLine, "buffer line 1 fills screen line 2");
            t.Equals(pixelAt(0u, 3u), kSecondLine, "buffer line 1 is repeated on screen line 3");
            t.Equals(pixelAt(0u, 446u), kLastLine, "buffer line 223 fills screen line 446");
            t.Equals(pixelAt(0u, 447u), kLastLine, "buffer line 223 is repeated on the last screen line");
            uint32_t leaked = 0u;
            for (uint32_t y = 0u; y < 448u; ++y)
                for (uint32_t x = 0u; x < 640u; x += 64u)
                    if (pixelAt(x, y) == kOtherBuffer)
                        ++leaked;
            t.Equals(leaked, 0u, "the other draw buffer must not be shown below the first one");
        });

        tc.Run("latched host presentation reads preferred CT32 source with GS swizzle", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GSRegisters regs{};
            regs.pmode = 1ull;
            regs.dispfb1 =
                150ull |
                (10ull << 9) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 15);
            regs.display1 =
                (639ull << 32) |
                (447ull << 44);

            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), &regs);

            constexpr uint32_t kSourceTbp0 = 64u;
            constexpr uint32_t kSourcePixelRow1 = 0x00665544u;
            constexpr uint32_t kDisplayPixelRow1 = 0x00CCBBAAu;
            const uint32_t swizzledSourceOff = GSPSMCT32::addrPSMCT32(kSourceTbp0, 10u, 0u, 1u);
            std::memcpy(vram.data() + swizzledSourceOff, &kSourcePixelRow1, sizeof(kSourcePixelRow1));
            writeReferenceFramePSMCT32Pixel(vram, 150u, 10u, 0u, 1u, kDisplayPixelRow1);

            constexpr uint64_t kFrame2 =
                150ull |
                (10ull << 16) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 24);
            constexpr uint64_t kZbuf2 = (static_cast<uint64_t>(1) << 32);
            constexpr uint64_t kScissor2 =
                (0ull << 0) |
                (639ull << 16) |
                (0ull << 32) |
                (479ull << 48);
            constexpr uint64_t kXYOffset2 =
                (static_cast<uint64_t>(1728u << 4) << 0) |
                (static_cast<uint64_t>(1808u << 4) << 32);
            constexpr uint64_t kAlpha2 = 0x6000000064ull;
            constexpr uint64_t kTest2 = 0x30000ull;
            constexpr uint64_t kTex0_2 =
                (static_cast<uint64_t>(kSourceTbp0) << 0) |
                (10ull << 14) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 20) |
                (10ull << 26) |
                (9ull << 30) |
                (1ull << 34);
            constexpr uint64_t kPrimCopy =
                static_cast<uint64_t>(GS_PRIM_SPRITE) |
                (1ull << 4) |
                (1ull << 6) |
                (1ull << 8) |
                (1ull << 9);
            constexpr uint64_t kXyz0 =
                (static_cast<uint64_t>(1728u << 4) << 0) |
                (static_cast<uint64_t>(1808u << 4) << 16) |
                (256ull << 32);
            constexpr uint64_t kXyz1 =
                (static_cast<uint64_t>(2368u << 4) << 0) |
                (static_cast<uint64_t>(2288u << 4) << 16) |
                (256ull << 32);
            constexpr uint64_t kUv0 =
                (8ull << 0) |
                (8ull << 16);
            constexpr uint64_t kUv1 =
                ((8ull + (640ull * 16ull)) << 0) |
                ((8ull + (480ull * 16ull)) << 16);

            gs.writeRegister(GS_REG_FRAME_2, kFrame2);
            gs.writeRegister(GS_REG_ZBUF_2, kZbuf2);
            gs.writeRegister(GS_REG_SCISSOR_2, kScissor2);
            gs.writeRegister(GS_REG_XYOFFSET_2, kXYOffset2);
            gs.writeRegister(GS_REG_ALPHA_2, kAlpha2);
            gs.writeRegister(GS_REG_TEST_2, kTest2);
            gs.writeRegister(GS_REG_TEX0_2, kTex0_2);
            gs.writeRegister(GS_REG_PRIM, kPrimCopy);
            gs.writeRegister(GS_REG_RGBAQ, 0x80808080ull);
            gs.writeRegister(GS_REG_UV, kUv0);
            gs.writeRegister(GS_REG_XYZ2, kXyz0);
            gs.writeRegister(GS_REG_UV, kUv1);
            gs.writeRegister(GS_REG_XYZ2, kXyz1);

            gs.latchHostPresentationFrame();

            std::vector<uint8_t> latchedFrame;
            uint32_t latchedWidth = 0u;
            uint32_t latchedHeight = 0u;
            uint32_t displayFbp = 0u;
            uint32_t sourceFbp = 0u;
            bool usedPreferred = false;
            t.IsTrue(gs.copyLatchedHostPresentationFrame(latchedFrame,
                                                         latchedWidth,
                                                         latchedHeight,
                                                         &displayFbp,
                                                         &sourceFbp,
                                                         &usedPreferred),
                     "preferred-source presentation should produce a host frame");
            t.IsTrue(usedPreferred,
                     "preferred-source presentation should use the fullscreen copy source");
            t.Equals(displayFbp, 150u,
                     "preferred-source presentation should still target the display page");
            t.Equals(sourceFbp, kSourceTbp0,
                     "preferred-source presentation should report the CT32 source frame");

            const size_t row1Off = 640u * 4u;
            t.Equals(static_cast<uint32_t>(latchedFrame[row1Off + 0u]), 0x44u,
                     "preferred-source presentation should read row 1 red from the swizzled CT32 source");
            t.Equals(static_cast<uint32_t>(latchedFrame[row1Off + 1u]), 0x55u,
                     "preferred-source presentation should read row 1 green from the swizzled CT32 source");
            t.Equals(static_cast<uint32_t>(latchedFrame[row1Off + 2u]), 0x66u,
                     "preferred-source presentation should read row 1 blue from the swizzled CT32 source");
            t.Equals(static_cast<uint32_t>(latchedFrame[row1Off + 3u]), 0xFFu,
                     "preferred-source presentation should normalize row 1 alpha for the host frame");
        });

        tc.Run("latched host presentation reads direct CT32 display frames with GS swizzle", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GSRegisters regs{};
            regs.pmode = 0x0001ull;
            regs.dispfb1 =
                150ull |
                (10ull << 9) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 15);
            regs.display1 =
                (639ull << 32) |
                (447ull << 44);

            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), &regs);

            constexpr uint32_t kRow1Pixel =
                0x44u |
                (0x55u << 8) |
                (0x66u << 16) |
                (0x77u << 24);
            constexpr uint32_t kLinearGarbageRow1 =
                0xAAu |
                (0xBBu << 8) |
                (0xCCu << 16) |
                (0xDDu << 24);
            constexpr size_t kHostRow1Off = 640u * 4u;

            writeReferenceFramePSMCT32Pixel(vram, 150u, 10u, 0u, 1u, kRow1Pixel);
            std::memcpy(vram.data() + (150u * 8192u) + kHostRow1Off, &kLinearGarbageRow1, sizeof(kLinearGarbageRow1));

            gs.latchHostPresentationFrame();

            std::vector<uint8_t> latchedFrame;
            uint32_t latchedWidth = 0u;
            uint32_t latchedHeight = 0u;
            uint32_t displayFbp = 0u;
            bool usedPreferred = false;
            t.IsTrue(gs.copyLatchedHostPresentationFrame(latchedFrame,
                                                         latchedWidth,
                                                         latchedHeight,
                                                         &displayFbp,
                                                         nullptr,
                                                         &usedPreferred),
                     "direct CT32 display presentation should produce a host frame");
            t.Equals(displayFbp, 150u,
                     "direct CT32 presentation should report the active display page");
            t.IsFalse(usedPreferred,
                      "direct CT32 presentation should not claim it used a preferred copy source");
            t.Equals(static_cast<uint32_t>(latchedFrame[kHostRow1Off + 0u]), 0x44u,
                     "direct CT32 presentation should read row 1 red from the GS-swizzled display page");
            t.Equals(static_cast<uint32_t>(latchedFrame[kHostRow1Off + 1u]), 0x55u,
                     "direct CT32 presentation should read row 1 green from the GS-swizzled display page");
            t.Equals(static_cast<uint32_t>(latchedFrame[kHostRow1Off + 2u]), 0x66u,
                     "direct CT32 presentation should read row 1 blue from the GS-swizzled display page");
            t.Equals(static_cast<uint32_t>(latchedFrame[kHostRow1Off + 3u]), 0xFFu,
                     "direct CT32 presentation should normalize row 1 alpha for the host frame");
        });

        tc.Run("latched host presentation merges both enabled PMODE circuits", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GSRegisters regs{};
            regs.pmode = 0x8007ull;
            regs.dispfb1 =
                150ull |
                (10ull << 9) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 15);
            regs.display1 =
                (639ull << 32) |
                (447ull << 44);
            regs.dispfb2 =
                0ull |
                (10ull << 9) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 15);
            regs.display2 = regs.display1;

            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), &regs);

            constexpr uint32_t kCircuit1Pixel =
                200u |
                (0u << 8) |
                (0u << 16) |
                (64u << 24);
            constexpr uint32_t kCircuit2Pixel =
                0u |
                (0u << 8) |
                (200u << 16) |
                (255u << 24);

            writeReferenceFramePSMCT32Pixel(vram, 150u, 10u, 0u, 0u, kCircuit1Pixel);
            std::memcpy(vram.data(), &kCircuit2Pixel, sizeof(kCircuit2Pixel));

            gs.latchHostPresentationFrame();

            std::vector<uint8_t> latchedFrame;
            uint32_t latchedWidth = 0u;
            uint32_t latchedHeight = 0u;
            uint32_t displayFbp = 0u;
            bool usedPreferred = false;
            t.IsTrue(gs.copyLatchedHostPresentationFrame(latchedFrame,
                                                         latchedWidth,
                                                         latchedHeight,
                                                         &displayFbp,
                                                         nullptr,
                                                         &usedPreferred),
                     "dual-circuit PMODE presentation should produce a host frame");
            t.Equals(displayFbp, 150u,
                     "dual-circuit presentation should still report the primary display page");
            t.IsFalse(usedPreferred,
                      "dual-circuit PMODE presentation should not bypass the first circuit with the preferred-copy shortcut");
            t.Equals(latchedWidth, 640u,
                     "dual-circuit presentation should preserve the display width");
            t.Equals(latchedHeight, 448u,
                     "dual-circuit presentation should preserve the display height");
            t.Equals(static_cast<uint32_t>(latchedFrame[0]), 100u,
                     "dual-circuit presentation should blend the first circuit red channel over the second circuit");
            t.Equals(static_cast<uint32_t>(latchedFrame[1]), 0u,
                     "dual-circuit presentation should preserve a zero green channel");
            t.Equals(static_cast<uint32_t>(latchedFrame[2]), 100u,
                     "dual-circuit presentation should blend the second circuit blue channel under the first circuit");
            t.Equals(static_cast<uint32_t>(latchedFrame[3]), 0xFFu,
                     "dual-circuit presentation should normalize the final host alpha");
        });

        tc.Run("latched host presentation normalizes alpha for single-circuit display", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GSRegisters regs{};
            regs.pmode = 0x0001ull;
            regs.dispfb1 =
                150ull |
                (10ull << 9) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 15);
            regs.display1 =
                (639ull << 32) |
                (447ull << 44);

            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), &regs);

            constexpr uint32_t kPixel =
                0x22u |
                (0x44u << 8) |
                (0x66u << 16) |
                (0x01u << 24);
            writeReferenceFramePSMCT32Pixel(vram, 150u, 10u, 0u, 0u, kPixel);

            gs.latchHostPresentationFrame();

            std::vector<uint8_t> latchedFrame;
            uint32_t latchedWidth = 0u;
            uint32_t latchedHeight = 0u;
            t.IsTrue(gs.copyLatchedHostPresentationFrame(latchedFrame, latchedWidth, latchedHeight),
                     "single-circuit presentation should produce a host frame");
            t.Equals(static_cast<uint32_t>(latchedFrame[0]), 0x22u,
                     "single-circuit presentation should preserve the red channel");
            t.Equals(static_cast<uint32_t>(latchedFrame[1]), 0x44u,
                     "single-circuit presentation should preserve the green channel");
            t.Equals(static_cast<uint32_t>(latchedFrame[2]), 0x66u,
                     "single-circuit presentation should preserve the blue channel");
            t.Equals(static_cast<uint32_t>(latchedFrame[3]), 0xFFu,
                     "single-circuit presentation should upload an opaque host alpha");
        });

        tc.Run("latched host presentation preserves 480-line display height", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GSRegisters regs{};
            regs.pmode = 0x0001ull;
            regs.dispfb1 =
                150ull |
                (10ull << 9) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 15);
            regs.display1 =
                (639ull << 32) |
                (479ull << 44);

            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), &regs);

            constexpr uint32_t kLastRowPixel =
                0x12u |
                (0x34u << 8) |
                (0x56u << 16) |
                (0x78u << 24);
            writeReferenceFramePSMCT32Pixel(vram, 150u, 10u, 0u, 479u, kLastRowPixel);

            gs.latchHostPresentationFrame();

            std::vector<uint8_t> latchedFrame;
            uint32_t latchedWidth = 0u;
            uint32_t latchedHeight = 0u;
            t.IsTrue(gs.copyLatchedHostPresentationFrame(latchedFrame, latchedWidth, latchedHeight),
                     "480-line single-circuit presentation should produce a host frame");
            t.Equals(latchedWidth, 640u,
                     "480-line presentation should preserve the display width");
            t.Equals(latchedHeight, 480u,
                     "480-line presentation should preserve the full display height");

            const size_t lastRowOffset = static_cast<size_t>(479u) * 640u * 4u;
            t.Equals(static_cast<uint32_t>(latchedFrame[lastRowOffset + 0u]), 0x12u,
                     "480-line presentation should keep the last row red channel");
            t.Equals(static_cast<uint32_t>(latchedFrame[lastRowOffset + 1u]), 0x34u,
                     "480-line presentation should keep the last row green channel");
            t.Equals(static_cast<uint32_t>(latchedFrame[lastRowOffset + 2u]), 0x56u,
                     "480-line presentation should keep the last row blue channel");
            t.Equals(static_cast<uint32_t>(latchedFrame[lastRowOffset + 3u]), 0xFFu,
                     "single-circuit presentation should normalize the last row alpha");
        });

        tc.Run("latched host presentation shows the whole buffer in interlaced field mode", [](TestCase &t)
        {
            // SMODE2 INT=1 FFMD=0 reads alternate lines of one full-height buffer into each field, and a TV
            // shows both fields, so the host frame must keep every scanline rather than doubling one field.
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GSRegisters regs{};
            regs.pmode = 0x0001ull;
            regs.smode2 = 0x0001ull; // interlaced, field mode
            regs.dispfb1 =
                0ull |
                (10ull << 9) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 15);
            regs.display1 =
                (639ull << 32) |
                (447ull << 44);

            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), &regs);

            constexpr uint32_t kLine0 = 0x000000FFu;
            constexpr uint32_t kLine1 = 0x0000FF00u;
            constexpr uint32_t kLine2 = 0x00FF0000u;
            constexpr uint32_t kLine3 = 0x00FFFF00u;
            writeReferencePSMCT32Pixel(vram, 0u, 10u, 0u, 0u, kLine0);
            writeReferencePSMCT32Pixel(vram, 0u, 10u, 0u, 1u, kLine1);
            writeReferencePSMCT32Pixel(vram, 0u, 10u, 0u, 2u, kLine2);
            writeReferencePSMCT32Pixel(vram, 0u, 10u, 0u, 3u, kLine3);

            gs.latchHostPresentationFrame();

            std::vector<uint8_t> latchedFrame;
            uint32_t latchedWidth = 0u;
            uint32_t latchedHeight = 0u;
            t.IsTrue(gs.copyLatchedHostPresentationFrame(latchedFrame, latchedWidth, latchedHeight),
                     "interlaced field presentation should produce a host frame");
            t.Equals(latchedWidth, 640u,
                     "field presentation should preserve display width");
            t.Equals(latchedHeight, 448u,
                     "field presentation should preserve display height");

            auto pixelAtRow = [&](uint32_t row) -> uint32_t
            {
                const size_t off = static_cast<size_t>(row) * 640u * 4u;
                return static_cast<uint32_t>(latchedFrame[off + 0u]) |
                       (static_cast<uint32_t>(latchedFrame[off + 1u]) << 8) |
                       (static_cast<uint32_t>(latchedFrame[off + 2u]) << 16);
            };

            t.Equals(pixelAtRow(0u), kLine0, "row 0 should come from buffer line 0");
            t.Equals(pixelAtRow(1u), kLine1, "row 1 should come from buffer line 1, not a copy of line 0");
            t.Equals(pixelAtRow(2u), kLine2, "row 2 should come from buffer line 2");
            t.Equals(pixelAtRow(3u), kLine3, "row 3 should come from buffer line 3");
        });

        tc.Run("GIF PACKED A+D writes DISPFB1 and DISPLAY1 privileged registers", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GSRegisters regs{};
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), &regs);

            std::vector<uint8_t> packet;
            appendU64(packet, makeGifTag(2u, GIF_FMT_PACKED, 1u, true));
            appendU64(packet, 0x0Eull); // REGS[0] = A+D

            const uint64_t dispfb1 = 0x0123456789ABCDEFull;
            const uint64_t display1 = 0x1111222233334444ull;
            appendU64(packet, dispfb1);
            appendU64(packet, 0x59ull); // DISPFB1
            appendU64(packet, display1);
            appendU64(packet, 0x5Aull); // DISPLAY1

            gs.processGIFPacket(packet.data(), static_cast<uint32_t>(packet.size()));

            t.Equals(regs.dispfb1, dispfb1, "A+D should write GS DISPFB1");
            t.Equals(regs.display1, display1, "A+D should write GS DISPLAY1");
        });

        tc.Run("GIF PACKED A+D writes DISPFB2 and DISPLAY2 privileged registers", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GSRegisters regs{};
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), &regs);

            std::vector<uint8_t> packet;
            appendU64(packet, makeGifTag(2u, GIF_FMT_PACKED, 1u, true));
            appendU64(packet, 0x0Eull); // REGS[0] = A+D

            const uint64_t dispfb2 = 0x2222333344445555ull;
            const uint64_t display2 = 0x6666777788889999ull;
            appendU64(packet, dispfb2);
            appendU64(packet, 0x5Bull); // DISPFB2
            appendU64(packet, display2);
            appendU64(packet, 0x5Cull); // DISPLAY2

            gs.processGIFPacket(packet.data(), static_cast<uint32_t>(packet.size()));

            t.Equals(regs.dispfb2, dispfb2, "A+D should write GS DISPFB2");
            t.Equals(regs.display2, display2, "A+D should write GS DISPLAY2");
        });

        tc.Run("reserved PSM 0x3F uses null VRAM handlers", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0xA5u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            t.Equals(gs.ReadVram(0x3Fu, 0u, 1u, 0u, 0u), 0u,
                     "reserved PSM reads should use the null handler");

            gs.WriteVram(0x3Fu, 0u, 1u, 0u, 0u, 0x0005180Bu);
            t.Equals(static_cast<uint32_t>(vram[0]), 0xA5u,
                     "reserved PSM writes should leave VRAM unchanged");
        });

        tc.Run("PSMT4 address mapping matches GS manual layout", [](TestCase &t)
        {
            constexpr uint32_t kBaseBlock = 0u;
            constexpr uint32_t kWidth = 2u; // One 128x128 PSMT4 page.

            t.Equals(GSPSMT4::addrPSMT4(kBaseBlock, kWidth, 0u, 0u), 0u,
                     "PSMT4 origin should map to nibble offset 0");
            t.Equals(GSPSMT4::addrPSMT4(kBaseBlock, kWidth, 1u, 0u), 8u,
                     "PSMT4 x=1 should advance to the next packed nibble group");
            t.Equals(GSPSMT4::addrPSMT4(kBaseBlock, kWidth, 0u, 1u), 16u,
                     "PSMT4 second source row should follow the manual's row packing");
            t.Equals(GSPSMT4::addrPSMT4(kBaseBlock, kWidth, 0u, 2u), 65u,
                     "PSMT4 third source row should include the manual's odd-row permutation");
            t.Equals(GSPSMT4::addrPSMT4(kBaseBlock, kWidth, 0u, 3u), 81u,
                     "PSMT4 fourth source row should stay in the first block's manual column layout");
            t.Equals(GSPSMT4::addrPSMT4(kBaseBlock, kWidth, 31u, 15u), 511u,
                     "PSMT4 final texel in the first 32x16 block should land at the end of the block");
            t.Equals(GSPSMT4::addrPSMT4(kBaseBlock, kWidth, 32u, 0u), 1024u,
                     "PSMT4 x=32 should advance to the next swizzled block in the page");
            t.Equals(GSPSMT4::addrPSMT4(kBaseBlock, kWidth, 32u, 16u), 1536u,
                     "PSMT4 x=32,y=16 should follow the manual's second block-row permutation");
            t.Equals(GSPSMT4::addrPSMT4(kBaseBlock, kWidth, 64u, 0u), 4096u,
                     "PSMT4 x=64 should advance to the third swizzled block column in the page");
            t.Equals(GSPSMT4::addrPSMT4(kBaseBlock, kWidth, 96u, 112u), 15872u,
                     "PSMT4 bottom-right block origin should match the manual's page permutation");
            t.Equals(GSPSMT4::addrPSMT4(kBaseBlock, kWidth, 127u, 127u), 16383u,
                     "PSMT4 final texel in a 128x128 page should land at the end of the page");
            t.Equals(GSPSMT4::addrPSMT4(kBaseBlock, kWidth, 128u, 0u), 16384u,
                     "PSMT4 x=128 should advance to the next page of nibble addresses");
        });

        tc.Run("PSMT4 large atlases keep manual page layout across 512x512 textures", [](TestCase &t)
        {
            constexpr uint32_t kBaseBlock = 64u;
            constexpr uint32_t kWidth = 8u; // 512 pixel-wide T4 atlas, like Veronica font pages.
            constexpr uint32_t kCoords[][2] = {
                {0u, 0u},
                {31u, 15u},
                {32u, 0u},
                {95u, 31u},
                {127u, 127u},
                {128u, 0u},
                {255u, 127u},
                {256u, 0u},
                {383u, 127u},
                {384u, 128u},
                {511u, 511u},
            };

            for (const auto &coord : kCoords)
            {
                const uint32_t x = coord[0];
                const uint32_t y = coord[1];
                t.Equals(GSPSMT4::addrPSMT4(kBaseBlock, kWidth, x, y),
                         referenceAddrPSMT4(kBaseBlock, kWidth, x, y),
                         "PSMT4 512x512 atlas mapping should match the GS manual for every sampled page boundary");
            }
        });

        tc.Run("GS T4 triangle sampling reads manual-layout texels from a 512x512 atlas", [](TestCase &t)
        {
            constexpr uint32_t kTexTbp = 64u;
            constexpr uint32_t kClutCbp = 128u;
            constexpr uint64_t kFrame =
                (0ull << 0) |
                (1ull << 16) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 24);
            constexpr uint64_t kZbuf = (1ull << 32);
            constexpr uint64_t kScissor =
                (0ull << 0) |
                (4ull << 16) |
                (0ull << 32) |
                (4ull << 48);
            constexpr uint64_t kTex0 =
                (static_cast<uint64_t>(kTexTbp) << 0) |
                (8ull << 14) |
                (static_cast<uint64_t>(GS_PSM_T4) << 20) |
                (9ull << 26) |
                (9ull << 30) |
                (1ull << 34) |
                (1ull << 35) |
                (static_cast<uint64_t>(kClutCbp) << 37) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 51) |
                (1ull << 55) |
                (1ull << 61);
            constexpr uint64_t kPrim =
                static_cast<uint64_t>(GS_PRIM_TRIANGLE) |
                (1ull << 4);
            constexpr uint64_t kRgbaq = 0x3F80000080808080ull;

            auto packFloat = [](float value) -> uint32_t
            {
                uint32_t bits = 0u;
                std::memcpy(&bits, &value, sizeof(bits));
                return bits;
            };

            auto packSt = [&](float s, float tVal) -> uint64_t
            {
                return static_cast<uint64_t>(packFloat(s)) |
                       (static_cast<uint64_t>(packFloat(tVal)) << 32);
            };

            const struct SampleCase
            {
                uint32_t x;
                uint32_t y;
                uint8_t index;
                uint32_t color;
            } cases[] = {
                {5u, 5u, 1u, 0xFF0000FFu},
                {129u, 5u, 2u, 0xFF00FF00u},
                {257u, 5u, 3u, 0xFFFF0000u},
                {385u, 129u, 4u, 0xFFFFFFFFu},
            };

            for (const auto &sample : cases)
            {
                std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
                GS gs;
                gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

                writeReferencePSMT4Texel(vram, kTexTbp, 8u, sample.x, sample.y, sample.index);
                const uint32_t clutOff = referenceAddrPSMCT32(kClutCbp, 1u, sample.index, 0u);
                std::memcpy(vram.data() + clutOff, &sample.color, sizeof(sample.color));

                gs.writeRegister(GS_REG_FRAME_1, kFrame);
                gs.writeRegister(GS_REG_ZBUF_1, kZbuf);
                gs.writeRegister(GS_REG_SCISSOR_1, kScissor);
                gs.writeRegister(GS_REG_XYOFFSET_1, 0ull);
                gs.writeRegister(GS_REG_TEST_1, 0x30000ull);
                gs.writeRegister(GS_REG_ALPHA_1, 0ull);
                gs.writeRegister(GS_REG_TEX0_1, kTex0);
                gs.writeRegister(GS_REG_TEX1_1, 0ull);
                gs.writeRegister(GS_REG_PRIM, kPrim);
                gs.writeRegister(GS_REG_RGBAQ, kRgbaq);

                const float s = (static_cast<float>(sample.x) + 0.25f) / 512.0f;
                const float tVal = (static_cast<float>(sample.y) + 0.25f) / 512.0f;
                gs.writeRegister(GS_REG_ST, packSt(s, tVal));
                gs.writeRegister(GS_REG_XYZ2, 0ull);
                gs.writeRegister(GS_REG_ST, packSt(s, tVal));
                gs.writeRegister(GS_REG_XYZ2, (64ull << 0) | (0ull << 16));
                gs.writeRegister(GS_REG_ST, packSt(s, tVal));
                gs.writeRegister(GS_REG_XYZ2, (0ull << 0) | (64ull << 16));
                gs.writeRegister(GS_REG_FINISH, 0ull); // drawing may be batched until the GS is synchronized

                const uint32_t pixel = readReferencePSMCT32Pixel(vram, 0u, 1u, 1u, 1u);
                t.Equals(pixel, sample.color,
                         "T4 triangle sampling should fetch the manual-layout atlas texel from the correct 128x128 page");
            }
        });

        tc.Run("PSMT8 address mapping matches Veronica Conv8to32 layout", [](TestCase &t)
        {
            constexpr uint32_t kBaseBlock = 0u;
            constexpr uint32_t kWidth = 2u; // One 128x64 PSMT8 page.

            t.Equals(GSPSMT8::addrPSMT8(kBaseBlock, kWidth, 0u, 0u), 0u,
                     "PSMT8 origin should map to byte offset 0");
            t.Equals(GSPSMT8::addrPSMT8(kBaseBlock, kWidth, 1u, 0u), 4u,
                     "PSMT8 x=1 should follow Veronica's Conv8to32 byte interleave");
            t.Equals(GSPSMT8::addrPSMT8(kBaseBlock, kWidth, 0u, 1u), 8u,
                     "PSMT8 second source row should land on the next Conv8to32 row stride");
            t.Equals(GSPSMT8::addrPSMT8(kBaseBlock, kWidth, 0u, 2u), 33u,
                     "PSMT8 third source row should preserve Veronica's odd-row shuffle");
            t.Equals(GSPSMT8::addrPSMT8(kBaseBlock, kWidth, 0u, 3u), 41u,
                     "PSMT8 fourth source row should preserve Veronica's alternating block rows");
            t.Equals(GSPSMT8::addrPSMT8(kBaseBlock, kWidth, 15u, 15u), 255u,
                     "PSMT8 final texel in the first 16x16 block should end at byte 255");
            t.Equals(GSPSMT8::addrPSMT8(kBaseBlock, kWidth, 16u, 0u), 256u,
                     "PSMT8 x=16 should advance to the next 16x16 block");
            t.Equals(GSPSMT8::addrPSMT8(kBaseBlock, kWidth, 16u, 16u), 768u,
                     "PSMT8 x=16,y=16 should include both block-column and block-row offsets");
            t.Equals(GSPSMT8::addrPSMT8(kBaseBlock, kWidth, 32u, 0u), 1024u,
                     "PSMT8 x=32 should advance to the third block column in the page");
            t.Equals(GSPSMT8::addrPSMT8(kBaseBlock, kWidth, 64u, 0u), 4096u,
                     "PSMT8 x=64 should advance to the second page half");
            t.Equals(GSPSMT8::addrPSMT8(kBaseBlock, kWidth, 96u, 48u), 7680u,
                     "PSMT8 lower-right interior block should follow Veronica's page permutation");
            t.Equals(GSPSMT8::addrPSMT8(kBaseBlock, kWidth, 127u, 63u), 8191u,
                     "PSMT8 final texel in a 128x64 page should land at the final byte");
        });

        tc.Run("GIF REGLIST with odd register count consumes 128-bit padding before next tag", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            const uint64_t bitblt =
                (static_cast<uint64_t>(0u) << 0) |
                (static_cast<uint64_t>(1u) << 16) |
                (static_cast<uint64_t>(0u) << 24) |
                (static_cast<uint64_t>(0u) << 32) |
                (static_cast<uint64_t>(1u) << 48) |
                (static_cast<uint64_t>(0u) << 56);
            gs.writeRegister(GS_REG_BITBLTBUF, bitblt);
            gs.writeRegister(GS_REG_TRXPOS, 0ull);
            gs.writeRegister(GS_REG_TRXREG, (4ull << 0) | (1ull << 32));
            gs.writeRegister(GS_REG_TRXDIR, 0ull);

            std::vector<uint8_t> packet;
            appendU64(packet, makeGifTag(1u, GIF_FMT_REGLIST, 1u, false));
            appendU64(packet, 0x0ull); // REGS[0] = PRIM
            appendU64(packet, 0x0000000000000006ull); // PRIM write
            appendU64(packet, 0xDEADBEEFCAFEBABEull); // required REGLIST pad qword

            appendU64(packet, makeGifTag(1u, GIF_FMT_IMAGE, 0u, true));
            appendU64(packet, 0ull);
            const uint8_t payload[16] = {
                0x31u, 0x32u, 0x33u, 0x34u,
                0x35u, 0x36u, 0x37u, 0x38u,
                0x39u, 0x3Au, 0x3Bu, 0x3Cu,
                0x3Du, 0x3Eu, 0x3Fu, 0x40u,
            };
            packet.insert(packet.end(), payload, payload + sizeof(payload));

            gs.processGIFPacket(packet.data(), static_cast<uint32_t>(packet.size()));

            bool imageOk = true;
            for (uint32_t x = 0; x < 4u && imageOk; ++x)
            {
                const uint32_t off = referenceAddrPSMCT32(0u, 1u, x, 0u);
                for (uint32_t c = 0; c < 4u; ++c)
                {
                    if (vram[off + c] != payload[x * 4u + c])
                    {
                        imageOk = false;
                        break;
                    }
                }
            }
            t.IsTrue(imageOk, "odd REGLIST payload should not corrupt alignment of the following IMAGE tag");
        });

        tc.Run("GIF REGLIST NREG=0 is treated as sixteen descriptors", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            const uint64_t bitblt =
                (static_cast<uint64_t>(0u) << 0) |
                (static_cast<uint64_t>(1u) << 16) |
                (static_cast<uint64_t>(0u) << 24) |
                (static_cast<uint64_t>(0u) << 32) |
                (static_cast<uint64_t>(1u) << 48) |
                (static_cast<uint64_t>(0u) << 56);
            gs.writeRegister(GS_REG_BITBLTBUF, bitblt);
            gs.writeRegister(GS_REG_TRXPOS, 0ull);
            gs.writeRegister(GS_REG_TRXREG, (4ull << 0) | (1ull << 32));
            gs.writeRegister(GS_REG_TRXDIR, 0ull);

            std::vector<uint8_t> packet;
            appendU64(packet, makeGifTag(1u, GIF_FMT_REGLIST, 0u, false)); // NREG=0 -> 16 regs
            appendU64(packet, 0ull); // 16x PRIM descriptors
            for (uint32_t i = 0; i < 16u; ++i)
            {
                appendU64(packet, static_cast<uint64_t>(i));
            }

            appendU64(packet, makeGifTag(1u, GIF_FMT_IMAGE, 0u, true));
            appendU64(packet, 0ull);
            const uint8_t payload[16] = {
                0x51u, 0x52u, 0x53u, 0x54u,
                0x55u, 0x56u, 0x57u, 0x58u,
                0x59u, 0x5Au, 0x5Bu, 0x5Cu,
                0x5Du, 0x5Eu, 0x5Fu, 0x60u,
            };
            packet.insert(packet.end(), payload, payload + sizeof(payload));

            gs.processGIFPacket(packet.data(), static_cast<uint32_t>(packet.size()));

            bool imageOk = true;
            for (uint32_t x = 0; x < 4u && imageOk; ++x)
            {
                const uint32_t off = referenceAddrPSMCT32(0u, 1u, x, 0u);
                for (uint32_t c = 0; c < 4u; ++c)
                {
                    if (vram[off + c] != payload[x * 4u + c])
                    {
                        imageOk = false;
                        break;
                    }
                }
            }
            t.IsTrue(imageOk, "NREG=0 REGLIST should consume 16 data words and keep following tag aligned");
        });

        tc.Run("GS SIGNAL and FINISH set CSR bits that clear by CSR write-one acknowledge", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");

            GS gs;
            gs.init(mem.getGSVRAM(), static_cast<uint32_t>(PS2_GS_VRAM_SIZE), &mem.gs());

            const uint64_t signalValue = (0xFFFFFFFFull << 32) | 0x11223344ull;
            gs.writeRegister(GS_REG_SIGNAL, signalValue);
            gs.writeRegister(GS_REG_FINISH, 0u);

            t.IsTrue((mem.gs().csr & 0x1ull) != 0ull, "SIGNAL should raise CSR.SIGNAL");
            t.IsTrue((mem.gs().csr & 0x2ull) != 0ull, "FINISH should raise CSR.FINISH");
            t.Equals(static_cast<uint32_t>(mem.gs().siglblid & 0xFFFFFFFFull), 0x11223344u, "SIGNAL should update SIGLBLID low dword");

            mem.write64(0x12001000u, 0x1ull);
            t.IsTrue((mem.gs().csr & 0x1ull) == 0ull, "writing CSR bit0 should acknowledge SIGNAL");
            t.IsTrue((mem.gs().csr & 0x2ull) != 0ull, "acknowledging SIGNAL should not clear FINISH");

            mem.write32(0x12001000u, 0x2u);
            t.IsTrue((mem.gs().csr & 0x2ull) == 0ull, "writing CSR bit1 should acknowledge FINISH");
        });

        tc.Run("GIF IMAGE packet writes host-to-local data into GS VRAM", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            // Setup for host->local transfer to DBP=0, DBW=1, PSMCT32, rect 2x2.
            const uint64_t bitblt =
                (static_cast<uint64_t>(0u) << 0) |      // SBP
                (static_cast<uint64_t>(1u) << 16) |     // SBW
                (static_cast<uint64_t>(0u) << 24) |     // SPSM
                (static_cast<uint64_t>(0u) << 32) |     // DBP
                (static_cast<uint64_t>(1u) << 48) |     // DBW
                (static_cast<uint64_t>(0u) << 56);      // DPSM (CT32)
            gs.writeRegister(GS_REG_BITBLTBUF, bitblt);
            gs.writeRegister(GS_REG_TRXPOS, 0ull);
            gs.writeRegister(GS_REG_TRXREG, (2ull << 0) | (2ull << 32));
            gs.writeRegister(GS_REG_TRXDIR, 0ull);

            std::vector<uint8_t> packet;
            appendU64(packet, makeGifTag(1u, GIF_FMT_IMAGE, 0u, true));
            appendU64(packet, 0ull);

            const uint8_t payload[16] = {
                0x10u, 0x11u, 0x12u, 0x13u,
                0x20u, 0x21u, 0x22u, 0x23u,
                0x30u, 0x31u, 0x32u, 0x33u,
                0x40u, 0x41u, 0x42u, 0x43u,
            };
            packet.insert(packet.end(), payload, payload + sizeof(payload));

            gs.processGIFPacket(packet.data(), static_cast<uint32_t>(packet.size()));

            bool same = true;
            for (uint32_t y = 0; y < 2u && same; ++y)
            {
                for (uint32_t x = 0; x < 2u; ++x)
                {
                    const uint32_t pixelIndex = y * 2u + x;
                    const uint32_t off = referenceAddrPSMCT32(0u, 1u, x, y);
                    for (uint32_t c = 0; c < 4u; ++c)
                    {
                        if (vram[off + c] != payload[pixelIndex * 4u + c])
                        {
                            same = false;
                            break;
                        }
                    }
                    if (!same)
                        break;
                }
            }
            t.IsTrue(same, "GIF IMAGE transfer should write payload bytes into GS VRAM");
        });

        tc.Run("GIF FLG=3 (IMAGE2) packet writes host-to-local data like IMAGE", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            // Setup for host->local transfer to DBP=0, DBW=1, PSMCT32, rect 2x2.
            const uint64_t bitblt =
                (static_cast<uint64_t>(0u) << 0) |      // SBP
                (static_cast<uint64_t>(1u) << 16) |     // SBW
                (static_cast<uint64_t>(0u) << 24) |     // SPSM
                (static_cast<uint64_t>(0u) << 32) |     // DBP
                (static_cast<uint64_t>(1u) << 48) |     // DBW
                (static_cast<uint64_t>(0u) << 56);      // DPSM (CT32)
            gs.writeRegister(GS_REG_BITBLTBUF, bitblt);
            gs.writeRegister(GS_REG_TRXPOS, 0ull);
            gs.writeRegister(GS_REG_TRXREG, (2ull << 0) | (2ull << 32));
            gs.writeRegister(GS_REG_TRXDIR, 0ull);

            std::vector<uint8_t> packet;
            appendU64(packet, makeGifTag(1u, GIF_FMT_DISABLED, 0u, true));
            appendU64(packet, 0ull);

            const uint8_t payload[16] = {
                0x10u, 0x11u, 0x12u, 0x13u,
                0x20u, 0x21u, 0x22u, 0x23u,
                0x30u, 0x31u, 0x32u, 0x33u,
                0x40u, 0x41u, 0x42u, 0x43u,
            };
            packet.insert(packet.end(), payload, payload + sizeof(payload));

            gs.processGIFPacket(packet.data(), static_cast<uint32_t>(packet.size()));

            bool same = true;
            for (uint32_t y = 0; y < 2u && same; ++y)
            {
                for (uint32_t x = 0; x < 2u; ++x)
                {
                    const uint32_t pixelIndex = y * 2u + x;
                    const uint32_t off = referenceAddrPSMCT32(0u, 1u, x, y);
                    for (uint32_t c = 0; c < 4u; ++c)
                    {
                        if (vram[off + c] != payload[pixelIndex * 4u + c])
                        {
                            same = false;
                            break;
                        }
                    }
                    if (!same)
                        break;
                }
            }
            t.IsTrue(same, "GIF FLG=3 transfer should write payload bytes into GS VRAM like IMAGE");
        });

        tc.Run("GIF load-image packet uses native upload fast path", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            const uint64_t bitblt =
                (static_cast<uint64_t>(0u) << 0) |
                (static_cast<uint64_t>(1u) << 16) |
                (static_cast<uint64_t>(0u) << 24) |
                (static_cast<uint64_t>(0u) << 32) |
                (static_cast<uint64_t>(1u) << 48) |
                (static_cast<uint64_t>(0u) << 56);
            const uint64_t trxpos = 0ull;
            const uint64_t trxreg = (2ull << 0) | (2ull << 32);
            const uint64_t trxdir = 0ull;

            const uint8_t payload[16] = {
                0x10u, 0x11u, 0x12u, 0x13u,
                0x20u, 0x21u, 0x22u, 0x23u,
                0x30u, 0x31u, 0x32u, 0x33u,
                0x40u, 0x41u, 0x42u, 0x43u,
            };

            std::vector<uint8_t> packet;
            appendU64(packet, makeGifTag(4u, GIF_FMT_PACKED, 1u, false));
            appendU64(packet, 0x0Eull);
            appendGifAd(packet, bitblt, GS_REG_BITBLTBUF);
            appendGifAd(packet, trxpos, GS_REG_TRXPOS);
            appendGifAd(packet, trxreg, GS_REG_TRXREG);
            appendGifAd(packet, trxdir, GS_REG_TRXDIR);
            appendU64(packet, makeGifTag(1u, GIF_FMT_IMAGE, 0u, true));
            appendU64(packet, 0ull);
            packet.insert(packet.end(), payload, payload + sizeof(payload));

            gs.processGIFPacket(packet.data(), static_cast<uint32_t>(packet.size()));

            t.Equals(gs.nativeImageUploadCount(), 1ull, "load-image packet should use the native image upload fast path");

            bool same = true;
            for (uint32_t y = 0; y < 2u && same; ++y)
            {
                for (uint32_t x = 0; x < 2u; ++x)
                {
                    const uint32_t pixelIndex = y * 2u + x;
                    const uint32_t off = referenceAddrPSMCT32(0u, 1u, x, y);
                    for (uint32_t c = 0; c < 4u; ++c)
                    {
                        if (vram[off + c] != payload[pixelIndex * 4u + c])
                        {
                            same = false;
                            break;
                        }
                    }
                    if (!same)
                        break;
                }
            }
            t.IsTrue(same, "native load-image upload should preserve pixel payload");
        });

        tc.Run("GS local-to-host transfer supports partial incremental reads", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            for (uint32_t x = 0; x < 4u; ++x)
            {
                const uint32_t off = referenceAddrPSMCT32(0u, 1u, x, 0u);
                for (uint32_t c = 0; c < 4u; ++c)
                {
                    vram[off + c] = static_cast<uint8_t>(0xA0u + x * 4u + c);
                }
            }

            const uint64_t bitblt =
                (static_cast<uint64_t>(0u) << 0) |      // SBP
                (static_cast<uint64_t>(1u) << 16) |     // SBW
                (static_cast<uint64_t>(0u) << 24) |     // SPSM (CT32)
                (static_cast<uint64_t>(0u) << 32) |
                (static_cast<uint64_t>(1u) << 48) |
                (static_cast<uint64_t>(0u) << 56);
            gs.writeRegister(GS_REG_BITBLTBUF, bitblt);
            gs.writeRegister(GS_REG_TRXPOS, 0ull);
            gs.writeRegister(GS_REG_TRXREG, (4ull << 0) | (1ull << 32)); // 4 pixels, 1 row -> 16 bytes
            gs.writeRegister(GS_REG_TRXDIR, 1ull);

            uint8_t bufA[8] = {};
            uint8_t bufB[16] = {};

            const uint32_t nA = gs.consumeLocalToHostBytes(bufA, 6u);
            const uint32_t nB = gs.consumeLocalToHostBytes(bufB, 16u);
            const uint32_t nC = gs.consumeLocalToHostBytes(bufB, 4u);

            t.Equals(nA, 6u, "first partial read should consume requested bytes");
            t.Equals(nB, 10u, "second read should consume the remaining bytes");
            t.Equals(nC, 0u, "buffer should be empty after all bytes are consumed");

            bool bytesOk = true;
            for (uint32_t i = 0; i < 6u; ++i)
            {
                if (bufA[i] != static_cast<uint8_t>(0xA0u + i))
                    bytesOk = false;
            }
            for (uint32_t i = 0; i < 10u; ++i)
            {
                if (bufB[i] != static_cast<uint8_t>(0xA6u + i))
                    bytesOk = false;
            }
            t.IsTrue(bytesOk, "partial reads should return local->host data in-order");
        });

        tc.Run("GS CT24 host-local-host transfer preserves 24-bit RGB payload", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            const uint64_t bitblt =
                (static_cast<uint64_t>(0u) << 0) |      // SBP
                (static_cast<uint64_t>(1u) << 16) |     // SBW
                (static_cast<uint64_t>(1u) << 24) |     // SPSM CT24
                (static_cast<uint64_t>(0u) << 32) |     // DBP
                (static_cast<uint64_t>(1u) << 48) |     // DBW
                (static_cast<uint64_t>(1u) << 56);      // DPSM CT24
            gs.writeRegister(GS_REG_BITBLTBUF, bitblt);
            gs.writeRegister(GS_REG_TRXPOS, 0ull);
            gs.writeRegister(GS_REG_TRXREG, (2ull << 0) | (1ull << 32)); // 2 pixels
            gs.writeRegister(GS_REG_TRXDIR, 0ull);

            std::vector<uint8_t> packet;
            appendU64(packet, makeGifTag(1u, GIF_FMT_IMAGE, 0u, true));
            appendU64(packet, 0ull);
            const uint8_t rgbData[16] = {
                0x11u, 0x22u, 0x33u,
                0x44u, 0x55u, 0x66u,
                0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u
            };
            packet.insert(packet.end(), rgbData, rgbData + sizeof(rgbData));
            gs.processGIFPacket(packet.data(), static_cast<uint32_t>(packet.size()));

            // Read back from local to host in CT24.
            gs.writeRegister(GS_REG_TRXDIR, 1ull);
            uint8_t out[16] = {};
            const uint32_t outBytes = gs.consumeLocalToHostBytes(out, sizeof(out));

            t.Equals(outBytes, 6u, "CT24 local->host read should output 3 bytes per pixel");
            t.Equals(out[0], static_cast<uint8_t>(0x11u), "pixel0 R should roundtrip");
            t.Equals(out[1], static_cast<uint8_t>(0x22u), "pixel0 G should roundtrip");
            t.Equals(out[2], static_cast<uint8_t>(0x33u), "pixel0 B should roundtrip");
            t.Equals(out[3], static_cast<uint8_t>(0x44u), "pixel1 R should roundtrip");
            t.Equals(out[4], static_cast<uint8_t>(0x55u), "pixel1 G should roundtrip");
            t.Equals(out[5], static_cast<uint8_t>(0x66u), "pixel1 B should roundtrip");
        });

        tc.Run("GS CT24 upload keeps pixels that straddle IMAGE packets", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            const uint64_t bitblt =
                (static_cast<uint64_t>(1u) << 16) |     // SBW
                (static_cast<uint64_t>(GS_PSM_CT24) << 24) |
                (static_cast<uint64_t>(1u) << 48) |     // DBW
                (static_cast<uint64_t>(GS_PSM_CT24) << 56);
            gs.writeRegister(GS_REG_BITBLTBUF, bitblt);
            gs.writeRegister(GS_REG_TRXPOS, 0ull);
            gs.writeRegister(GS_REG_TRXREG, (16ull << 0) | (1ull << 32)); // 16 pixels = 48 bytes = 3 qwords
            gs.writeRegister(GS_REG_TRXDIR, 0ull);

            uint8_t rgb[48];
            for (uint32_t i = 0; i < sizeof(rgb); ++i)
                rgb[i] = static_cast<uint8_t>(0x10u + i);

            // One qword per IMAGE packet: 16 bytes is 5 pixels plus one byte of the sixth.
            for (uint32_t qw = 0; qw < 3u; ++qw)
            {
                std::vector<uint8_t> packet;
                appendU64(packet, makeGifTag(1u, GIF_FMT_IMAGE, 0u, true));
                appendU64(packet, 0ull);
                packet.insert(packet.end(), rgb + qw * 16u, rgb + qw * 16u + 16u);
                gs.processGIFPacket(packet.data(), static_cast<uint32_t>(packet.size()));
            }

            gs.writeRegister(GS_REG_TRXDIR, 1ull);
            uint8_t out[48] = {};
            const uint32_t outBytes = gs.consumeLocalToHostBytes(out, sizeof(out));
            t.Equals(outBytes, 48u, "16 CT24 pixels should read back as 48 bytes");
            t.IsTrue(std::memcmp(out, rgb, sizeof(rgb)) == 0,
                     "CT24 pixels split across IMAGE packets should land intact and in order");
        });

        tc.Run("GS CT24 upload through HWREG assembles pixels across 8-byte writes", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            const uint64_t bitblt =
                (static_cast<uint64_t>(1u) << 16) |
                (static_cast<uint64_t>(GS_PSM_CT24) << 24) |
                (static_cast<uint64_t>(1u) << 48) |
                (static_cast<uint64_t>(GS_PSM_CT24) << 56);
            gs.writeRegister(GS_REG_BITBLTBUF, bitblt);
            gs.writeRegister(GS_REG_TRXPOS, 0ull);
            gs.writeRegister(GS_REG_TRXREG, (8ull << 0) | (1ull << 32)); // 8 pixels = 24 bytes = 3 HWREG writes
            gs.writeRegister(GS_REG_TRXDIR, 0ull);

            uint8_t rgb[24];
            for (uint32_t i = 0; i < sizeof(rgb); ++i)
                rgb[i] = static_cast<uint8_t>(0xA0u + i);
            for (uint32_t i = 0; i < 3u; ++i)
            {
                uint64_t value = 0;
                std::memcpy(&value, rgb + i * 8u, sizeof(value));
                gs.writeRegister(GS_REG_HWREG, value);
            }

            gs.writeRegister(GS_REG_TRXDIR, 1ull);
            uint8_t out[24] = {};
            const uint32_t outBytes = gs.consumeLocalToHostBytes(out, sizeof(out));
            t.Equals(outBytes, 24u, "8 CT24 pixels should read back as 24 bytes");
            t.IsTrue(std::memcmp(out, rgb, sizeof(rgb)) == 0,
                     "CT24 pixels split across HWREG writes should land intact and in order");
        });

        tc.Run("GS PSMT4 host-local-host keeps nibble packing stable", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            const uint64_t bitblt =
                (static_cast<uint64_t>(0u) << 0) |      // SBP
                (static_cast<uint64_t>(1u) << 16) |     // SBW
                (static_cast<uint64_t>(20u) << 24) |    // SPSM PSMT4
                (static_cast<uint64_t>(0u) << 32) |     // DBP
                (static_cast<uint64_t>(1u) << 48) |     // DBW
                (static_cast<uint64_t>(20u) << 56);     // DPSM PSMT4
            gs.writeRegister(GS_REG_BITBLTBUF, bitblt);
            gs.writeRegister(GS_REG_TRXPOS, 0ull);
            gs.writeRegister(GS_REG_TRXREG, (4ull << 0) | (1ull << 32)); // 4 texels => 2 bytes
            gs.writeRegister(GS_REG_TRXDIR, 0ull);

            std::vector<uint8_t> packet;
            appendU64(packet, makeGifTag(1u, GIF_FMT_IMAGE, 0u, true));
            appendU64(packet, 0ull);
            const uint8_t nibbleData[16] = {0x21u, 0x43u};
            packet.insert(packet.end(), nibbleData, nibbleData + sizeof(nibbleData));
            gs.processGIFPacket(packet.data(), static_cast<uint32_t>(packet.size()));

            gs.writeRegister(GS_REG_TRXDIR, 1ull);
            uint8_t out[8] = {};
            const uint32_t outBytes = gs.consumeLocalToHostBytes(out, sizeof(out));

            t.Equals(outBytes, 2u, "PSMT4 local->host should return packed nibble bytes");
            t.Equals(out[0], static_cast<uint8_t>(0x21u), "packed nibble byte 0 should roundtrip");
            t.Equals(out[1], static_cast<uint8_t>(0x43u), "packed nibble byte 1 should roundtrip");
        });

        tc.Run("GS PSMT4 host-local upload keeps position across split IMAGE packets", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            const uint64_t bitblt =
                (static_cast<uint64_t>(0u) << 0) |
                (static_cast<uint64_t>(1u) << 16) |
                (static_cast<uint64_t>(GS_PSM_T4) << 24) |
                (static_cast<uint64_t>(0u) << 32) |
                (static_cast<uint64_t>(1u) << 48) |
                (static_cast<uint64_t>(GS_PSM_T4) << 56);
            gs.writeRegister(GS_REG_BITBLTBUF, bitblt);
            gs.writeRegister(GS_REG_TRXPOS, 0ull);
            gs.writeRegister(GS_REG_TRXREG, (8ull << 0) | (8ull << 32)); // 64 texels => 32 bytes
            gs.writeRegister(GS_REG_TRXDIR, 0ull);

            uint8_t packedSource[32] = {};
            for (uint32_t i = 0; i < 32u; ++i)
            {
                packedSource[i] = static_cast<uint8_t>(0x10u + i);
            }

            std::vector<uint8_t> packetA;
            appendU64(packetA, makeGifTag(1u, GIF_FMT_IMAGE, 0u, true));
            appendU64(packetA, 0ull);
            packetA.insert(packetA.end(), packedSource, packedSource + 16u);

            std::vector<uint8_t> packetB;
            appendU64(packetB, makeGifTag(1u, GIF_FMT_IMAGE, 0u, true));
            appendU64(packetB, 0ull);
            packetB.insert(packetB.end(), packedSource + 16u, packedSource + 32u);

            gs.processGIFPacket(packetA.data(), static_cast<uint32_t>(packetA.size()));
            gs.processGIFPacket(packetB.data(), static_cast<uint32_t>(packetB.size()));

            gs.writeRegister(GS_REG_TRXDIR, 1ull);
            uint8_t out[32] = {};
            const uint32_t outBytes = gs.consumeLocalToHostBytes(out, sizeof(out));

            t.Equals(outBytes, 32u, "split T4 IMAGE upload should fill the full packed byte range");
            for (uint32_t i = 0; i < 32u; ++i)
            {
                t.Equals(out[i], packedSource[i], "split T4 IMAGE upload should preserve packed nibble order");
            }
        });

        tc.Run("GS CT32 upload aliases cleanly into later PSMT8 sampling", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            constexpr uint32_t kTexWidth = 128u;
            constexpr uint32_t kTexHeight = 64u;
            constexpr uint32_t kUploadWidth = 64u;
            constexpr uint32_t kUploadHeight = 32u;
            constexpr uint32_t kTexTbp = 0u;
            constexpr uint32_t kTexTbw = 2u;

            std::vector<uint8_t> source(kTexWidth * kTexHeight, 0u);
            for (uint32_t i = 0; i < source.size(); ++i)
            {
                source[i] = static_cast<uint8_t>((i * 37u + 11u) & 0xFFu);
            }

            std::vector<uint16_t> rawToUpload(8192u, 0xFFFFu);
            for (uint32_t y = 0; y < kUploadHeight; ++y)
            {
                for (uint32_t x = 0; x < kUploadWidth; ++x)
                {
                    const uint32_t rawBase = referenceAddrPSMCT32(kTexTbp, 1u, x, y);
                    const uint32_t uploadBase = ((y * kUploadWidth) + x) * 4u;
                    for (uint32_t c = 0; c < 4u; ++c)
                    {
                        rawToUpload[rawBase + c] = static_cast<uint16_t>(uploadBase + c);
                    }
                }
            }

            bool inverseComplete = true;
            for (uint16_t byteOff : rawToUpload)
            {
                if (byteOff == 0xFFFFu)
                {
                    inverseComplete = false;
                    break;
                }
            }
            t.IsTrue(inverseComplete,
                     "reference CT32 raw-to-upload map should cover every byte in a 64x32 CT32 page");

            std::vector<uint8_t> upload(kUploadWidth * kUploadHeight * 4u, 0u);
            for (uint32_t y = 0; y < kTexHeight; ++y)
            {
                for (uint32_t x = 0; x < kTexWidth; ++x)
                {
                    const uint32_t texelIndex = y * kTexWidth + x;
                    const uint32_t rawOff = referenceAddrPSMT8(kTexTbp, kTexTbw, x, y);
                    const uint32_t uploadOff = rawToUpload[rawOff];
                    upload[uploadOff] = source[texelIndex];
                }
            }

            const uint64_t bitblt =
                (static_cast<uint64_t>(0u) << 0) |
                (static_cast<uint64_t>(1u) << 16) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 24) |
                (static_cast<uint64_t>(kTexTbp) << 32) |
                (static_cast<uint64_t>(1u) << 48) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 56);
            gs.writeRegister(GS_REG_BITBLTBUF, bitblt);
            gs.writeRegister(GS_REG_TRXPOS, 0ull);
            gs.writeRegister(GS_REG_TRXREG, (static_cast<uint64_t>(kUploadWidth) << 0) |
                                            (static_cast<uint64_t>(kUploadHeight) << 32));
            gs.writeRegister(GS_REG_TRXDIR, 0ull);

            std::vector<uint8_t> packet;
            appendU64(packet, makeGifTag(static_cast<uint16_t>(upload.size() / 16u), GIF_FMT_IMAGE, 0u, true));
            appendU64(packet, 0ull);
            packet.insert(packet.end(), upload.begin(), upload.end());
            gs.processGIFPacket(packet.data(), static_cast<uint32_t>(packet.size()));

            bool aliasOk = true;
            uint32_t badX = 0u;
            uint32_t badY = 0u;
            uint32_t got = 0u;
            uint32_t expected = 0u;
            for (uint32_t y = 0; y < kTexHeight && aliasOk; ++y)
            {
                for (uint32_t x = 0; x < kTexWidth; ++x)
                {
                    const uint32_t texelOff = GSPSMT8::addrPSMT8(kTexTbp, kTexTbw, x, y);
                    got = vram[texelOff];
                    expected = source[y * kTexWidth + x];
                    if (got != expected)
                    {
                        aliasOk = false;
                        badX = x;
                        badY = y;
                        break;
                    }
                }
            }

            if (!aliasOk)
            {
                t.Fail("CT32 image upload should preserve Veronica's later PSMT8 sampling layout "
                       "(first mismatch at x=" + std::to_string(badX) +
                       ", y=" + std::to_string(badY) +
                       ", got " + std::to_string(got) +
                       ", expected " + std::to_string(expected) + ")");
            }
        });

        tc.Run("GS PSMT4 local-local copy respects swizzled page layout", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            constexpr uint32_t kSrcBp = 64u;
            constexpr uint32_t kDstBp = 96u;
            constexpr uint64_t kUploadBitblt =
                (static_cast<uint64_t>(0u) << 0) |
                (static_cast<uint64_t>(2u) << 16) |
                (static_cast<uint64_t>(GS_PSM_T4) << 24) |
                (static_cast<uint64_t>(kSrcBp) << 32) |
                (static_cast<uint64_t>(2u) << 48) |
                (static_cast<uint64_t>(GS_PSM_T4) << 56);
            constexpr uint64_t kCopyBitblt =
                (static_cast<uint64_t>(kSrcBp) << 0) |
                (static_cast<uint64_t>(2u) << 16) |
                (static_cast<uint64_t>(GS_PSM_T4) << 24) |
                (static_cast<uint64_t>(kDstBp) << 32) |
                (static_cast<uint64_t>(2u) << 48) |
                (static_cast<uint64_t>(GS_PSM_T4) << 56);
            constexpr uint64_t kCopyPos =
                (static_cast<uint64_t>(0u) << 0) |
                (static_cast<uint64_t>(0u) << 16) |
                (static_cast<uint64_t>(32u) << 32) |
                (static_cast<uint64_t>(16u) << 48);
            constexpr uint64_t kReadBitblt =
                (static_cast<uint64_t>(kDstBp) << 0) |
                (static_cast<uint64_t>(2u) << 16) |
                (static_cast<uint64_t>(GS_PSM_T4) << 24) |
                (static_cast<uint64_t>(0u) << 32) |
                (static_cast<uint64_t>(2u) << 48) |
                (static_cast<uint64_t>(GS_PSM_T4) << 56);
            constexpr uint64_t kReadPos =
                (static_cast<uint64_t>(32u) << 0) |
                (static_cast<uint64_t>(16u) << 16);
            constexpr uint64_t kRect = (8ull << 0) | (4ull << 32);
            const uint8_t packedSource[16] = {
                0x10u, 0x32u, 0x54u, 0x76u,
                0x98u, 0xBAu, 0xDCu, 0xFEu,
                0x01u, 0x23u, 0x45u, 0x67u,
                0x89u, 0xABu, 0xCDu, 0xEFu
            };

            gs.writeRegister(GS_REG_BITBLTBUF, kUploadBitblt);
            gs.writeRegister(GS_REG_TRXPOS, 0ull);
            gs.writeRegister(GS_REG_TRXREG, kRect);
            gs.writeRegister(GS_REG_TRXDIR, 0ull);

            std::vector<uint8_t> packet;
            appendU64(packet, makeGifTag(1u, GIF_FMT_IMAGE, 0u, true));
            appendU64(packet, 0ull);
            packet.insert(packet.end(), packedSource, packedSource + sizeof(packedSource));
            gs.processGIFPacket(packet.data(), static_cast<uint32_t>(packet.size()));

            gs.writeRegister(GS_REG_BITBLTBUF, kCopyBitblt);
            gs.writeRegister(GS_REG_TRXPOS, kCopyPos);
            gs.writeRegister(GS_REG_TRXREG, kRect);
            gs.writeRegister(GS_REG_TRXDIR, 2ull);

            gs.writeRegister(GS_REG_BITBLTBUF, kReadBitblt);
            gs.writeRegister(GS_REG_TRXPOS, kReadPos);
            gs.writeRegister(GS_REG_TRXREG, kRect);
            gs.writeRegister(GS_REG_TRXDIR, 1ull);

            uint8_t out[16] = {};
            const uint32_t outBytes = gs.consumeLocalToHostBytes(out, sizeof(out));
            t.Equals(outBytes, 16u, "PSMT4 local-local copy should preserve the full packed byte count");
            for (size_t i = 0; i < sizeof(packedSource); ++i)
            {
                t.Equals(out[i], packedSource[i], "PSMT4 local-local copy should preserve packed nibble order");
            }
        });

        tc.Run("GS T4 CSM1 CLUT cache survives source VRAM reuse", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            constexpr uint32_t kTexTbp = 64u;
            constexpr uint32_t kClutCbp = 128u;
            constexpr uint32_t kFrameReg =
                (0ull << 0) |
                (1ull << 16) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 24);
            constexpr uint64_t kZbuf = (1ull << 32);
            constexpr uint64_t kTex0 =
                (static_cast<uint64_t>(kTexTbp) << 0) |
                (1ull << 14) |
                (static_cast<uint64_t>(GS_PSM_T4) << 20) |
                (0ull << 26) |
                (0ull << 30) |
                (1ull << 34) |
                (1ull << 35) |
                (static_cast<uint64_t>(kClutCbp) << 37) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 51) |
                (2ull << 61); // CLD=2: load and remember CBP0
            constexpr uint64_t kTex0LoadIfCbp0Changed =
                (kTex0 & ~(7ull << 61)) | (4ull << 61);
            constexpr uint64_t kPrim =
                static_cast<uint64_t>(GS_PRIM_SPRITE) |
                (1ull << 4) |  // TME
                (1ull << 8);   // FST
            constexpr uint32_t kExpectedColor = 0x800000FFu; // RGBA = (255,0,0,128)
            constexpr uint32_t kWrongColor = 0x8000FF00u;    // RGBA = (0,255,0,128)

            const uint32_t texNibbleAddr = GSPSMT4::addrPSMT4(kTexTbp, 1u, 0u, 0u);
            const uint32_t texByteOff = texNibbleAddr >> 1;
            vram[texByteOff] = static_cast<uint8_t>((vram[texByteOff] & 0xF0u) | 0x08u);

            // CSM1 stores logical entry 8 at row 1, column 0 after the CLUT swizzle.
            const uint32_t wrongClutOff = GSPSMCT32::addrPSMCT32(kClutCbp, 1u, 8u, 0u);
            const uint32_t expectedClutOff = GSPSMCT32::addrPSMCT32(kClutCbp, 1u, 0u, 1u);
            std::memcpy(vram.data() + wrongClutOff, &kWrongColor, sizeof(kWrongColor));
            std::memcpy(vram.data() + expectedClutOff, &kExpectedColor, sizeof(kExpectedColor));

            gs.writeRegister(GS_REG_FRAME_1, kFrameReg);
            gs.writeRegister(GS_REG_ZBUF_1, kZbuf);
            gs.writeRegister(GS_REG_SCISSOR_1, 0ull);
            gs.writeRegister(GS_REG_XYOFFSET_1, 0ull);
            gs.writeRegister(GS_REG_TEST_1, 0x30000ull);
            gs.writeRegister(GS_REG_ALPHA_1, 0ull);
            gs.writeRegister(GS_REG_TEX0_1, kTex0);

            // TEX0 loads the palette into the GS CLUT temporary buffer. The
            // source VRAM can subsequently be reused without changing the
            // palette seen by this draw.
            std::memcpy(vram.data() + expectedClutOff, &kWrongColor, sizeof(kWrongColor));
            gs.writeRegister(GS_REG_TEX0_1, kTex0LoadIfCbp0Changed);

            gs.writeRegister(GS_REG_PRIM, kPrim);
            gs.writeRegister(GS_REG_RGBAQ, 0x80808080ull);
            gs.writeRegister(GS_REG_UV, 0ull);
            gs.writeRegister(GS_REG_XYZ2, 0ull);
            gs.writeRegister(GS_REG_UV, 0ull);
            gs.writeRegister(GS_REG_XYZ2, 0ull);

            uint32_t pixel = 0u;
            gs.writeRegister(GS_REG_FINISH, 0ull); // drawing may be batched until the GS is synchronized
            std::memcpy(&pixel, vram.data(), sizeof(pixel));
            t.Equals(pixel, kExpectedColor,
                     "T4 CSM1 lookup should keep the cached palette after its source VRAM is reused");
        });

        tc.Run("GS row-band parallel rasterization writes the same VRAM as drawing serially", [](TestCase &t)
        {
            // A mixed stream: CT32 and T8/CLUT textures, point and bilinear sampling, STQ and UV
            // coordinates, blending, Z tests, primitives that sample their own target, uploads, TEXFLUSH.
            auto render = [](uint32_t threads, bool async)
            {
                std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
                uint32_t seed = 0x1234567u;
                auto next = [&seed]()
                {
                    seed = seed * 1664525u + 1013904223u;
                    return seed >> 8u;
                };
                for (uint8_t &byte : vram)
                    byte = static_cast<uint8_t>(next());

                std::vector<uint32_t> readback;
                GSCpuBackend gs;
                gs.Initialize(vram.data(), static_cast<uint32_t>(vram.size()));
                gs.SetRasterThreads(threads);
                gs.SetAsync(async);

                GSTex0Reg clutTex{};
                clutTex.psm = GS_PSM_T8;
                clutTex.cpsm = GS_PSM_CT32;
                clutTex.cbp = 12000u;
                clutTex.cld = 1u;
                gs.LoadClut(clutTex, GSTexClutReg{});

                for (int i = 0; i < 600; ++i)
                {
                    GSPrimitiveBatch batch{};
                    GSDrawState &state = batch.state;
                    const bool sprite = (next() % 3u) == 0u;
                    state.prim.type = sprite ? GS_PRIM_SPRITE : GS_PRIM_TRIANGLE;
                    state.prim.tme = (next() % 5u) != 0u;
                    state.prim.abe = (next() % 2u) != 0u;
                    state.prim.iip = (next() % 2u) != 0u;
                    state.prim.fst = sprite || (next() % 2u) != 0u;
                    auto &ctx = state.context;
                    ctx.frame.fbp = 0u;
                    ctx.frame.fbw = 10u;
                    ctx.frame.psm = GS_PSM_CT32;
                    ctx.zbuf.zbp = 150u;
                    ctx.zbuf.psm = GS_PSM_Z24;
                    ctx.zbuf.zmask = (next() % 4u) == 0u;
                    ctx.scissor = {0u, 639u, 0u, 447u};
                    ctx.test = (static_cast<uint64_t>(1u + next() % 3u) << 17u) | (1ull << 16u);
                    ctx.alpha = 0x80ull << 32u | (next() % 2u ? 0x44u : 0x48u);
                    const bool clut = (next() % 2u) != 0u;
                    const bool selfSample = (next() % 25u) == 0u;
                    ctx.tex0.psm = clut ? GS_PSM_T8 : GS_PSM_CT32;
                    ctx.tex0.tbp0 = selfSample ? 0u : (clut ? 9000u : 10000u) + (next() % 4u) * 32u;
                    ctx.tex0.tbw = clut ? 4u : 2u;
                    ctx.tex0.tcc = 1u;
                    ctx.tex0.tfx = static_cast<uint8_t>(next() % 2u);
                    ctx.tex0.cpsm = GS_PSM_CT32;
                    ctx.clamp = next() % 2u;
                    state.textureWidth = clut ? 256u : 128u;
                    state.textureHeight = 128u;
                    state.linearFilter = (next() % 2u) != 0u;
                    batch.vertexCount = sprite ? 2u : 3u;
                    for (int v = 0; v < 3; ++v)
                    {
                        GSVertex &vertex = batch.vertices[static_cast<size_t>(v)];
                        vertex.x = static_cast<float>(next() % 700u) - 30.0f;
                        vertex.y = static_cast<float>(next() % 500u) - 30.0f;
                        vertex.z = static_cast<double>(next() % 0xFFFFFFu);
                        vertex.r = static_cast<uint8_t>(next());
                        vertex.g = static_cast<uint8_t>(next());
                        vertex.b = static_cast<uint8_t>(next());
                        vertex.a = static_cast<uint8_t>(next());
                        vertex.u = static_cast<uint16_t>(next() % (256u * 16u));
                        vertex.v = static_cast<uint16_t>(next() % (128u * 16u));
                        vertex.s = static_cast<float>(next() % 1000u) / 500.0f;
                        vertex.t = static_cast<float>(next() % 1000u) / 500.0f;
                        vertex.q = 0.5f + static_cast<float>(next() % 100u) / 100.0f;
                    }
                    gs.Submit(batch);

                    // Reads in mid-stream must see every earlier draw, even when drawing runs on a GS thread.
                    if (i % 41 == 7)
                    {
                        const uint32_t x = next() % 640u;
                        const uint32_t y = next() % 448u;
                        readback.push_back(gs.ReadVram(GS_PSM_CT32, 0u, 10u, x, y));
                    }

                    if (i % 97 == 50)
                    {
                        // Rewrite part of a texture without TEXFLUSH, then flush on alternate rounds.
                        GSTransferCommand upload{};
                        upload.bitbltbuf.dbp = 10000u;
                        upload.bitbltbuf.dbw = 2u;
                        upload.bitbltbuf.dpsm = GS_PSM_CT32;
                        upload.trxreg.rrw = 32u;
                        upload.trxreg.rrh = 8u;
                        upload.direction = 0u;
                        gs.BeginTransfer(upload);
                        std::vector<uint8_t> pixels(32u * 8u * 4u);
                        for (uint8_t &byte : pixels)
                            byte = static_cast<uint8_t>(next());
                        gs.UploadImage(pixels.data(), static_cast<uint32_t>(pixels.size()));
                        if ((i / 97) % 2 == 0)
                            gs.TextureFlush();
                    }
                }
                std::vector<uint8_t> out;
                gs.SnapshotVram(out);
                for (uint32_t value : readback)
                    out.insert(out.end(), reinterpret_cast<const uint8_t *>(&value), reinterpret_cast<const uint8_t *>(&value) + 4);
                return out;
            };

            const std::vector<uint8_t> serial = render(1u, false);
            const std::vector<uint8_t> parallel = render(4u, false);
            t.IsTrue(serial == parallel, "four row bands must produce byte-identical VRAM to one thread");
            t.IsTrue(serial == render(4u, true), "a GS thread must produce byte-identical VRAM to drawing in place");
        });

        tc.Run("GS row ranges balanced by pixel count draw the same as one thread", [](TestCase &t)
        {
            // Work piled into a few rows (and one primitive spanning all of them) moves the cuts between
            // workers' row ranges off the even split; every split must still give the serial result.
            auto render = [](uint32_t threads)
            {
                std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
                uint32_t seed = 0x5EEDu;
                auto next = [&seed]()
                {
                    seed = seed * 1664525u + 1013904223u;
                    return seed >> 8u;
                };
                for (uint8_t &byte : vram)
                    byte = static_cast<uint8_t>(next());

                GSCpuBackend gs;
                gs.Initialize(vram.data(), static_cast<uint32_t>(vram.size()));
                gs.SetRasterThreads(threads);
                for (int i = 0; i < 400; ++i)
                {
                    GSPrimitiveBatch batch{};
                    GSDrawState &state = batch.state;
                    const bool sprite = (next() % 2u) == 0u;
                    state.prim.type = sprite ? GS_PRIM_SPRITE : GS_PRIM_TRIANGLE;
                    state.prim.tme = (next() % 2u) != 0u;
                    state.prim.abe = true;
                    state.prim.iip = true;
                    state.prim.fst = true;
                    auto &ctx = state.context;
                    ctx.frame.fbp = 0u;
                    ctx.frame.fbw = 10u;
                    ctx.frame.psm = GS_PSM_CT32;
                    ctx.zbuf.zbp = 150u;
                    ctx.zbuf.psm = GS_PSM_Z24;
                    ctx.scissor = {0u, 639u, 0u, 447u};
                    ctx.test = (2ull << 17u) | (1ull << 16u);
                    ctx.alpha = 0x80ull << 32u | 0x44u;
                    ctx.tex0.psm = GS_PSM_CT32;
                    ctx.tex0.tbp0 = 10000u;
                    ctx.tex0.tbw = 2u;
                    ctx.tex0.tcc = 1u;
                    state.textureWidth = 128u;
                    state.textureHeight = 128u;
                    batch.vertexCount = sprite ? 2u : 3u;
                    const bool tall = i % 50 == 0;
                    const float band = static_cast<float>(i % 3 == 0 ? 96u : 300u);
                    for (int v = 0; v < 3; ++v)
                    {
                        GSVertex &vertex = batch.vertices[static_cast<size_t>(v)];
                        vertex.x = static_cast<float>(next() % 640u);
                        vertex.y = tall ? static_cast<float>(next() % 448u) : band + static_cast<float>(next() % 13u);
                        vertex.z = static_cast<double>(next() % 0xFFFFFFu);
                        vertex.r = static_cast<uint8_t>(next());
                        vertex.g = static_cast<uint8_t>(next());
                        vertex.b = static_cast<uint8_t>(next());
                        vertex.a = static_cast<uint8_t>(next());
                        vertex.u = static_cast<uint16_t>(next() % (128u * 16u));
                        vertex.v = static_cast<uint16_t>(next() % (128u * 16u));
                    }
                    gs.Submit(batch);
                }
                std::vector<uint8_t> out;
                gs.SnapshotVram(out);
                return out;
            };

            const std::vector<uint8_t> serial = render(1u);
            for (uint32_t threads = 2u; threads <= 5u; ++threads)
                t.IsTrue(serial == render(threads), "every row split must produce byte-identical VRAM to one thread");
        });

        tc.Run("GS bilinear quad fetch reads and records what four texel fetches do", [](TestCase &t)
        {
            GSMem::InitLookupTables();
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            uint32_t seed = 0xBEEFu;
            auto next = [&seed]()
            {
                seed = seed * 1664525u + 1013904223u;
                return seed >> 8u;
            };
            for (uint8_t &byte : vram)
                byte = static_cast<uint8_t>(next());
            const uint32_t formats[] = {GS_PSM_CT32, GS_PSM_CT24, GS_PSM_CT16, GS_PSM_CT16S, GS_PSM_T8, GS_PSM_T4, GS_PSM_T8H,
                                        GS_PSM_T4HL, GS_PSM_T4HH, GS_PSM_Z32, GS_PSM_Z24, GS_PSM_Z16, GS_PSM_Z16S};
            bool same = true;
            for (uint32_t psm : formats)
            {
                const GSMem::TextureFetchFn fetch = GSMem::TextureFetcher(psm);
                const GSMem::TextureQuadFetchFn fetchQuad = GSMem::TextureQuadFetcher(psm);
                GSMem::TexturePageCache single;
                GSMem::TexturePageCache quad;
                const bool tracking = psm % 2u == 0u;
                single.ResetForBand(tracking);
                quad.ResetForBand(tracking);
                for (int i = 0; i < 2000; ++i)
                {
                    const uint32_t bp = next() % 16384u;
                    const uint32_t bw = 1u + next() % 10u;
                    // Mostly neighbours, often across a page edge, sometimes wrapped apart.
                    const uint32_t u0 = (next() % 4u == 0u) ? (next() % 8u) * 64u + 63u : next() % 1024u;
                    const uint32_t v0 = (next() % 4u == 0u) ? (next() % 8u) * 32u + 31u : next() % 1024u;
                    const uint32_t u1 = (next() % 8u == 0u) ? next() % 1024u : u0 + 1u;
                    const uint32_t v1 = (next() % 8u == 0u) ? next() % 1024u : v0 + 1u;
                    single.BeginPixel(static_cast<uint32_t>(i), 0, i);
                    quad.BeginPixel(static_cast<uint32_t>(i), 0, i);
                    uint32_t expected[4] = {fetch(single, vram.data(), bp, bw, u0, v0), fetch(single, vram.data(), bp, bw, u1, v0),
                                            fetch(single, vram.data(), bp, bw, u0, v1), fetch(single, vram.data(), bp, bw, u1, v1)};
                    uint32_t actual[4] = {};
                    fetchQuad(quad, vram.data(), bp, bw, u0, u1, v0, v1, actual);
                    uint32_t singlePage = 0u, quadPage = 0u;
                    single.CachedPage(singlePage);
                    quad.CachedPage(quadPage);
                    const auto &a = single.Track();
                    const auto &b = quad.Track();
                    if (std::memcmp(expected, actual, sizeof(expected)) != 0 || singlePage != quadPage || a.lastPage != b.lastPage ||
                        a.last.texel != b.last.texel || a.last.valid != b.last.valid || a.other.texel != b.other.texel ||
                        a.other.x != b.other.x || a.switchedInsidePixel != b.switchedInsidePixel)
                        same = false;
                }
            }
            t.IsTrue(same, "a quad fetch must return the texels, cached page and recorded reads of four single fetches");
        });

        tc.Run("GS direct target addressing matches the generic pixel accessors", [](TestCase &t)
        {
            GSMem::InitLookupTables();
            struct Format
            {
                uint32_t psm;
                void (*write)(uint8_t *, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);
                uint32_t (*read)(uint8_t *, uint32_t, uint32_t, uint32_t, uint32_t);
                uint32_t bytes;
                uint32_t mask;
            };
            const Format formats[] = {
                {GS_PSM_CT32, GSMem::WriteCT32, GSMem::ReadCT32, 4u, 0xFFFFFFFFu},
                {GS_PSM_CT24, GSMem::WriteCT24, GSMem::ReadCT24, 4u, 0x00FFFFFFu},
                {GS_PSM_CT16, GSMem::WriteCT16, GSMem::ReadCT16, 2u, 0xFFFFu},
                {GS_PSM_CT16S, GSMem::WriteCT16S, GSMem::ReadCT16S, 2u, 0xFFFFu},
                {GS_PSM_Z32, GSMem::WriteZ32, GSMem::ReadZ32, 4u, 0xFFFFFFFFu},
                {GS_PSM_Z24, GSMem::WriteZ24, GSMem::ReadZ24, 4u, 0x00FFFFFFu},
                {GS_PSM_Z16, GSMem::WriteZ16, GSMem::ReadZ16, 2u, 0xFFFFu},
                {GS_PSM_Z16S, GSMem::WriteZ16S, GSMem::ReadZ16S, 2u, 0xFFFFu},
            };
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            uint32_t seed = 99u;
            auto next = [&seed]()
            {
                seed = seed * 1664525u + 1013904223u;
                return seed >> 8u;
            };
            bool matches = true;
            for (const Format &format : formats)
            {
                const GSMem::PixelOffsetFn offset = GSMem::TargetPixelOffset(format.psm);
                if (!offset)
                {
                    matches = false;
                    continue;
                }
                for (int i = 0; i < 400; ++i)
                {
                    const uint32_t bp = next() % 16384u;
                    const uint32_t bw = 1u + next() % 16u;
                    const uint32_t x = next() % 1024u;
                    const uint32_t y = next() % 1024u;
                    const uint32_t value = next() * 2654435761u;
                    format.write(vram.data(), bp, bw, x, y, value);
                    uint32_t stored = 0u;
                    std::memcpy(&stored, vram.data() + offset(bp, bw, x, y), format.bytes);
                    if ((stored & format.mask) != (value & format.mask) || format.read(vram.data(), bp, bw, x, y) != (value & format.mask))
                        matches = false;
                }
            }
            t.IsTrue(matches, "the byte offset of every drawable format must be where the generic writer stores the pixel");
        });

        tc.Run("GS primitives sampling the top byte of their own RGB24 target draw the same in parallel", [](TestCase &t)
        {
            // T8H/T4HL/T4HH textures stored in the unused byte of the RGB24 frame they draw into, each followed
            // by an RGB24 read of the same texels: that read hits the page the texture buffer ended on, so it
            // shows whether parallel drawing left the buffer exactly as a serial draw would.
            auto render = [](uint32_t threads, bool async)
            {
                std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
                uint32_t seed = 0x2468ACEu;
                auto next = [&seed]()
                {
                    seed = seed * 1664525u + 1013904223u;
                    return seed >> 8u;
                };
                for (uint8_t &byte : vram)
                    byte = static_cast<uint8_t>(next());

                GSCpuBackend gs;
                gs.Initialize(vram.data(), static_cast<uint32_t>(vram.size()));
                gs.SetRasterThreads(threads);
                gs.SetAsync(async);
                GSTex0Reg clutTex{};
                clutTex.psm = GS_PSM_T8H;
                clutTex.cpsm = GS_PSM_CT32;
                clutTex.cbp = 13000u;
                clutTex.cld = 1u;
                gs.LoadClut(clutTex, GSTexClutReg{});

                auto baseState = [&](GSPrimitiveBatch &batch)
                {
                    GSDrawState &state = batch.state;
                    auto &ctx = state.context;
                    ctx.frame.fbp = 0u;
                    ctx.frame.fbw = 10u;
                    ctx.frame.psm = GS_PSM_CT24;
                    ctx.zbuf.zbp = 160u;
                    ctx.zbuf.psm = GS_PSM_Z24;
                    ctx.zbuf.zmask = (next() % 3u) == 0u;
                    ctx.scissor = {0u, 639u, 0u, 447u};
                    ctx.test = (static_cast<uint64_t>(1u + next() % 3u) << 17u) | (1ull << 16u);
                    ctx.alpha = 0x80ull << 32u | 0x44u;
                    ctx.tex0.tbw = 10u;
                    ctx.tex0.tcc = 1u;
                    ctx.tex0.cpsm = GS_PSM_CT32;
                    state.textureWidth = 1024u;
                    state.textureHeight = 512u;
                    state.prim.tme = true;
                };

                for (int i = 0; i < 160; ++i)
                {
                    const uint32_t x0 = next() % 500u;
                    const uint32_t y0 = next() % 380u;
                    const uint32_t w = 64u + next() % 120u;
                    const uint32_t h = 64u + next() % 60u;
                    // Mostly draw over the very texels being sampled, so the buffered page's timing shows.
                    const bool overlay = (next() % 3u) != 0u;
                    const uint32_t u0 = overlay ? x0 : next() % 500u;
                    const uint32_t v0 = overlay ? y0 : next() % 380u;
                    const uint32_t blockOffset = (next() % 3u) * 32u * 10u;

                    GSPrimitiveBatch alias{};
                    baseState(alias);
                    const bool sprite = (next() % 2u) != 0u;
                    alias.state.prim.type = sprite ? GS_PRIM_SPRITE : GS_PRIM_TRIANGLE;
                    alias.state.prim.fst = true;
                    alias.state.prim.abe = (next() % 2u) != 0u;
                    alias.state.prim.iip = (next() % 2u) != 0u;
                    alias.state.linearFilter = (next() % 3u) == 0u;
                    const uint32_t topFormats[3] = {GS_PSM_T8H, GS_PSM_T4HL, GS_PSM_T4HH};
                    alias.state.context.tex0.psm = static_cast<uint8_t>(topFormats[next() % 3u]);
                    alias.state.context.tex0.tbp0 = blockOffset;
                    alias.state.context.tex0.tfx = static_cast<uint8_t>(next() % 2u);
                    alias.vertexCount = sprite ? 2u : 3u;
                    const uint32_t xs[3] = {x0, x0 + w, sprite ? 0u : x0};
                    const uint32_t ys[3] = {y0, y0 + h, sprite ? 0u : y0 + h};
                    const uint32_t us[3] = {u0, u0 + w, u0};
                    const uint32_t vs[3] = {v0, v0 + h, v0 + h};
                    for (int v = 0; v < 3; ++v)
                    {
                        GSVertex &vertex = alias.vertices[static_cast<size_t>(v)];
                        vertex.x = static_cast<float>(sprite || v != 1 ? xs[v] : x0 + w);
                        vertex.y = static_cast<float>(sprite || v != 1 ? ys[v] : y0);
                        vertex.z = static_cast<double>(next() % 0xFFFFFFu);
                        vertex.r = static_cast<uint8_t>(next());
                        vertex.g = static_cast<uint8_t>(next());
                        vertex.b = static_cast<uint8_t>(next());
                        vertex.a = static_cast<uint8_t>(next());
                        vertex.u = static_cast<uint16_t>(us[v] * 16u);
                        vertex.v = static_cast<uint16_t>(vs[v] * 16u);
                    }
                    gs.Submit(alias);

                    // Read back texels the alias primitive sampled last, and some at random, through RGB24.
                    for (int k = 0; k < 3; ++k)
                    {
                        GSPrimitiveBatch probe{};
                        baseState(probe);
                        probe.state.prim.type = GS_PRIM_SPRITE;
                        probe.state.prim.fst = true;
                        probe.state.context.tex0.psm = GS_PSM_CT24;
                        probe.state.context.tex0.tbp0 = blockOffset;
                        probe.state.context.zbuf.zmask = true;
                        probe.state.context.test = 0x30000ull;
                        probe.vertexCount = 2u;
                        const uint32_t pu = k == 0 ? u0 + w - 1u : u0 + next() % w;
                        const uint32_t pv = k == 0 ? v0 + h - 1u : v0 + next() % h;
                        const uint32_t px = 600u + static_cast<uint32_t>(k);
                        const uint32_t py = static_cast<uint32_t>(i) % 440u;
                        probe.vertices[0].x = static_cast<float>(px);
                        probe.vertices[0].y = static_cast<float>(py);
                        probe.vertices[1].x = static_cast<float>(px + 1u);
                        probe.vertices[1].y = static_cast<float>(py + 1u);
                        probe.vertices[1].r = probe.vertices[1].g = probe.vertices[1].b = probe.vertices[1].a = 0x80u;
                        probe.vertices[0].u = static_cast<uint16_t>(pu * 16u + 8u);
                        probe.vertices[0].v = static_cast<uint16_t>(pv * 16u + 8u);
                        probe.vertices[1].u = static_cast<uint16_t>(pu * 16u + 24u);
                        probe.vertices[1].v = static_cast<uint16_t>(pv * 16u + 24u);
                        probe.state.context.tex0.tfx = 1u;
                        gs.Submit(probe);
                    }
                    if (i % 37 == 36)
                        gs.TextureFlush();
                }
                std::vector<uint8_t> out;
                gs.SnapshotVram(out);
                return out;
            };

            const std::vector<uint8_t> serial = render(1u, false);
            const std::vector<uint8_t> parallel = render(4u, false);
            t.IsTrue(serial == parallel, "self-sampling RGB24 draws must leave VRAM and the texture buffer as serially");
            t.IsTrue(serial == render(4u, true), "a GS thread must leave VRAM and the texture buffer as serially");
        });

        tc.Run("GS small self-sampling RGB24 batches with palette loads between them draw the same as serially", [](TestCase &t)
        {
            // Runs too small for the workers are drawn as one band on the queueing thread, so a palette load
            // from VRAM no longer ends them. Each round ends with an RGB24 sprite drawn alone that samples the
            // page the run ended on, which shows what the texture buffer holds.
            auto render = [](uint32_t threads)
            {
                std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
                uint32_t seed = 0x5EED1234u;
                auto next = [&seed]()
                {
                    seed = seed * 1664525u + 1013904223u;
                    return seed >> 8u;
                };
                for (uint8_t &byte : vram)
                    byte = static_cast<uint8_t>(next());

                GSCpuBackend gs;
                gs.Initialize(vram.data(), static_cast<uint32_t>(vram.size()));
                gs.SetRasterThreads(threads);
                auto loadClut = [&](uint32_t psm)
                {
                    GSTex0Reg clutTex{};
                    clutTex.psm = static_cast<uint8_t>(psm);
                    clutTex.cpsm = GS_PSM_CT32;
                    clutTex.cbp = 13000u + (next() % 4u) * 64u;
                    clutTex.cld = 1u;
                    gs.LoadClut(clutTex, GSTexClutReg{});
                };
                auto sprite = [&](uint32_t texturePsm, uint32_t x0, uint32_t y0, uint32_t w, uint32_t h, uint32_t u0, uint32_t v0)
                {
                    GSPrimitiveBatch batch{};
                    GSDrawState &state = batch.state;
                    auto &ctx = state.context;
                    ctx.frame.fbp = 0u;
                    ctx.frame.fbw = 10u;
                    ctx.frame.psm = GS_PSM_CT24;
                    ctx.zbuf.zbp = 160u;
                    ctx.zbuf.psm = GS_PSM_Z16S;
                    ctx.scissor = {0u, 639u, 0u, 447u};
                    ctx.test = 1ull << 17u;
                    ctx.tex0.psm = static_cast<uint8_t>(texturePsm);
                    ctx.tex0.tbp0 = 0u;
                    ctx.tex0.tbw = 10u;
                    ctx.tex0.tcc = 1u;
                    ctx.tex0.tfx = 1u;
                    ctx.tex0.cpsm = GS_PSM_CT32;
                    state.textureWidth = 1024u;
                    state.textureHeight = 512u;
                    state.prim.type = GS_PRIM_SPRITE;
                    state.prim.tme = true;
                    state.prim.fst = true;
                    state.prim.abe = (next() % 2u) != 0u;
                    ctx.alpha = 0x80ull << 32u | 0x44u;
                    batch.vertexCount = 2u;
                    batch.vertices[0].x = static_cast<float>(x0);
                    batch.vertices[0].y = static_cast<float>(y0);
                    batch.vertices[1].x = static_cast<float>(x0 + w);
                    batch.vertices[1].y = static_cast<float>(y0 + h);
                    batch.vertices[0].u = static_cast<uint16_t>(u0 * 16u);
                    batch.vertices[0].v = static_cast<uint16_t>(v0 * 16u);
                    batch.vertices[1].u = static_cast<uint16_t>((u0 + w) * 16u);
                    batch.vertices[1].v = static_cast<uint16_t>((v0 + h) * 16u);
                    batch.vertices[1].r = batch.vertices[1].g = batch.vertices[1].b = batch.vertices[1].a = 0x80u;
                    gs.Submit(batch);
                };
                loadClut(GS_PSM_T8H);
                for (int round = 0; round < 64; ++round)
                {
                    const uint32_t topFormats[3] = {GS_PSM_T8H, GS_PSM_T4HL, GS_PSM_T4HH};
                    const uint32_t run = 1u + next() % 5u;
                    uint32_t lastX = 0u, lastY = 0u;
                    for (uint32_t k = 0; k < run; ++k)
                    {
                        const uint32_t psm = topFormats[next() % 3u];
                        if ((next() % 2u) == 0u)
                            loadClut(psm);
                        lastX = next() % 600u;
                        lastY = next() % 420u;
                        sprite(psm, lastX, lastY, 8u + next() % 24u, 8u + next() % 20u, next() % 600u, next() % 420u);
                    }
                    // Drawn alone: an RGB24 sample of its own frame reads the words through the texture buffer.
                    sprite(GS_PSM_CT24, next() % 600u, next() % 420u, 16u, 8u, lastX, lastY);
                }
                gs.Flush();
                return vram;
            };

            const std::vector<uint8_t> serial = render(1u);
            t.IsTrue(serial == render(4u), "small batches across palette loads must leave VRAM as serial drawing does");
        });

        tc.Run("GS framebuffer clears split across raster threads match a serial clear", [](TestCase &t)
        {
            // Full-frame and partial clears with and without a frame mask, in 32-, 24- and 16-bit formats,
            // between textured sprites whose sampling leaves a page in the texture buffer that a clear
            // overwrites; the next sprite samples it again.
            auto render = [](uint32_t threads)
            {
                std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
                uint32_t seed = 0xC1EA12u;
                auto next = [&seed]()
                {
                    seed = seed * 1664525u + 1013904223u;
                    return seed >> 8u;
                };
                for (uint8_t &byte : vram)
                    byte = static_cast<uint8_t>(next());

                GSCpuBackend gs;
                gs.Initialize(vram.data(), static_cast<uint32_t>(vram.size()));
                gs.SetRasterThreads(threads);
                const uint8_t formats[4] = {GS_PSM_CT32, GS_PSM_CT24, GS_PSM_CT16, GS_PSM_CT16S};
                for (int round = 0; round < 24; ++round)
                {
                    GSPrimitiveBatch batch{};
                    GSDrawState &state = batch.state;
                    auto &ctx = state.context;
                    ctx.frame.fbp = 200u;
                    ctx.frame.fbw = 10u;
                    ctx.frame.psm = GS_PSM_CT32;
                    ctx.zbuf.zbp = 400u;
                    ctx.zbuf.psm = GS_PSM_Z32;
                    ctx.scissor = {0u, 639u, 0u, 447u};
                    ctx.test = 1ull << 17u;
                    // Samples the frame the clears below write, so the texture buffer holds one of its pages.
                    ctx.tex0.tbp0 = 0u;
                    ctx.tex0.tbw = 10u;
                    ctx.tex0.psm = GS_PSM_CT32;
                    ctx.tex0.tcc = 1u;
                    ctx.tex0.tfx = 1u;
                    state.textureWidth = 1024u;
                    state.textureHeight = 512u;
                    state.prim.type = GS_PRIM_SPRITE;
                    state.prim.tme = true;
                    state.prim.fst = true;
                    batch.vertexCount = 2u;
                    const uint32_t x0 = next() % 500u, y0 = next() % 380u;
                    batch.vertices[0].x = static_cast<float>(x0);
                    batch.vertices[0].y = static_cast<float>(y0);
                    batch.vertices[1].x = static_cast<float>(x0 + 64u);
                    batch.vertices[1].y = static_cast<float>(y0 + 32u);
                    const uint32_t u0 = next() % 500u, v0 = next() % 380u;
                    batch.vertices[0].u = static_cast<uint16_t>(u0 * 16u);
                    batch.vertices[0].v = static_cast<uint16_t>(v0 * 16u);
                    batch.vertices[1].u = static_cast<uint16_t>((u0 + 64u) * 16u);
                    batch.vertices[1].v = static_cast<uint16_t>((v0 + 32u) * 16u);
                    gs.Submit(batch);

                    GSContext clear{};
                    clear.frame.fbp = 0u;
                    clear.frame.fbw = 10u;
                    clear.frame.psm = formats[next() % 4u];
                    clear.frame.fbmsk = (next() % 2u) != 0u ? (next() & 0xFF00FF0Fu) : 0u;
                    clear.fba = next() % 2u;
                    const bool full = (next() % 2u) != 0u;
                    const uint32_t cx0 = full ? 0u : next() % 300u;
                    const uint32_t cy0 = full ? 0u : next() % 200u;
                    clear.scissor = {static_cast<uint16_t>(cx0), static_cast<uint16_t>(full ? 639u : cx0 + 40u + next() % 300u),
                                     static_cast<uint16_t>(cy0), static_cast<uint16_t>(full ? 447u : cy0 + 30u + next() % 240u)};
                    gs.ClearFramebuffer(clear, next());
                }
                gs.Flush();
                return vram;
            };

            const std::vector<uint8_t> serial = render(1u);
            t.IsTrue(serial == render(4u), "clears drawn by several threads must leave VRAM as a serial clear does");
        });

        tc.Run("GS batched perspective triangles draw the same as serially, including slivers and off-screen vertices", [](TestCase &t)
        {
            // Batched triangles take the chunked path with per-row column bounds; drawn one by one they take the
            // per-pixel path. Thin slivers and vertices far outside the scissor stress the column bounds,
            // filtered STQ sampling, shading, fog and depth the chunked stages.
            auto render = [](uint32_t threads)
            {
                std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
                uint32_t seed = 0x2468ACEu;
                auto next = [&seed]()
                {
                    seed = seed * 1664525u + 1013904223u;
                    return seed >> 8u;
                };
                for (uint8_t &byte : vram)
                    byte = static_cast<uint8_t>(next());

                GSCpuBackend gs;
                gs.Initialize(vram.data(), static_cast<uint32_t>(vram.size()));
                gs.SetRasterThreads(threads);
                for (int i = 0; i < 400; ++i)
                {
                    GSPrimitiveBatch batch{};
                    GSDrawState &state = batch.state;
                    auto &ctx = state.context;
                    ctx.frame.fbp = 0u;
                    ctx.frame.fbw = 10u;
                    ctx.frame.psm = GS_PSM_CT32;
                    ctx.zbuf.zbp = 160u;
                    ctx.zbuf.psm = GS_PSM_Z16S;
                    ctx.scissor = {0u, 639u, 0u, 447u};
                    ctx.xyoffset.ofx = 2048u << 4u;
                    ctx.xyoffset.ofy = 2048u << 4u;
                    ctx.test = (static_cast<uint64_t>(1u + next() % 3u) << 17u) | (1ull << 16u);
                    ctx.alpha = 0x80ull << 32u | 0x44u;
                    ctx.clamp = next() % 2u;
                    ctx.tex0.tbp0 = 11000u;
                    ctx.tex0.tbw = 2u;
                    ctx.tex0.psm = GS_PSM_CT32;
                    ctx.tex0.tcc = 1u;
                    ctx.tex0.tfx = static_cast<uint8_t>(next() % 4u);
                    state.textureWidth = 128u;
                    state.textureHeight = 128u;
                    state.linearFilter = (next() % 2u) != 0u;
                    state.prim.type = GS_PRIM_TRIANGLE;
                    state.prim.tme = true;
                    state.prim.fst = (next() % 4u) == 0u;
                    state.prim.iip = (next() % 2u) != 0u;
                    state.prim.abe = (next() % 2u) != 0u;
                    state.prim.fge = (next() % 3u) == 0u;
                    batch.vertexCount = 3u;
                    const bool sliver = (next() % 4u) == 0u;
                    for (int v = 0; v < 3; ++v)
                    {
                        GSVertex &vertex = batch.vertices[static_cast<size_t>(v)];
                        // Mostly on screen, sometimes hundreds of pixels outside it.
                        const float spread = (next() % 5u) == 0u ? 1600.0f : 700.0f;
                        vertex.x = 2048.0f - 200.0f + static_cast<float>(next() % 1000u) / 1000.0f * spread + static_cast<float>(next() % 16u) / 16.0f;
                        vertex.y = 2048.0f - 150.0f + static_cast<float>(next() % 1000u) / 1000.0f * spread * 0.7f;
                        if (sliver && v == 2)
                        {
                            vertex.x = batch.vertices[0].x + static_cast<float>(next() % 3u) * 0.37f;
                            vertex.y = batch.vertices[1].y + 0.5f;
                        }
                        vertex.z = static_cast<double>(next() % 0xFFFFu);
                        vertex.r = static_cast<uint8_t>(next());
                        vertex.g = static_cast<uint8_t>(next());
                        vertex.b = static_cast<uint8_t>(next());
                        vertex.a = static_cast<uint8_t>(next());
                        vertex.fog = static_cast<uint8_t>(next());
                        vertex.q = 0.5f + static_cast<float>(next() % 1000u) / 500.0f;
                        vertex.s = static_cast<float>(next() % 1000u) / 500.0f * vertex.q;
                        vertex.t = static_cast<float>(next() % 1000u) / 500.0f * vertex.q;
                        vertex.u = static_cast<uint16_t>(next() % (128u * 16u));
                        vertex.v = static_cast<uint16_t>(next() % (128u * 16u));
                    }
                    gs.Submit(batch);
                }
                gs.Flush();
                return vram;
            };

            const std::vector<uint8_t> serial = render(1u);
            t.IsTrue(serial == render(4u), "batched triangles must draw exactly what serial drawing does");
        });

        tc.Run("GS runs of self-sampling RGB24 primitives batched together draw the same in parallel", [](TestCase &t)
        {
            // Runs of overlapping T8H/T4HL/T4HH sprites and triangles that sample the top byte of the RGB24
            // frame they draw into, mixed with ordinary textured primitives and palette loads from VRAM, and
            // ended by an RGB24 read of the sampled texels that shows which page the texture buffer holds.
            auto render = [](uint32_t threads, bool async)
            {
                std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
                uint32_t seed = 0x13579BDu;
                auto next = [&seed]()
                {
                    seed = seed * 1664525u + 1013904223u;
                    return seed >> 8u;
                };
                for (uint8_t &byte : vram)
                    byte = static_cast<uint8_t>(next());

                GSCpuBackend gs;
                gs.Initialize(vram.data(), static_cast<uint32_t>(vram.size()));
                gs.SetRasterThreads(threads);
                gs.SetAsync(async);
                auto loadClut = [&](uint32_t psm)
                {
                    GSTex0Reg clutTex{};
                    clutTex.psm = static_cast<uint8_t>(psm);
                    clutTex.cpsm = GS_PSM_CT32;
                    clutTex.cbp = 13000u + (next() % 4u) * 64u;
                    clutTex.cld = 1u;
                    gs.LoadClut(clutTex, GSTexClutReg{});
                };
                loadClut(GS_PSM_T8H);

                auto baseState = [&](GSPrimitiveBatch &batch)
                {
                    GSDrawState &state = batch.state;
                    auto &ctx = state.context;
                    ctx.frame.fbp = 0u;
                    ctx.frame.fbw = 10u;
                    ctx.frame.psm = GS_PSM_CT24;
                    ctx.zbuf.zbp = 160u;
                    ctx.zbuf.psm = GS_PSM_Z24;
                    ctx.zbuf.zmask = (next() % 3u) == 0u;
                    ctx.scissor = {0u, 639u, 0u, 447u};
                    ctx.test = (static_cast<uint64_t>(1u + next() % 3u) << 17u) | (1ull << 16u);
                    ctx.alpha = 0x80ull << 32u | 0x44u;
                    ctx.tex0.tbw = 10u;
                    ctx.tex0.tcc = 1u;
                    ctx.tex0.cpsm = GS_PSM_CT32;
                    state.textureWidth = 1024u;
                    state.textureHeight = 512u;
                    state.prim.tme = true;
                    state.prim.fst = true;
                };
                auto setVertices = [&](GSPrimitiveBatch &batch, bool sprite, uint32_t x0, uint32_t y0, uint32_t w, uint32_t h,
                                       uint32_t u0, uint32_t v0)
                {
                    batch.state.prim.type = sprite ? GS_PRIM_SPRITE : GS_PRIM_TRIANGLE;
                    batch.vertexCount = sprite ? 2u : 3u;
                    const uint32_t xs[3] = {x0, x0 + w, sprite ? 0u : x0};
                    const uint32_t ys[3] = {y0, y0 + h, sprite ? 0u : y0 + h};
                    const uint32_t us[3] = {u0, u0 + w, u0};
                    const uint32_t vs[3] = {v0, v0 + h, v0 + h};
                    for (int v = 0; v < 3; ++v)
                    {
                        GSVertex &vertex = batch.vertices[static_cast<size_t>(v)];
                        vertex.x = static_cast<float>(sprite || v != 1 ? xs[v] : x0 + w);
                        vertex.y = static_cast<float>(sprite || v != 1 ? ys[v] : y0);
                        vertex.z = static_cast<double>(next() % 0xFFFFFFu);
                        vertex.r = static_cast<uint8_t>(next());
                        vertex.g = static_cast<uint8_t>(next());
                        vertex.b = static_cast<uint8_t>(next());
                        vertex.a = static_cast<uint8_t>(next());
                        vertex.u = static_cast<uint16_t>(us[v] * 16u);
                        vertex.v = static_cast<uint16_t>(vs[v] * 16u);
                    }
                };

                for (int round = 0; round < 48; ++round)
                {
                    const uint32_t blockOffset = (next() % 3u) * 32u * 10u;
                    const uint32_t topFormats[3] = {GS_PSM_T8H, GS_PSM_T4HL, GS_PSM_T4HH};
                    const uint32_t run = 1u + next() % 8u;
                    // The texel each run samples last, which is on the page the texture buffer ends on.
                    uint32_t lastU = 0u, lastV = 0u;
                    auto drawAlias = [&](uint32_t texturePsm, bool sprite, uint32_t x0, uint32_t y0, uint32_t w, uint32_t h,
                                         uint32_t u0, uint32_t v0, bool linear)
                    {
                        GSPrimitiveBatch alias{};
                        baseState(alias);
                        alias.state.prim.abe = (next() % 2u) != 0u;
                        alias.state.prim.iip = (next() % 2u) != 0u;
                        alias.state.linearFilter = linear;
                        alias.state.context.tex0.psm = static_cast<uint8_t>(texturePsm);
                        alias.state.context.tex0.tbp0 = blockOffset;
                        alias.state.context.tex0.tfx = static_cast<uint8_t>(next() % 2u);
                        setVertices(alias, sprite, x0, y0, w, h, u0, v0);
                        gs.Submit(alias);
                        // Sprites end bottom right; these triangles end on their bottom-left corner.
                        lastU = sprite ? u0 + w - 1u : u0;
                        lastV = v0 + h - 1u;
                    };
                    uint32_t texturePsm = GS_PSM_T8H;
                    for (uint32_t k = 0; k < run; ++k)
                    {
                        texturePsm = topFormats[next() % 3u];
                        if ((next() % 3u) == 0u)
                            loadClut(texturePsm);
                        if ((next() % 4u) == 0u)
                        {
                            // An ordinary primitive sampling a texture far from the frame joins the run.
                            GSPrimitiveBatch plain{};
                            baseState(plain);
                            plain.state.context.tex0.psm = GS_PSM_CT32;
                            plain.state.context.tex0.tbp0 = 11000u;
                            plain.state.context.tex0.tbw = 2u;
                            plain.state.textureWidth = 128u;
                            plain.state.textureHeight = 128u;
                            plain.state.prim.abe = true;
                            setVertices(plain, (next() % 2u) != 0u, next() % 500u, next() % 380u, 64u + next() % 64u,
                                        64u + next() % 32u, next() % 60u, next() % 60u);
                            gs.Submit(plain);
                        }
                        const uint32_t x0 = next() % 500u;
                        const uint32_t y0 = next() % 380u;
                        const uint32_t w = 64u + next() % 120u;
                        const uint32_t h = 64u + next() % 60u;
                        const bool overlay = (next() % 3u) != 0u;
                        drawAlias(texturePsm, (next() % 2u) != 0u, x0, y0, w, h, overlay ? x0 : next() % 500u, overlay ? y0 : next() % 380u,
                                  (next() % 3u) == 0u);
                    }
                    const uint32_t tileX = lastU & ~63u;
                    const uint32_t tileY = lastV & ~31u;
                    const uint32_t ending = next() % 3u;
                    if (ending == 0u)
                    {
                        // A palette load, then a sprite that samples only the page the run ended on: the load
                        // is the cache's last switch away from that page.
                        loadClut(texturePsm);
                        drawAlias(texturePsm, true, tileX + 8u, tileY + 4u, 40u, 20u, tileX + 8u, tileY + 4u, false);
                    }
                    else if (ending == 1u && tileX >= 64u)
                    {
                        // A filtered sprite across the left edge of that page, sampling one texel to the left of
                        // each pixel: the pixel on the edge reads the page to the left, then this one, and draws
                        // into this one, so the last switch happens inside a pixel.
                        drawAlias(texturePsm, true, tileX - 8u, tileY + 4u, 40u, 20u, tileX - 9u, tileY + 4u, true);
                        lastU = tileX;
                    }

                    // Copy, through RGB24, the whole page holding the texel the run sampled last (where the
                    // texture buffer ends) and one at random into a buffer of their own, one row of pages per round.
                    for (int k = 0; k < 2; ++k)
                    {
                        GSPrimitiveBatch probe{};
                        baseState(probe);
                        probe.state.prim.type = GS_PRIM_SPRITE;
                        probe.state.context.frame.fbp = 415u;
                        probe.state.context.frame.fbw = 2u;
                        probe.state.context.tex0.psm = GS_PSM_CT24;
                        probe.state.context.tex0.tbp0 = blockOffset;
                        probe.state.context.tex0.tfx = 1u;
                        probe.state.context.zbuf.zmask = true;
                        probe.state.context.test = 0x30000ull;
                        probe.state.context.scissor = {0u, 127u, 0u, 1535u};
                        probe.state.prim.abe = false;
                        probe.vertexCount = 2u;
                        const uint32_t pu = (k == 0 ? lastU : next() % 640u) & ~63u;
                        const uint32_t pv = (k == 0 ? lastV : next() % 448u) & ~31u;
                        const uint32_t px = static_cast<uint32_t>(k) * 64u;
                        const uint32_t py = static_cast<uint32_t>(round) * 32u;
                        probe.vertices[0].x = static_cast<float>(px);
                        probe.vertices[0].y = static_cast<float>(py);
                        probe.vertices[1].x = static_cast<float>(px + 64u);
                        probe.vertices[1].y = static_cast<float>(py + 32u);
                        probe.vertices[1].r = probe.vertices[1].g = probe.vertices[1].b = probe.vertices[1].a = 0x80u;
                        probe.vertices[0].u = static_cast<uint16_t>(pu * 16u);
                        probe.vertices[0].v = static_cast<uint16_t>(pv * 16u);
                        probe.vertices[1].u = static_cast<uint16_t>((pu + 64u) * 16u);
                        probe.vertices[1].v = static_cast<uint16_t>((pv + 32u) * 16u);
                        gs.Submit(probe);
                    }
                    if (round % 13 == 12)
                        gs.TextureFlush();
                }
                std::vector<uint8_t> out;
                gs.SnapshotVram(out);
                return out;
            };

            const std::vector<uint8_t> serial = render(1u, false);
            t.IsTrue(serial == render(4u, false), "batched self-sampling draws must leave VRAM and the texture buffer as serially");
            t.IsTrue(serial == render(3u, false), "any number of row ranges must leave VRAM and the texture buffer as serially");
            t.IsTrue(serial == render(4u, true), "a GS thread must leave VRAM and the texture buffer as serially");
        });

        tc.Run("GS queues a post-process copy whose texture, as declared, only wraps onto the frame and depth buffers", [](TestCase &t)
        {
            // A 640x448 copy of the offscreen buffer at page 280 onto the display buffer at page 0. The texture is declared
            // 1024x1024, so its pages as declared wrap around VRAM onto the display buffer, and the depth buffer sits on
            // the offscreen pages; the copy reads only the texels it covers and neither tests nor writes depth.
            auto copy = [](uint32_t fbp)
            {
                GSPrimitiveBatch batch{};
                GSDrawState &state = batch.state;
                state.prim.type = GS_PRIM_SPRITE;
                state.prim.tme = true;
                state.prim.fst = true;
                state.linearFilter = true;
                auto &ctx = state.context;
                ctx.frame.fbp = fbp;
                ctx.frame.fbw = 10u;
                ctx.frame.psm = GS_PSM_CT32;
                ctx.zbuf.zbp = 280u;
                ctx.zbuf.psm = GS_PSM_Z24;
                ctx.zbuf.zmask = true;
                ctx.test = (1ull << 17u) | (1ull << 16u); // ZTE, ZTST = ALWAYS
                ctx.scissor = {0u, 639u, 0u, 447u};
                ctx.tex0.tbp0 = 280u * 32u;
                ctx.tex0.tbw = 10u;
                ctx.tex0.psm = GS_PSM_CT32;
                ctx.clamp = 0x5ull; // CLAMP on both axes
                state.textureWidth = 1024u;
                state.textureHeight = 1024u;
                batch.vertexCount = 2u;
                batch.vertices[1].x = 640.0f;
                batch.vertices[1].y = 448.0f;
                batch.vertices[1].u = static_cast<uint16_t>(640u * 16u);
                batch.vertices[1].v = static_cast<uint16_t>(448u * 16u);
                return batch;
            };

            t.IsTrue(!GSCpuBackend::DrawsAlone(copy(0u)), "a clamped copy of the offscreen buffer shares no page with the frame it draws");
            t.IsTrue(!GSCpuBackend::DrawsAlone(copy(140u)), "the same copy onto the second display buffer is queued as well");

            GSPrimitiveBatch stq = copy(0u);
            stq.state.prim.fst = false;
            stq.vertices[1].s = 640.0f / 1024.0f;
            stq.vertices[1].t = 448.0f / 1024.0f;
            stq.vertices[0].q = 1.0f;
            stq.vertices[1].q = 1.0f;
            t.IsTrue(!GSCpuBackend::DrawsAlone(stq), "texture coordinates given as S,T,Q bound the texels a sprite reads as well");

            GSPrimitiveBatch repeated = copy(0u);
            repeated.state.context.clamp = 0ull;
            t.IsTrue(!GSCpuBackend::DrawsAlone(repeated),
                     "a repeating bilinear 1:1 copy never reads below its first texel, so nothing wraps onto the display buffer");

            GSPrimitiveBatch magnified = copy(0u);
            magnified.state.context.clamp = 0ull;
            magnified.vertices[1].u = static_cast<uint16_t>(320u * 16u);
            magnified.vertices[1].v = static_cast<uint16_t>(224u * 16u);
            t.IsTrue(GSCpuBackend::DrawsAlone(magnified),
                     "a repeating bilinear magnification starting at texel 0 reads the texel wrapped to the far edge, which lies on the display buffer");

            GSPrimitiveBatch inside = copy(0u);
            inside.state.context.clamp = 0ull;
            inside.vertices[0].u = static_cast<uint16_t>(100u * 16u);
            inside.vertices[0].v = static_cast<uint16_t>(100u * 16u);
            inside.vertices[1].u = static_cast<uint16_t>(740u * 16u);
            inside.vertices[1].v = static_cast<uint16_t>(548u * 16u);
            t.IsTrue(!GSCpuBackend::DrawsAlone(inside), "a repeating copy that stays clear of the texture's edges never wraps");

            GSPrimitiveBatch wide = copy(0u);
            wide.state.context.clamp = 0xAull; // REGION_CLAMP on both axes: the region may be anywhere in 1024 texels
            t.IsTrue(GSCpuBackend::DrawsAlone(wide), "region modes keep the whole declared texture, which wraps onto the display buffer");

            GSPrimitiveBatch triangle = copy(0u);
            triangle.state.prim.type = GS_PRIM_TRIANGLE;
            triangle.vertexCount = 3u;
            t.IsTrue(GSCpuBackend::DrawsAlone(triangle), "a triangle is not narrowed to its texture coordinates and keeps the declared texture");

            GSPrimitiveBatch writesDepth = copy(0u);
            writesDepth.state.context.zbuf.zmask = false;
            t.IsTrue(GSCpuBackend::DrawsAlone(writesDepth), "a copy that writes depth over the pages it reads is drawn alone");

            GSPrimitiveBatch testsDepth = copy(0u);
            testsDepth.state.context.test = (2ull << 17u) | (1ull << 16u); // ZTST = GEQUAL reads depth even with ZMSK
            t.IsTrue(GSCpuBackend::DrawsAlone(testsDepth), "a copy that reads depth from the pages it samples is drawn alone");

            t.IsTrue(GSCpuBackend::DrawsAlone(copy(280u)), "a copy onto the buffer it reads is drawn alone");
        });

        tc.Run("GS splits full-screen passes that read only their own pixel of what they write into row bands", [](TestCase &t)
        {
            // The passes a 640x448 3D scene runs over its own frame: added onto itself, halved into an offscreen buffer
            // at page 280 and blended back, all with 1024x1024 textures, which as declared wrap onto the frame.
            auto pass = [](uint32_t fbp, uint32_t texPage, uint32_t width, uint32_t u0, uint32_t u1, bool linear)
            {
                GSPrimitiveBatch batch{};
                GSDrawState &state = batch.state;
                state.prim.type = GS_PRIM_SPRITE;
                state.prim.tme = true;
                state.prim.fst = true;
                state.linearFilter = linear;
                auto &ctx = state.context;
                ctx.frame.fbp = fbp;
                ctx.frame.fbw = 10u;
                ctx.frame.psm = GS_PSM_CT32;
                ctx.zbuf.zbp = 280u;
                ctx.zbuf.psm = GS_PSM_Z24;
                ctx.zbuf.zmask = true;
                ctx.test = (1ull << 17u) | (1ull << 16u); // ZTE, ZTST = ALWAYS
                ctx.scissor = {0u, 639u, 0u, 447u};
                ctx.tex0.tbp0 = texPage * 32u;
                ctx.tex0.tbw = 10u;
                ctx.tex0.psm = GS_PSM_CT32;
                state.textureWidth = 1024u;
                state.textureHeight = 1024u;
                batch.vertexCount = 2u;
                batch.vertices[1].x = static_cast<float>(width);
                batch.vertices[1].y = 448.0f;
                batch.vertices[0].u = static_cast<uint16_t>(u0 * 16u);
                batch.vertices[1].u = static_cast<uint16_t>(u1 * 16u);
                batch.vertices[1].v = static_cast<uint16_t>(448u * 16u);
                return batch;
            };

            const GSPrimitiveBatch added = pass(140u, 140u, 640u, 0u, 640u, false);
            t.IsTrue(GSCpuBackend::DrawsAlone(added), "a pass over its own buffer is not batched with others");
            t.IsTrue(GSCpuBackend::DrawsAloneInBands(added), "a pass that adds a frame onto itself reads each pixel's own word");
            t.IsTrue(GSCpuBackend::DrawsAloneInBands(pass(140u, 140u, 640u, 0u, 640u, true)),
                     "bilinear at texel centres weighs the neighbouring pixels by nothing");
            const GSPrimitiveBatch halved = pass(280u, 140u, 320u, 0u, 640u, true);
            t.IsTrue(GSCpuBackend::DrawsAlone(halved), "as declared, the halved copy's texture runs onto the buffer it writes");
            t.IsTrue(GSCpuBackend::DrawsAloneInBands(halved), "the halved copy only weighs texels of the frame it reads");
            // Its rows stop a texel short, so as declared its filter wraps to texel row 1023, on the display buffer.
            GSPrimitiveBatch blended = pass(0u, 280u, 640u, 0u, 320u, true);
            blended.vertices[1].v = static_cast<uint16_t>(447u * 16u);
            t.IsTrue(GSCpuBackend::DrawsAlone(blended), "as declared, the offscreen texture wraps onto the display buffer");
            t.IsTrue(GSCpuBackend::DrawsAloneInBands(blended), "its far-edge column lies off the frame it writes");

            t.IsTrue(!GSCpuBackend::DrawsAloneInBands(pass(140u, 140u, 640u, 1u, 641u, false)),
                     "reading the pixel right of the one written depends on the draw order");
            t.IsTrue(!GSCpuBackend::DrawsAloneInBands(pass(140u, 140u, 640u, 0u, 320u, true)),
                     "a magnified copy of itself reads pixels other than its own");
            // The game's quarter-size blur blended back: rows 0 and 1 filter texel row 1023, which lies on rows of the
            // frame drawn later, so they are drawn first, on their own, and the rest split.
            GSPrimitiveBatch quarter = pass(0u, 280u, 640u, 0u, 160u, true);
            quarter.state.context.scissor.x1 = 635u;
            quarter.vertices[0].u = quarter.vertices[0].v = 8u;
            quarter.vertices[1].u = 2552u;
            quarter.vertices[1].v = 1784u;
            int headEnd = -1;
            t.IsTrue(GSCpuBackend::DrawsAlone(quarter), "the quarter-size blend reads the frame through the wrap");
            t.IsTrue(GSCpuBackend::DrawsAloneInBands(quarter, &headEnd), "only its first rows read what it draws");
            t.Equals(headEnd, 2, "rows 0 and 1 go first");
            headEnd = -1;
            t.IsTrue(GSCpuBackend::DrawsAloneInBands(halved, &headEnd), "the halved copy needs no rows first");
            t.Equals(headEnd, 0, "no row goes first");
            GSPrimitiveBatch wrapped = pass(0u, 280u, 640u, 0u, 320u, false);
            wrapped.vertices[0].v = static_cast<uint16_t>(576u * 16u);
            wrapped.vertices[1].v = static_cast<uint16_t>(1024u * 16u);
            t.IsTrue(!GSCpuBackend::DrawsAloneInBands(wrapped), "rows reading the frame down to the bottom stay in order");
            GSPrimitiveBatch writesDepth = pass(0u, 280u, 640u, 0u, 640u, false);
            writesDepth.state.context.zbuf.zmask = false;
            t.IsTrue(!GSCpuBackend::DrawsAloneInBands(writesDepth), "writing depth over the pages it samples keeps it in order");
        });

        tc.Run("GS passes over their own frame split into row bands leave VRAM as drawing them one at a time does", [](TestCase &t)
        {
            // Post-process passes over the frame and an offscreen buffer mixed with flat draws into both and with small
            // sprites that sample the pages the passes drew last, with and without TEXFLUSH between them.
            auto render = [](uint32_t threads, bool async)
            {
                std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
                uint32_t seed = 0x5EEDFACEu;
                auto next = [&seed]()
                {
                    seed = seed * 1664525u + 1013904223u;
                    return seed >> 8u;
                };
                for (uint8_t &byte : vram)
                    byte = static_cast<uint8_t>(next());

                GSCpuBackend gs;
                gs.Initialize(vram.data(), static_cast<uint32_t>(vram.size()));
                gs.SetRasterThreads(threads);
                gs.SetAsync(async);

                for (int i = 0; i < 90; ++i)
                {
                    GSPrimitiveBatch batch{};
                    GSDrawState &state = batch.state;
                    auto &ctx = state.context;
                    state.prim.type = GS_PRIM_SPRITE;
                    state.prim.fst = true;
                    ctx.frame.fbw = 10u;
                    ctx.frame.psm = GS_PSM_CT32;
                    ctx.zbuf.zbp = 280u;
                    ctx.zbuf.psm = GS_PSM_Z24;
                    ctx.zbuf.zmask = true;
                    ctx.test = (1ull << 17u) | (1ull << 16u); // ZTE, ZTST = ALWAYS
                    ctx.scissor = {0u, 639u, 0u, 447u};
                    ctx.alpha = 0x80ull << 32u | ((next() % 2u) != 0u ? 0x44u : 0x48u);
                    ctx.tex0.tbw = 10u;
                    ctx.tex0.psm = GS_PSM_CT32;
                    ctx.tex0.tcc = 1u;
                    ctx.tex0.tfx = static_cast<uint8_t>(next() % 2u);
                    state.textureWidth = 1024u;
                    state.textureHeight = 1024u;
                    batch.vertexCount = 2u;
                    for (GSVertex &vertex : batch.vertices)
                    {
                        vertex.r = static_cast<uint8_t>(next());
                        vertex.g = static_cast<uint8_t>(next());
                        vertex.b = static_cast<uint8_t>(next());
                        vertex.a = static_cast<uint8_t>(0x30u + next() % 0x50u);
                    }
                    auto place = [&](uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t u0, uint32_t v0, uint32_t u1, uint32_t v1)
                    {
                        batch.vertices[0].x = static_cast<float>(x);
                        batch.vertices[0].y = static_cast<float>(y);
                        batch.vertices[1].x = static_cast<float>(x + w);
                        batch.vertices[1].y = static_cast<float>(y + h);
                        batch.vertices[0].u = static_cast<uint16_t>(u0 * 16u);
                        batch.vertices[0].v = static_cast<uint16_t>(v0 * 16u);
                        batch.vertices[1].u = static_cast<uint16_t>(u1 * 16u);
                        batch.vertices[1].v = static_cast<uint16_t>(v1 * 16u);
                    };

                    const uint32_t frame = (next() % 2u) != 0u ? 0u : 140u;
                    // A texel short, a pass reads other rows than its own.
                    const uint32_t bottom = (next() % 2u) != 0u ? 448u : 447u;
                    const uint32_t kind = next() % 8u;
                    state.prim.tme = kind != 0u;
                    state.prim.abe = (next() % 2u) != 0u;
                    state.linearFilter = (next() % 2u) != 0u;
                    ctx.frame.fbp = frame;
                    ctx.tex0.tbp0 = frame * 32u;
                    switch (kind)
                    {
                    case 0u: // flat rectangles into a display buffer or the offscreen one
                        if ((next() % 2u) != 0u)
                            ctx.frame.fbp = 280u;
                        place(next() % 600u, next() % 420u, 40u, 28u, 0u, 0u, 0u, 0u);
                        break;
                    case 1u: // added onto itself
                    case 2u:
                        place(0u, 0u, 640u, 448u, 0u, 0u, 640u, bottom);
                        break;
                    case 3u: // halved into the offscreen buffer
                        state.linearFilter = true;
                        ctx.frame.fbp = 280u;
                        place(0u, 0u, 320u, 448u, 0u, 0u, 640u, bottom);
                        break;
                    case 4u: // blended back, from half size or as the game does from a quarter
                        ctx.tex0.tbp0 = 280u * 32u;
                        place(0u, 0u, 640u, 448u, 0u, 0u, 320u, bottom);
                        if ((next() % 2u) != 0u)
                        {
                            ctx.scissor.x1 = 635u;
                            // Starting a few rows down, its first rows are a partial group, which the workers take last:
                            // only drawing them first keeps them ahead of the rows they read.
                            const uint32_t top = next() % 8u;
                            place(0u, top, 640u, 448u - top, 0u, 0u, 0u, 0u);
                            batch.vertices[0].u = batch.vertices[0].v = 8u;
                            batch.vertices[1].u = 2552u;
                            batch.vertices[1].v = 1784u;
                        }
                        break;
                    case 5u: // passes that depend on the draw order and must not be split
                        place(0u, 0u, 640u, 448u, 1u, 0u, 641u, 448u);
                        break;
                    default: // small sprites sampling the bottom-right page a pass drew, into a buffer of their own
                    {
                        const uint32_t page = ((next() % 3u) == 0u ? 280u + 13u * 10u + 4u : frame + 13u * 10u + 9u);
                        ctx.frame.fbp = 440u;
                        ctx.tex0.tbp0 = page * 32u;
                        ctx.tex0.tbw = 1u;
                        state.textureWidth = 64u;
                        state.textureHeight = 32u;
                        state.linearFilter = false;
                        const uint32_t column = (next() % 8u) * 64u;
                        place(column, 0u, 64u, 32u, 0u, 0u, 64u, 32u);
                        break;
                    }
                    }
                    gs.Submit(batch);
                    if (next() % 6u == 0u)
                        gs.TextureFlush();
                }
                std::vector<uint8_t> out;
                gs.SnapshotVram(out);
                return out;
            };

            const std::vector<uint8_t> serial = render(1u, false);
            t.IsTrue(serial == render(4u, false), "banded passes must leave VRAM as drawing them one at a time does");
            t.IsTrue(serial == render(8u, false), "any number of row ranges must leave VRAM as drawing them one at a time does");
            t.IsTrue(serial == render(4u, true), "a GS thread must leave VRAM as drawing them one at a time does");
        });

        tc.Run("GS keeps primitives queued through uploads and TEXFLUSH that leave their pages alone", [](TestCase &t)
        {
            // A 640x448 frame covers pages 0-139; the textures sit at pages 300 and 301.
            constexpr size_t kFrameBytes = 140u * 8192u;
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GSCpuBackend gs;
            gs.Initialize(vram.data(), static_cast<uint32_t>(vram.size()));
            gs.SetRasterThreads(4u);

            auto sprite = [](uint32_t x, bool textured)
            {
                GSPrimitiveBatch batch{};
                GSDrawState &state = batch.state;
                state.prim.type = GS_PRIM_SPRITE;
                state.prim.tme = textured;
                state.prim.fst = true;
                auto &ctx = state.context;
                ctx.frame.fbw = 10u;
                ctx.frame.psm = GS_PSM_CT32;
                ctx.zbuf.zbp = 420u;
                ctx.zbuf.psm = GS_PSM_Z24;
                ctx.zbuf.zmask = true;
                ctx.test = (1ull << 17u) | (1ull << 16u); // ZTE, ZTST = ALWAYS
                ctx.scissor = {0u, 639u, 0u, 447u};
                ctx.tex0.tbp0 = 300u * 32u;
                ctx.tex0.tbw = 1u;
                ctx.tex0.psm = GS_PSM_CT32;
                ctx.tex0.tcc = 1u;
                ctx.tex0.tfx = 1u; // DECAL
                state.textureWidth = 64u;
                state.textureHeight = 32u;
                batch.vertexCount = 2u;
                for (GSVertex &vertex : batch.vertices)
                {
                    vertex.r = vertex.g = vertex.b = 0x40u;
                    vertex.a = 0x80u;
                }
                batch.vertices[0].x = static_cast<float>(x);
                batch.vertices[1].x = static_cast<float>(x + 16u);
                batch.vertices[1].y = 16.0f;
                batch.vertices[1].u = batch.vertices[1].v = 16u * 16u;
                return batch;
            };
            // A 64x32 CT32 rectangle starting at block `block`; a page is 32 blocks.
            auto upload = [&gs](uint32_t block, uint8_t value)
            {
                GSTransferCommand transfer{};
                transfer.bitbltbuf.dbp = block;
                transfer.bitbltbuf.dbw = 1u;
                transfer.bitbltbuf.dpsm = GS_PSM_CT32;
                transfer.trxreg.rrw = 64u;
                transfer.trxreg.rrh = 32u;
                transfer.direction = 0u;
                gs.BeginTransfer(transfer);
                const std::vector<uint8_t> data(64u * 32u * 4u, value);
                gs.UploadImage(data.data(), static_cast<uint32_t>(data.size()));
            };
            auto frameUntouched = [&vram]
            { return std::all_of(vram.begin(), vram.begin() + kFrameBytes, [](uint8_t byte)
                                 { return byte == 0u; }); };

            upload(300u * 32u, 0x5Au);
            gs.Submit(sprite(0u, false));
            upload(301u * 32u, 0x11u);
            t.IsTrue(frameUntouched(), "an upload to pages the queued primitive neither reads nor draws leaves it queued");
            gs.TextureFlush();
            t.IsTrue(frameUntouched(), "a TEXFLUSH leaves it queued too");
            gs.Submit(sprite(64u, true));
            upload(300u * 32u, 0xA5u);
            t.Equals(gs.ReadVram(GS_PSM_CT32, 0u, 10u, 64u, 0u), 0x5A5A5A5Au,
                     "an upload over a queued primitive's texture draws it first");

            // Frame page 3 holds pixels 192-255 of the first 32 rows.
            gs.Submit(sprite(192u, false));
            upload(3u * 32u, 0x22u);
            t.Equals(gs.ReadVram(GS_PSM_CT32, 0u, 10u, 192u, 0u), 0x22222222u,
                     "an upload over a queued primitive's pixels lands after them");

            // From the middle of page 300 the rectangle spills into page 301.
            upload(301u * 32u, 0x33u);
            GSPrimitiveBatch spilled = sprite(128u, true);
            spilled.state.context.tex0.tbp0 = 301u * 32u;
            gs.Submit(spilled);
            upload(300u * 32u + 16u, 0x44u);
            t.Equals(gs.ReadVram(GS_PSM_CT32, 0u, 10u, 128u, 0u), 0x33333333u,
                     "an unaligned upload that spills into a queued primitive's texture draws it first");
        });

        tc.Run("GS uploads, palette loads and TEXFLUSH between queued draws leave VRAM as doing them one at a time does", [](TestCase &t)
        {
            // Sprites into two frame buffers sample CT32 and T8 textures in pages 300-305 with palettes in pages 310 and
            // 311, while uploads rewrite those pages (mostly without a TEXFLUSH) and a few sprites draw into them.
            auto render = [](uint32_t threads, bool async)
            {
                std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
                uint32_t seed = 0x7EC5F1EDu;
                auto next = [&seed]()
                {
                    seed = seed * 1664525u + 1013904223u;
                    return seed >> 8u;
                };
                for (uint8_t &byte : vram)
                    byte = static_cast<uint8_t>(next());

                GSCpuBackend gs;
                gs.Initialize(vram.data(), static_cast<uint32_t>(vram.size()));
                gs.SetRasterThreads(threads);
                gs.SetAsync(async);

                // Uploads a random rectangle of one page, sometimes in two IMAGE packets.
                auto upload = [&gs, &next](uint32_t page, uint32_t psm)
                {
                    const bool indexed = psm == GS_PSM_T8;
                    const uint32_t width = indexed ? 128u : 64u;
                    const uint32_t height = indexed ? 64u : 32u;
                    GSTransferCommand transfer{};
                    transfer.bitbltbuf.dbp = page * 32u;
                    transfer.bitbltbuf.dbw = indexed ? 2u : 1u;
                    transfer.bitbltbuf.dpsm = static_cast<uint8_t>(psm);
                    const bool whole = (next() % 3u) != 0u;
                    transfer.trxpos.dsax = static_cast<uint16_t>(whole ? 0u : (next() % (width / 2u)) & ~7u);
                    transfer.trxpos.dsay = static_cast<uint16_t>(whole ? 0u : next() % (height / 2u));
                    transfer.trxreg.rrw = static_cast<uint16_t>(whole ? width : width / 2u);
                    transfer.trxreg.rrh = static_cast<uint16_t>(whole ? height : height / 2u);
                    transfer.direction = 0u;
                    gs.BeginTransfer(transfer);
                    std::vector<uint8_t> data(transfer.trxreg.rrw * transfer.trxreg.rrh * (indexed ? 1u : 4u));
                    for (uint8_t &byte : data)
                        byte = static_cast<uint8_t>(next());
                    const uint32_t size = static_cast<uint32_t>(data.size());
                    const uint32_t first = (next() % 4u) == 0u ? size / 2u : size;
                    gs.UploadImage(data.data(), first);
                    if (first < size)
                        gs.UploadImage(data.data() + first, size - first);
                };

                // Uploads in any format from any block, whose pages the check must find too.
                auto wildUpload = [&gs, &next]()
                {
                    static constexpr uint32_t kFormats[] = {GS_PSM_CT32, GS_PSM_CT24, GS_PSM_CT16, GS_PSM_CT16S,
                                                            GS_PSM_T8, GS_PSM_T4, GS_PSM_T8H, GS_PSM_T4HL,
                                                            GS_PSM_T4HH, GS_PSM_Z32, GS_PSM_Z24, GS_PSM_Z16,
                                                            GS_PSM_Z16S};
                    static constexpr uint32_t kBits[] = {32u, 24u, 16u, 16u, 8u, 4u, 8u, 4u, 4u, 32u, 24u, 16u, 16u};
                    const uint32_t format = next() % 13u;
                    GSTransferCommand transfer{};
                    transfer.bitbltbuf.dbp = 296u * 32u + next() % (10u * 32u);
                    transfer.bitbltbuf.dbw = static_cast<uint8_t>(1u + next() % 3u);
                    transfer.bitbltbuf.dpsm = static_cast<uint8_t>(kFormats[format]);
                    transfer.trxpos.dsax = static_cast<uint16_t>((next() % 96u) & ~7u);
                    transfer.trxpos.dsay = static_cast<uint16_t>(next() % 80u);
                    transfer.trxreg.rrw = static_cast<uint16_t>(8u + ((next() % 64u) & ~7u));
                    transfer.trxreg.rrh = static_cast<uint16_t>(1u + next() % 40u);
                    transfer.direction = 0u;
                    gs.BeginTransfer(transfer);
                    std::vector<uint8_t> data(transfer.trxreg.rrw * transfer.trxreg.rrh * kBits[format] / 8u);
                    for (uint8_t &byte : data)
                        byte = static_cast<uint8_t>(next());
                    gs.UploadImage(data.data(), static_cast<uint32_t>(data.size()));
                };

                uint32_t lastSampled = 0u;
                int forced = -1;
                for (int i = 0; i < 3000; ++i)
                {
                    const uint32_t op = next() % 16u;
                    const uint32_t slot = forced >= 0 ? static_cast<uint32_t>(forced) : next() % 6u;
                    const bool indexed = slot >= 4u;
                    if (op == 4u)
                    {
                        // The latest texture drawn with is rewritten after a TEXFLUSH and drawn with again.
                        gs.TextureFlush();
                        upload(300u + lastSampled, lastSampled >= 4u ? GS_PSM_T8 : GS_PSM_CT32);
                        forced = static_cast<int>(lastSampled);
                        continue;
                    }
                    forced = -1;
                    if (op == 0u)
                    {
                        upload(300u + slot, indexed ? GS_PSM_T8 : GS_PSM_CT32);
                        continue;
                    }
                    if (op == 1u)
                    {
                        upload(310u + next() % 2u, GS_PSM_CT32);
                        continue;
                    }
                    if (op == 2u)
                    {
                        gs.TextureFlush();
                        continue;
                    }
                    if (op == 5u)
                    {
                        wildUpload();
                        continue;
                    }

                    GSPrimitiveBatch batch{};
                    GSDrawState &state = batch.state;
                    auto &ctx = state.context;
                    state.prim.type = GS_PRIM_SPRITE;
                    state.prim.fst = true;
                    state.prim.tme = (next() % 4u) != 0u;
                    state.prim.abe = (next() % 3u) == 0u;
                    state.linearFilter = (next() % 3u) == 0u;
                    ctx.frame.fbp = (next() % 2u) != 0u ? 0u : 140u;
                    ctx.frame.fbw = 10u;
                    ctx.frame.psm = GS_PSM_CT32;
                    ctx.zbuf.zbp = 340u;
                    ctx.zbuf.psm = GS_PSM_Z24;
                    ctx.zbuf.zmask = (next() % 8u) != 0u;
                    ctx.test = (1ull << 17u) | (1ull << 16u); // ZTE, ZTST = ALWAYS
                    ctx.scissor = {0u, 639u, 0u, 447u};
                    ctx.alpha = 0x80ull << 32u | 0x44u;
                    ctx.tex0.tbp0 = (300u + slot) * 32u;
                    ctx.tex0.tbw = indexed ? 2u : 1u;
                    ctx.tex0.psm = indexed ? GS_PSM_T8 : GS_PSM_CT32;
                    ctx.tex0.tcc = 1u;
                    ctx.tex0.tfx = static_cast<uint8_t>(next() % 2u);
                    state.textureWidth = indexed ? 128u : 64u;
                    state.textureHeight = indexed ? 64u : 32u;
                    batch.vertexCount = 2u;
                    for (GSVertex &vertex : batch.vertices)
                    {
                        vertex.r = static_cast<uint8_t>(next());
                        vertex.g = static_cast<uint8_t>(next());
                        vertex.b = static_cast<uint8_t>(next());
                        vertex.a = static_cast<uint8_t>(0x30u + next() % 0x50u);
                    }
                    uint32_t width = 8u + next() % 200u;
                    uint32_t height = 8u + next() % 96u;
                    uint32_t x = next() % (640u - width);
                    uint32_t y = next() % (448u - height);
                    if (op == 3u)
                    {
                        // Into a texture page.
                        ctx.frame.fbp = 300u + next() % 6u;
                        ctx.frame.fbw = 1u;
                        ctx.zbuf.zmask = true;
                        width = 8u + next() % 32u;
                        height = 4u + next() % 16u;
                        x = next() % (64u - width);
                        y = next() % (32u - height);
                    }
                    batch.vertices[0].x = static_cast<float>(x);
                    batch.vertices[0].y = static_cast<float>(y);
                    batch.vertices[1].x = static_cast<float>(x + width);
                    batch.vertices[1].y = static_cast<float>(y + height);
                    batch.vertices[0].u = static_cast<uint16_t>((next() % state.textureWidth) * 16u);
                    batch.vertices[0].v = static_cast<uint16_t>((next() % state.textureHeight) * 16u);
                    batch.vertices[1].u = static_cast<uint16_t>(batch.vertices[0].u + width * 8u);
                    batch.vertices[1].v = static_cast<uint16_t>(batch.vertices[0].v + height * 8u);
                    if (state.prim.tme)
                        lastSampled = slot;
                    if (state.prim.tme && indexed)
                    {
                        ctx.tex0.cbp = (310u + next() % 2u) * 32u;
                        ctx.tex0.cpsm = GS_PSM_CT32;
                        ctx.tex0.cld = 1u;
                        gs.LoadClut(ctx.tex0, GSTexClutReg{});
                    }
                    gs.Submit(batch);
                }
                std::vector<uint8_t> out;
                gs.SnapshotVram(out);
                return out;
            };

            const std::vector<uint8_t> serial = render(1u, false);
            t.IsTrue(serial == render(4u, false), "queued draws must see uploads, palettes and TEXFLUSH where serial draws do");
            t.IsTrue(serial == render(8u, false), "any number of row ranges must leave VRAM as drawing them one at a time does");
            t.IsTrue(serial == render(4u, true), "a GS thread must leave VRAM as drawing them one at a time does");
        });

        tc.Run("GS bounds the texels a sprite reads by its filtering margin and by dividing S and T by Q", [](TestCase &t)
        {
            // A small sprite sampling a 128x64 texture at page 400, which is two pages wide: page 401 holds columns 64..127
            // of the first 32 rows, and pages 402 and 403 the next 32 rows. It writes depth at page zbp, so it is drawn alone
            // exactly when the texels it can read reach that page.
            auto sprite = [](uint32_t zbp, float s0, float t0, float s1, float t1, float q)
            {
                GSPrimitiveBatch batch{};
                GSDrawState &state = batch.state;
                state.prim.type = GS_PRIM_SPRITE;
                state.prim.tme = true;
                state.prim.fst = false;
                state.linearFilter = true;
                auto &ctx = state.context;
                ctx.frame.fbp = 100u;
                ctx.frame.fbw = 2u;
                ctx.frame.psm = GS_PSM_CT32;
                ctx.zbuf.zbp = zbp;
                ctx.zbuf.psm = GS_PSM_Z24;
                ctx.zbuf.zmask = false;
                ctx.test = (1ull << 17u) | (1ull << 16u); // ZTE, ZTST = ALWAYS
                ctx.scissor = {0u, 127u, 0u, 63u};
                ctx.tex0.tbp0 = 400u * 32u;
                ctx.tex0.tbw = 2u;
                ctx.tex0.psm = GS_PSM_CT32;
                ctx.clamp = 0x5ull; // CLAMP on both axes
                state.textureWidth = 128u;
                state.textureHeight = 64u;
                batch.vertexCount = 2u;
                batch.vertices[1].x = 8.0f;
                batch.vertices[1].y = 8.0f;
                batch.vertices[0].s = s0;
                batch.vertices[0].t = t0;
                batch.vertices[1].s = s1;
                batch.vertices[1].t = t1;
                batch.vertices[0].q = q;
                batch.vertices[1].q = q;
                return batch;
            };

            // Bilinear sampling at row 31.7 also reads row 32, which lies on page 402; at 30.2 it stops at row 31.
            t.IsTrue(GSCpuBackend::DrawsAlone(sprite(402u, 0.0f, 10.0f / 64.0f, 8.0f / 128.0f, 31.7f / 64.0f, 1.0f)),
                     "a bilinear sprite reaching row 31.7 reads the next row, on the page its depth writes");
            t.IsTrue(!GSCpuBackend::DrawsAlone(sprite(402u, 0.0f, 10.0f / 64.0f, 8.0f / 128.0f, 30.2f / 64.0f, 1.0f)),
                     "a bilinear sprite reaching row 30.2 stays on the first 32 rows");
            // The same along a row: 63.7 reaches column 64, on page 401.
            t.IsTrue(GSCpuBackend::DrawsAlone(sprite(401u, 10.0f / 128.0f, 10.0f / 64.0f, 63.7f / 128.0f, 12.0f / 64.0f, 1.0f)),
                     "a bilinear sprite reaching column 63.7 reads the next column, on the page its depth writes");
            t.IsTrue(!GSCpuBackend::DrawsAlone(sprite(401u, 10.0f / 128.0f, 10.0f / 64.0f, 62.2f / 128.0f, 12.0f / 64.0f, 1.0f)),
                     "a bilinear sprite reaching column 62.2 stays on the first 64 columns");
            // The same below the first coordinate: from column 64.2 a bilinear read also takes column 63, on page 400, and from
            // 65.2 it starts on page 401; likewise from row 32.2 it takes row 31 and from 33.2 it starts on page 402.
            t.IsTrue(GSCpuBackend::DrawsAlone(sprite(400u, 64.2f / 128.0f, 10.0f / 64.0f, 70.0f / 128.0f, 12.0f / 64.0f, 1.0f)),
                     "a bilinear sprite starting at column 64.2 reads the column before it, on the page its depth writes");
            t.IsTrue(!GSCpuBackend::DrawsAlone(sprite(400u, 65.2f / 128.0f, 10.0f / 64.0f, 70.0f / 128.0f, 12.0f / 64.0f, 1.0f)),
                     "a bilinear sprite starting at column 65.2 stays on the second 64 columns");
            t.IsTrue(GSCpuBackend::DrawsAlone(sprite(400u, 10.0f / 128.0f, 32.2f / 64.0f, 18.0f / 128.0f, 40.0f / 64.0f, 1.0f)),
                     "a bilinear sprite starting at row 32.2 reads the row before it, on the page its depth writes");
            t.IsTrue(!GSCpuBackend::DrawsAlone(sprite(400u, 10.0f / 128.0f, 33.2f / 64.0f, 18.0f / 128.0f, 40.0f / 64.0f, 1.0f)),
                     "a bilinear sprite starting at row 33.2 stays below the first 32 rows");
            // S and T are divided by Q: 0.1367 / 0.25 is column 70 of 128, on page 401, though 0.1367 * 128 is not.
            t.IsTrue(GSCpuBackend::DrawsAlone(sprite(401u, 0.0f, 10.0f / 64.0f * 0.25f, 70.0f / 128.0f * 0.25f, 12.0f / 64.0f * 0.25f, 0.25f)),
                     "texture coordinates are divided by Q before they select the texels a sprite reads");
            t.IsTrue(!GSCpuBackend::DrawsAlone(sprite(401u, 0.0f, 10.0f / 64.0f * 0.25f, 20.0f / 128.0f * 0.25f, 12.0f / 64.0f * 0.25f, 0.25f)),
                     "a sprite whose divided coordinates stay on the first 64 columns does not reach page 401");
            t.IsTrue(GSCpuBackend::DrawsAlone(sprite(402u, 0.0f, 10.0f / 64.0f * 0.25f, 8.0f / 128.0f * 0.25f, 40.0f / 64.0f * 0.25f, 0.25f)),
                     "T is divided by Q as well: row 40 lies on page 402 though 0.156 * 64 does not");
            // Either vertex may hold the far corner.
            t.IsTrue(GSCpuBackend::DrawsAlone(sprite(401u, 70.0f / 128.0f * 0.25f, 12.0f / 64.0f * 0.25f, 0.0f, 10.0f / 64.0f * 0.25f, 0.25f)),
                     "S of the first vertex is divided by its Q when it holds the far column");
            t.IsTrue(GSCpuBackend::DrawsAlone(sprite(402u, 8.0f / 128.0f * 0.25f, 40.0f / 64.0f * 0.25f, 0.0f, 10.0f / 64.0f * 0.25f, 0.25f)),
                     "T of the first vertex is divided by its Q when it holds the far row");

            // Clamping holds a read past the end on the last texel: of 33 rows, row 32 alone is on page 402.
            GSPrimitiveBatch pastEnd = sprite(402u, 0.0f, 10.0f / 33.0f, 8.0f / 128.0f, 40.0f / 33.0f, 1.0f);
            pastEnd.state.textureHeight = 33u;
            t.IsTrue(GSCpuBackend::DrawsAlone(pastEnd), "a clamped sprite reading past the last row reads that row");

            // Repeating: a range past the far edge wraps back onto the first columns, which are on page 400; one that stays
            // inside reads only the columns it covers.
            GSPrimitiveBatch wraps = sprite(400u, 70.0f / 128.0f, 10.0f / 64.0f, 140.0f / 128.0f, 12.0f / 64.0f, 1.0f);
            wraps.state.context.clamp = 0ull;
            t.IsTrue(GSCpuBackend::DrawsAlone(wraps), "a repeating sprite running past the far edge reads the columns it wraps onto");
            GSPrimitiveBatch stays = sprite(400u, 70.0f / 128.0f, 10.0f / 64.0f, 120.0f / 128.0f, 12.0f / 64.0f, 1.0f);
            stays.state.context.clamp = 0ull;
            t.IsTrue(!GSCpuBackend::DrawsAlone(stays), "a repeating sprite that stays inside the texture reads only the columns it covers");
        });

        tc.Run("GS bounds the texels an FST sprite reads by how far its coordinates move per pixel", [](TestCase &t)
        {
            // A 128x64 texture at page 400 (page 401 holds columns 64..127 of the first 32 rows) sampled by a sprite two rows
            // high whose whole-texel coordinates run from column u0 to u1 across w pixels, drawing depth at page 400.
            auto sprite = [](bool linear, uint32_t u0, uint32_t u1, uint32_t w)
            {
                GSPrimitiveBatch batch{};
                GSDrawState &state = batch.state;
                state.prim.type = GS_PRIM_SPRITE;
                state.prim.tme = true;
                state.prim.fst = true;
                state.linearFilter = linear;
                auto &ctx = state.context;
                ctx.frame.fbp = 100u;
                ctx.frame.fbw = 2u;
                ctx.frame.psm = GS_PSM_CT32;
                ctx.zbuf.zbp = 400u;
                ctx.zbuf.psm = GS_PSM_Z24;
                ctx.zbuf.zmask = false;
                ctx.test = (1ull << 17u) | (1ull << 16u); // ZTE, ZTST = ALWAYS
                ctx.scissor = {0u, 127u, 0u, 63u};
                ctx.tex0.tbp0 = 400u * 32u;
                ctx.tex0.tbw = 2u;
                ctx.tex0.psm = GS_PSM_CT32;
                ctx.clamp = 0x5ull; // CLAMP on both axes
                state.textureWidth = 128u;
                state.textureHeight = 64u;
                batch.vertexCount = 2u;
                batch.vertices[1].x = static_cast<float>(w);
                batch.vertices[1].y = 2.0f;
                batch.vertices[0].u = static_cast<uint16_t>(u0 * 16u);
                batch.vertices[0].v = static_cast<uint16_t>(10u * 16u);
                batch.vertices[1].u = static_cast<uint16_t>(u1 * 16u);
                batch.vertices[1].v = static_cast<uint16_t>(12u * 16u);
                return batch;
            };
            auto onPage401 = [&sprite](bool linear, uint32_t u0, uint32_t u1, uint32_t w)
            {
                GSPrimitiveBatch batch = sprite(linear, u0, u1, w);
                batch.state.context.zbuf.zbp = 401u;
                return batch;
            };

            // One texel a pixel: the last pixel's bilinear read includes the texel at the last coordinate, column 64.
            t.IsTrue(GSCpuBackend::DrawsAlone(onPage401(true, 10u, 64u, 54u)),
                     "a bilinear 1:1 sprite reads the texel at its last coordinate, which lies on the page its depth writes");
            t.IsTrue(!GSCpuBackend::DrawsAlone(onPage401(true, 10u, 63u, 53u)),
                     "a bilinear 1:1 sprite ending at column 63 stays on the first 64 columns");
            // Magnified, the first pixel reads the texel before the first coordinate, column 63 here; 1:1 it never does.
            t.IsTrue(GSCpuBackend::DrawsAlone(sprite(true, 64u, 70u, 14u)),
                     "a magnified bilinear sprite reads the texel below its first coordinate, which lies on the page its depth writes");
            t.IsTrue(!GSCpuBackend::DrawsAlone(sprite(true, 64u, 118u, 54u)),
                     "a bilinear 1:1 sprite never reads below its first coordinate");
            t.IsTrue(!GSCpuBackend::DrawsAlone(sprite(false, 64u, 70u, 14u)),
                     "nearest sampling never reads below the first coordinate, magnified or not");
            // Just under a texel a pixel is not known to stay above the first coordinate, so the margin below it is kept.
            t.IsTrue(GSCpuBackend::DrawsAlone(sprite(true, 64u, 118u, 55u)),
                     "less than a texel a pixel keeps the margin below the first coordinate");
            // Minified, the first pixel stays above the first coordinate.
            t.IsTrue(!GSCpuBackend::DrawsAlone(sprite(true, 64u, 126u, 31u)),
                     "more than a texel a pixel never reads below the first coordinate");
            // The same down a column: two rows high, from row 30 to row 32, a bilinear 1:1 sprite reads row 32 at its last
            // coordinate, which is on page 402 (rows 32..63 of the first 64 columns) where its depth is drawn; ending on row 31
            // it stays on page 400.
            GSPrimitiveBatch rowDown = sprite(true, 10u, 20u, 10u);
            rowDown.vertices[0].v = static_cast<uint16_t>(30u * 16u);
            rowDown.vertices[1].v = static_cast<uint16_t>(32u * 16u);
            rowDown.state.context.zbuf.zbp = 402u;
            t.IsTrue(GSCpuBackend::DrawsAlone(rowDown),
                     "a bilinear 1:1 sprite reads the row at its last coordinate, which lies on the page its depth writes");
            GSPrimitiveBatch rowStays = rowDown;
            rowStays.vertices[0].v = static_cast<uint16_t>(29u * 16u);
            rowStays.vertices[1].v = static_cast<uint16_t>(31u * 16u);
            t.IsTrue(!GSCpuBackend::DrawsAlone(rowStays), "a bilinear 1:1 sprite ending on row 31 stays on the first 32 rows");
        });

        tc.Run("GS queues draws whose depth or colour is never touched even when the two buffers share pages", [](TestCase &t)
        {
            auto fill = []()
            {
                GSPrimitiveBatch batch{};
                GSDrawState &state = batch.state;
                state.prim.type = GS_PRIM_SPRITE;
                auto &ctx = state.context;
                ctx.frame.fbp = 280u;
                ctx.frame.fbw = 10u;
                ctx.frame.psm = GS_PSM_CT24;
                ctx.zbuf.zbp = 280u;
                ctx.zbuf.psm = GS_PSM_Z24;
                ctx.zbuf.zmask = true;
                ctx.test = (1ull << 17u) | (1ull << 16u); // ZTE, ZTST = ALWAYS
                ctx.scissor = {0u, 639u, 0u, 447u};
                batch.vertexCount = 2u;
                batch.vertices[1].x = 640.0f;
                batch.vertices[1].y = 448.0f;
                return batch;
            };
            constexpr uint64_t kZte = 1ull << 16u;
            constexpr uint64_t kAlphaNever = 1ull; // ATE with ATST = NEVER
            constexpr uint64_t kDate = 1ull << 14u;

            t.IsTrue(!GSCpuBackend::DrawsAlone(fill()), "a colour draw that neither tests nor writes depth may share pages with the depth buffer");

            GSPrimitiveBatch writesBoth = fill();
            writesBoth.state.context.zbuf.zmask = false;
            t.IsTrue(GSCpuBackend::DrawsAlone(writesBoth), "colour and depth written to the same pages are drawn alone");

            GSPrimitiveBatch testsDepth = fill();
            testsDepth.state.context.test = (2ull << 17u) | kZte; // GEQUAL reads depth
            t.IsTrue(GSCpuBackend::DrawsAlone(testsDepth), "a depth test reads the depth buffer, whose pages the colour draw writes");

            GSPrimitiveBatch depthOnly = fill();
            depthOnly.state.context.zbuf.zmask = false;
            depthOnly.state.context.test = kAlphaNever | (2ull << 12u) | (3ull << 17u) | kZte; // AFAIL = ZB_ONLY
            t.IsTrue(!GSCpuBackend::DrawsAlone(depthOnly), "a draw whose alpha test never passes and only updates depth never writes colour");

            GSPrimitiveBatch keep = depthOnly;
            keep.state.context.test = kAlphaNever | (0ull << 12u) | (3ull << 17u) | kZte; // AFAIL = KEEP
            t.IsTrue(!GSCpuBackend::DrawsAlone(keep), "a draw whose alpha test never passes and keeps everything never writes colour");

            GSPrimitiveBatch readsDestinationAlpha = depthOnly;
            readsDestinationAlpha.state.context.test |= kDate;
            t.IsTrue(GSCpuBackend::DrawsAlone(readsDestinationAlpha), "a destination alpha test reads the frame, which shares pages with the depth it writes");

            GSPrimitiveBatch framebufferOnly = depthOnly;
            framebufferOnly.state.context.test = kAlphaNever | (1ull << 12u) | (3ull << 17u) | kZte; // AFAIL = FB_ONLY
            t.IsTrue(GSCpuBackend::DrawsAlone(framebufferOnly), "a failing alpha test that updates the frame still writes colour into the shared pages");

            GSPrimitiveBatch passes = depthOnly;
            passes.state.context.test = (3ull << 17u) | kZte | 1ull | (1ull << 1u); // ATE with ATST = ALWAYS
            t.IsTrue(GSCpuBackend::DrawsAlone(passes), "an alpha test that can pass writes colour");
        });

        tc.Run("GS sizes the pages a draw touches by what it covers, not by its scissor", [](TestCase &t)
        {
            // A 32x448 strip that clears depth and alpha, under a scissor of the whole drawing area.
            auto strip = [](uint32_t zbp)
            {
                GSPrimitiveBatch batch{};
                GSDrawState &state = batch.state;
                state.prim.type = GS_PRIM_SPRITE;
                auto &ctx = state.context;
                ctx.frame.fbp = 0u;
                ctx.frame.fbw = 10u;
                ctx.frame.psm = GS_PSM_CT32;
                ctx.frame.fbmsk = 0x00FFFFFFu;
                ctx.zbuf.zbp = zbp;
                ctx.zbuf.psm = GS_PSM_Z24;
                ctx.zbuf.zmask = false;
                ctx.test = (1ull << 17u) | (1ull << 16u); // ZTE, ZTST = ALWAYS
                ctx.scissor = {0u, 2047u, 0u, 2047u};
                batch.vertexCount = 2u;
                batch.vertices[1].x = 32.0f;
                batch.vertices[1].y = 448.0f;
                return batch;
            };
            t.IsTrue(!GSCpuBackend::DrawsAlone(strip(280u)), "a strip well clear of the depth buffer is queued whatever its scissor");
            t.IsTrue(GSCpuBackend::DrawsAlone(strip(60u)), "a strip whose colour pages meet its depth pages is drawn alone");
            GSPrimitiveBatch tight = strip(280u);
            tight.state.context.scissor = {0u, 639u, 0u, 447u};
            t.IsTrue(!GSCpuBackend::DrawsAlone(tight), "the same strip under a screen-sized scissor is queued too");
            // 448 rows are exactly 14 pages of 32 rows: the colour pages of a strip on the second display buffer end at page
            // 270, and the page where the depth buffer begins (280) is only reached by a pixel below the last row.
            GSPrimitiveBatch pageEdge = strip(280u);
            pageEdge.state.context.frame.fbp = 140u;
            t.IsTrue(!GSCpuBackend::DrawsAlone(pageEdge),
                     "a strip ending on the last row of a page does not reach the page below, where the depth buffer begins");
            // Likewise 64 columns are exactly one page wide: the page to the right of the colour page holds the depth.
            GSPrimitiveBatch columnEdge = strip(101u);
            columnEdge.state.context.frame.fbp = 100u;
            columnEdge.state.context.frame.fbw = 2u;
            columnEdge.vertices[1].x = 64.0f;
            columnEdge.vertices[1].y = 32.0f;
            t.IsTrue(!GSCpuBackend::DrawsAlone(columnEdge),
                     "a sprite ending on the last column of a page does not reach the page to its right");
            // One more column or row does reach the next page, where the depth buffer begins.
            GSPrimitiveBatch columnPast = columnEdge;
            columnPast.vertices[1].x = 65.0f;
            t.IsTrue(GSCpuBackend::DrawsAlone(columnPast), "a sprite one column into the next page meets the depth buffer that begins there");
            GSPrimitiveBatch rowPast = strip(10u);
            rowPast.vertices[1].y = 33.0f;
            t.IsTrue(GSCpuBackend::DrawsAlone(rowPast), "a strip one row into the second page row meets the depth buffer that begins there");

            // Where a sprite starts matters as much as where it ends. Take two pages across (fbw = 2): the colour of the
            // first page row is pages 100 and 101 (columns 0..63 and 64..127) and that of the second 102 and 103, and the
            // depth of the same pixels lies the same distance on from its own base.
            auto box = [&strip](uint32_t zbp, float x0, float y0, float x1, float y1)
            {
                GSPrimitiveBatch batch = strip(zbp);
                batch.state.context.frame.fbp = 100u;
                batch.state.context.frame.fbw = 2u;
                batch.vertices[0].x = x0;
                batch.vertices[0].y = y0;
                batch.vertices[1].x = x1;
                batch.vertices[1].y = y1;
                return batch;
            };
            // Columns 63 and 64: the colour of 64 is page 101, which is also where the depth of 63 is (zbp 101).
            t.IsTrue(GSCpuBackend::DrawsAlone(box(101u, 63.0f, 0.0f, 65.0f, 32.0f)),
                     "a sprite that starts on the last column of a page counts that column too");
            // Rows 31 and 32: the colour of 31 is page 100, which is also where the depth of 32 is (zbp 98, two pages a row).
            t.IsTrue(GSCpuBackend::DrawsAlone(box(98u, 0.0f, 31.0f, 64.0f, 33.0f)),
                     "a sprite that starts on the last row of a page row counts that row too");
            // From the first column or row of a page, nothing before it is touched: the colour of columns 64 and 65 is page 101
            // and the depth of the same columns page 100 (zbp 99); the colour of rows 32..39 is page 102 and their depth page 100.
            t.IsTrue(!GSCpuBackend::DrawsAlone(box(99u, 64.0f, 0.0f, 66.0f, 32.0f)),
                     "a sprite starting on the first column of a page does not reach the page to its left");
            t.IsTrue(!GSCpuBackend::DrawsAlone(box(98u, 0.0f, 32.0f, 64.0f, 40.0f)),
                     "a sprite starting on the first row of a page row does not reach the page row above");
            // The order of the two vertices does not matter.
            t.IsTrue(GSCpuBackend::DrawsAlone(box(101u, 65.0f, 0.0f, 63.0f, 32.0f)),
                     "a sprite whose vertices run right to left covers the same columns");
            t.IsTrue(GSCpuBackend::DrawsAlone(box(98u, 0.0f, 33.0f, 64.0f, 31.0f)),
                     "a sprite whose vertices run bottom to top covers the same rows");
            // The drawing offset comes off both vertices before the pixels are known: with an offset of 8, vertices at columns
            // 71 and 73 and rows 8 and 40 cover columns 63..64 and rows 0..31, as the box above; and rows 8 to 40 cover
            // exactly one page row, leaving the page row below, where the depth would meet the colour, alone.
            GSPrimitiveBatch shiftedColumns = box(101u, 71.0f, 8.0f, 73.0f, 40.0f);
            shiftedColumns.state.context.xyoffset.ofx = 8u << 4u;
            shiftedColumns.state.context.xyoffset.ofy = 8u << 4u;
            t.IsTrue(GSCpuBackend::DrawsAlone(shiftedColumns), "the drawing offset comes off the first vertex before the columns are found");
            GSPrimitiveBatch shiftedRows = box(98u, 0.0f, 8.0f, 64.0f, 40.0f);
            shiftedRows.state.context.xyoffset.ofx = 0u;
            shiftedRows.state.context.xyoffset.ofy = 8u << 4u;
            t.IsTrue(!GSCpuBackend::DrawsAlone(shiftedRows), "the drawing offset comes off the last vertex before the rows are found");
            // A sprite whose vertices coincide still covers a pixel, on a page that its depth shares; on the first column or
            // row of a page it must not be taken for an empty box that ends before it starts.
            t.IsTrue(GSCpuBackend::DrawsAlone(box(100u, 10.0f, 10.0f, 10.0f, 10.0f)), "a sprite with no extent still covers one pixel");
            t.IsTrue(GSCpuBackend::DrawsAlone(box(100u, 64.0f, 10.0f, 64.0f, 10.0f)),
                     "a sprite with no extent still covers one pixel on the first column of its page");
            GSPrimitiveBatch oneWide = box(100u, 10.0f, 32.0f, 10.0f, 32.0f);
            oneWide.state.context.frame.fbw = 1u; // pages one above the other: an empty box would end a whole page early
            t.IsTrue(GSCpuBackend::DrawsAlone(oneWide),
                     "a sprite with no extent still covers one pixel on the first row of its page row");
        });

        tc.Run("GS post-process style draws over aliased buffers draw the same queued as one at a time", [](TestCase &t)
        {
            // An offscreen buffer at page 280 is drawn and then copied onto the display buffers by sprites whose texture is
            // declared 1024x1024 and whose depth buffer sits on the offscreen pages, while strips clear colour and depth
            // under a scissor far larger than the screen and depth-free draws alias their own buffers. Which of these are
            // queued together depends on page sets narrowed from each primitive's box, texture coordinates and depth and
            // alpha tests; whatever is queued must draw what SetRasterThreads(1), which draws every primitive at once, leaves.
            auto render = [](uint32_t threads, bool async)
            {
                std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
                uint32_t seed = 0xB011F00Du;
                auto next = [&seed]()
                {
                    seed = seed * 1664525u + 1013904223u;
                    return seed >> 8u;
                };
                for (uint8_t &byte : vram)
                    byte = static_cast<uint8_t>(next());

                std::vector<uint32_t> readback;
                GSCpuBackend gs;
                gs.Initialize(vram.data(), static_cast<uint32_t>(vram.size()));
                gs.SetRasterThreads(threads);
                gs.SetAsync(async);

                for (int i = 0; i < 240; ++i)
                {
                    GSPrimitiveBatch batch{};
                    GSDrawState &state = batch.state;
                    auto &ctx = state.context;
                    state.prim.type = GS_PRIM_SPRITE;
                    state.prim.abe = (next() % 3u) == 0u;
                    ctx.frame.fbw = 10u;
                    ctx.frame.psm = GS_PSM_CT32;
                    ctx.zbuf.psm = GS_PSM_Z24;
                    ctx.zbuf.zmask = true;
                    ctx.test = (1ull << 17u) | (1ull << 16u); // ZTE, ZTST = ALWAYS
                    ctx.scissor = {0u, 639u, 0u, 447u};
                    ctx.alpha = 0x80ull << 32u | ((next() % 2u) != 0u ? 0x44u : 0x48u);
                    ctx.tex0.tcc = 1u;
                    ctx.tex0.tfx = static_cast<uint8_t>(next() % 2u);
                    ctx.tex0.tbw = 10u;
                    ctx.tex0.psm = GS_PSM_CT32;
                    ctx.tex0.tbp0 = 280u * 32u;
                    state.textureWidth = 1024u;
                    state.textureHeight = 1024u;
                    state.linearFilter = (next() % 2u) != 0u;
                    state.prim.fst = (next() % 2u) != 0u;
                    batch.vertexCount = 2u;

                    const bool big = (next() % 14u) == 0u;
                    const uint32_t w = big ? 640u : 8u + next() % 120u;
                    const uint32_t h = big ? 448u : 8u + next() % 100u;
                    const uint32_t x = big ? 0u : next() % (640u - w + 1u);
                    const uint32_t y = big ? 0u : next() % (448u - h + 1u);
                    auto setBox = [&batch](uint32_t bx, uint32_t by, uint32_t bw, uint32_t bh)
                    {
                        batch.vertices[0].x = static_cast<float>(bx);
                        batch.vertices[0].y = static_cast<float>(by);
                        batch.vertices[1].x = static_cast<float>(bx + bw);
                        batch.vertices[1].y = static_cast<float>(by + bh);
                    };
                    auto setSource = [&batch](uint32_t sx, uint32_t sy, uint32_t sw, uint32_t sh, bool flip)
                    {
                        uint32_t u0 = sx, v0 = sy, u1 = sx + sw, v1 = sy + sh;
                        if (flip)
                            std::swap(u0, u1);
                        GSVertex &a = batch.vertices[0];
                        GSVertex &b = batch.vertices[1];
                        a.u = static_cast<uint16_t>(u0 * 16u);
                        a.v = static_cast<uint16_t>(v0 * 16u);
                        b.u = static_cast<uint16_t>(u1 * 16u);
                        b.v = static_cast<uint16_t>(v1 * 16u);
                        a.s = static_cast<float>(u0) / 1024.0f;
                        a.t = static_cast<float>(v0) / 1024.0f;
                        b.s = static_cast<float>(u1) / 1024.0f;
                        b.t = static_cast<float>(v1) / 1024.0f;
                        a.q = 1.0f;
                        b.q = 1.0f;
                    };

                    const uint32_t kind = next() % 10u;
                    switch (kind)
                    {
                    case 0u: // flat draws into the offscreen buffer
                    case 1u:
                        ctx.frame.fbp = 280u;
                        ctx.frame.psm = kind == 0u ? GS_PSM_CT24 : GS_PSM_CT32;
                        ctx.zbuf.zbp = 420u;
                        setBox(x, y, w, h);
                        break;
                    case 2u: // post-process copies of the offscreen buffer onto a display buffer
                    case 3u:
                    case 4u:
                    {
                        const uint32_t target = next() % 2u;
                        const uint32_t depthAt = next() % 2u;
                        const uint32_t wrap = next() % 3u;
                        const bool magnify = (next() % 3u) == 0u;
                        const bool flip = (next() % 5u) == 0u;
                        const uint32_t sw = magnify ? std::max<uint32_t>(w / 2u, 1u) : w;
                        const uint32_t sh = magnify ? std::max<uint32_t>(h / 2u, 1u) : h;
                        const uint32_t sx = next() % (640u - sw + 1u);
                        const uint32_t sy = next() % (448u - sh + 1u);
                        state.prim.tme = true;
                        ctx.frame.fbp = target != 0u ? 0u : 140u;
                        ctx.zbuf.zbp = depthAt != 0u ? 280u : 420u;
                        ctx.clamp = wrap == 0u ? 0ull : 0x5ull;
                        setBox(x, y, w, h);
                        setSource(sx, sy, sw, sh, flip);
                        break;
                    }
                    case 5u: // draws that alias their own buffers: colour with no depth, or depth with no colour
                        ctx.frame.fbp = 280u;
                        ctx.frame.psm = GS_PSM_CT24;
                        ctx.zbuf.zbp = 280u;
                        if ((next() % 2u) != 0u)
                        {
                            ctx.zbuf.zmask = false;
                            ctx.test = 1ull | (2ull << 12u) | (3ull << 17u) | (1ull << 16u); // ATE NEVER, AFAIL = ZB_ONLY, ZTST = GREATER
                        }
                        setBox(x, y, w, h);
                        break;
                    case 6u: // 32-pixel strips clearing depth and alpha under a scissor of the whole drawing area
                    {
                        const uint32_t target = next() % 2u;
                        const uint32_t column = next() % 20u;
                        const uint32_t mask = next() % 2u;
                        ctx.frame.fbp = target != 0u ? 0u : 140u;
                        ctx.zbuf.zbp = 280u;
                        ctx.zbuf.zmask = false;
                        ctx.scissor = {0u, 2047u, 0u, 2047u};
                        ctx.frame.fbmsk = mask != 0u ? 0xFF000000u : 0u;
                        setBox(32u * column, 0u, 32u, 448u);
                        break;
                    }
                    case 8u: // whole-buffer copies of the first or last texels, 1:1 or magnified, which a repeating
                    case 9u: // magnification reads below (wrapping to the far edge of the declared texture)
                    {
                        const bool magnify = kind == 9u;
                        const uint32_t sw = magnify ? 320u : 640u;
                        const uint32_t sh = magnify ? 224u : 448u;
                        state.prim.tme = true;
                        ctx.frame.fbp = (next() % 2u) != 0u ? 0u : 140u;
                        ctx.zbuf.zbp = (next() % 2u) != 0u ? 280u : 420u;
                        ctx.clamp = (next() % 2u) != 0u ? 0ull : 0x5ull;
                        setBox(0u, 0u, 640u, 448u);
                        const uint32_t sx = (next() % 2u) != 0u ? 0u : 640u - sw;
                        const uint32_t sy = (next() % 2u) != 0u ? 0u : 448u - sh;
                        setSource(sx, sy, sw, sh, (next() % 4u) == 0u);
                        break;
                    }
                    default: // copies between the display buffers, and onto themselves
                    {
                        const bool inPlace = (next() % 3u) == 0u;
                        const uint32_t sx = next() % (640u - w + 1u);
                        const uint32_t sy = next() % (448u - h + 1u);
                        state.prim.tme = true;
                        ctx.frame.fbp = 140u;
                        ctx.tex0.tbp0 = (inPlace ? 140u : 0u) * 32u;
                        ctx.zbuf.zbp = 420u;
                        ctx.clamp = 0x5ull;
                        setBox(x, y, w, h);
                        setSource(sx, sy, w, h, false);
                        break;
                    }
                    }
                    for (GSVertex &vertex : batch.vertices)
                    {
                        vertex.r = static_cast<uint8_t>(next());
                        vertex.g = static_cast<uint8_t>(next());
                        vertex.b = static_cast<uint8_t>(next());
                        vertex.a = static_cast<uint8_t>(0x30u + next() % 0x50u);
                        vertex.z = static_cast<double>(next() % 0xFFFFFFu);
                    }
                    gs.Submit(batch);

                    if (i % 29 == 11)
                    {
                        const uint32_t base = (next() % 3u) * 140u * 32u;
                        const uint32_t px = next() % 640u;
                        const uint32_t py = next() % 448u;
                        readback.push_back(gs.ReadVram(GS_PSM_CT32, base, 10u, px, py));
                    }
                }
                std::vector<uint8_t> out;
                gs.SnapshotVram(out);
                for (uint32_t value : readback)
                    out.insert(out.end(), reinterpret_cast<const uint8_t *>(&value), reinterpret_cast<const uint8_t *>(&value) + 4);
                return out;
            };

            const std::vector<uint8_t> serial = render(1u, false);
            t.IsTrue(serial == render(4u, false), "queued post-process draws must leave VRAM as drawing them one at a time does");
            t.IsTrue(serial == render(3u, false), "any number of row ranges must leave VRAM as drawing them one at a time does");
            t.IsTrue(serial == render(4u, true), "a GS thread must leave VRAM as drawing them one at a time does");
        });

        tc.Run("GS thread presentation shows the frame finished at the latest vblank it reached", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GSRegisters regs{};
            regs.pmode = 0x1ull;
            regs.dispfb1 = 10ull << 9u;
            regs.display1 = (639ull << 32u) | (447ull << 44u);

            GSCpuBackend gs;
            gs.Initialize(vram.data(), static_cast<uint32_t>(vram.size()));
            gs.SetAsync(true);
            gs.SetDisplayRegisters(&regs);

            auto sprite = [&gs](uint32_t fbp, uint8_t r, bool blend)
            {
                GSPrimitiveBatch batch{};
                batch.state.prim.type = GS_PRIM_SPRITE;
                batch.state.prim.abe = blend;
                batch.state.context.frame.fbp = fbp;
                batch.state.context.frame.fbw = 10u;
                batch.state.context.frame.psm = GS_PSM_CT32;
                batch.state.context.scissor = {0u, 639u, 0u, 447u};
                batch.state.context.zbuf.zmask = 1u;
                batch.state.context.test = (1ull << 17u) | (1ull << 16u);
                batch.state.context.alpha = 0x80ull << 32u | 0x44u;
                batch.vertexCount = 2u;
                batch.vertices[0].x = 0.0f;
                batch.vertices[0].y = 0.0f;
                batch.vertices[1].x = 640.0f;
                batch.vertices[1].y = 448.0f;
                for (GSVertex &vertex : batch.vertices)
                {
                    vertex.r = r;
                    vertex.a = 0x40u;
                }
                gs.Submit(batch);
            };

            sprite(0u, 0xFFu, false);
            regs.vsyncTick.store(1u);
            sprite(150u, 0x00u, false);
            std::vector<uint8_t> settled;
            gs.SnapshotVram(settled);

            // After the vblank the guest redraws the displayed buffer while the GS thread has a backlog.
            sprite(0u, 0x00u, false);
            for (int i = 0; i < 400; ++i)
                sprite(150u, static_cast<uint8_t>(i), true);

            GSPresentationRequest request{};
            request.pmode = regs.pmode;
            request.dispfb1 = regs.dispfb1;
            request.display1 = regs.display1;
            const PresentationFrame during = gs.Present(request);
            t.IsTrue(!during.pixels.empty(), "presentation should produce a frame while the GS thread is busy");
            t.Equals(static_cast<uint32_t>(during.pixels[0]), 0xFFu,
                     "a lagging GS thread must present the buffer as it was at the vblank, not the one being redrawn");

            gs.SnapshotVram(settled);
            const PresentationFrame after = gs.Present(request);
            t.Equals(static_cast<uint32_t>(after.pixels[0]), 0x00u, "once drained, presentation should show live memory");
        });

        tc.Run("GS thread presentation prefers the capture taken at the requested vblank even when drained", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GSRegisters regs{};
            regs.pmode = 0x1ull;
            regs.dispfb1 = 10ull << 9u;
            regs.display1 = (639ull << 32u) | (447ull << 44u);

            GSCpuBackend gs;
            gs.Initialize(vram.data(), static_cast<uint32_t>(vram.size()));
            gs.SetAsync(true);
            gs.SetDisplayRegisters(&regs);

            auto sprite = [&gs](uint32_t fbp, uint8_t r)
            {
                GSPrimitiveBatch batch{};
                batch.state.prim.type = GS_PRIM_SPRITE;
                batch.state.context.frame.fbp = fbp;
                batch.state.context.frame.fbw = 10u;
                batch.state.context.frame.psm = GS_PSM_CT32;
                batch.state.context.scissor = {0u, 639u, 0u, 447u};
                batch.state.context.zbuf.zmask = 1u;
                batch.state.context.test = (1ull << 17u) | (1ull << 16u);
                batch.vertexCount = 2u;
                batch.vertices[0].x = 0.0f;
                batch.vertices[0].y = 0.0f;
                batch.vertices[1].x = 640.0f;
                batch.vertices[1].y = 448.0f;
                for (GSVertex &vertex : batch.vertices)
                {
                    vertex.r = r;
                    vertex.a = 0x80u;
                }
                gs.Submit(batch);
            };

            // Frame drawn before the vblank, then the game clears the still-displayed buffer right after it.
            sprite(0u, 0xFFu);
            regs.vsyncTick.store(1u);
            sprite(0u, 0x00u);
            std::vector<uint8_t> settled;
            gs.SnapshotVram(settled);

            GSPresentationRequest request{};
            request.pmode = regs.pmode;
            request.dispfb1 = regs.dispfb1;
            request.display1 = regs.display1;
            request.vsyncTick = 1u;
            const PresentationFrame atVblank = gs.Present(request);
            t.IsTrue(!atVblank.pixels.empty(), "presentation should produce a frame");
            t.Equals(static_cast<uint32_t>(atVblank.pixels[0]), 0xFFu,
                     "the capture taken at the requested vblank must win over memory the game already cleared");

            request.vsyncTick = 2u;
            const PresentationFrame later = gs.Present(request);
            t.Equals(static_cast<uint32_t>(later.pixels[0]), 0x00u,
                     "a tick with no capture yet and a drained queue presents live memory");
        });

        tc.Run("GS texture page buffer also hides draws into the cached page until TEXFLUSH", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            constexpr uint32_t kTextureTbp = 32u; // Physical GS page 1, which the second pass renders into.
            constexpr uint64_t kFrameOutput = (2ull << 0) | (1ull << 16) | (static_cast<uint64_t>(GS_PSM_CT32) << 24);
            constexpr uint64_t kFrameTexturePage = (1ull << 0) | (1ull << 16) | (static_cast<uint64_t>(GS_PSM_CT32) << 24);
            constexpr uint64_t kTex0 =
                (static_cast<uint64_t>(kTextureTbp) << 0) |
                (1ull << 14) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 20) |
                (1ull << 34) |
                (1ull << 35);
            constexpr uint32_t kInitialColor = 0x80112233u;

            gs.WriteVram(GS_PSM_CT32, kTextureTbp, 1u, 0u, 0u, kInitialColor);
            gs.writeRegister(GS_REG_ZBUF_1, 1ull << 32);
            gs.writeRegister(GS_REG_SCISSOR_1, (3ull << 16) | (3ull << 48));
            gs.writeRegister(GS_REG_XYOFFSET_1, 0ull);
            gs.writeRegister(GS_REG_TEST_1, 0x30000ull);
            gs.writeRegister(GS_REG_ALPHA_1, 0ull);
            gs.writeRegister(GS_REG_TEX0_1, kTex0);

            const auto drawPixel = [&gs](uint64_t frame, bool textured, uint32_t x)
            {
                gs.writeRegister(GS_REG_FRAME_1, frame);
                gs.writeRegister(GS_REG_PRIM, static_cast<uint64_t>(GS_PRIM_SPRITE) | (textured ? (1ull << 4) : 0ull) | (1ull << 8));
                gs.writeRegister(GS_REG_RGBAQ, 0x80FFEEDDull);
                gs.writeRegister(GS_REG_UV, 0ull);
                gs.writeRegister(GS_REG_XYZ2, static_cast<uint64_t>(x * 16u));
                gs.writeRegister(GS_REG_UV, 0ull);
                gs.writeRegister(GS_REG_XYZ2, static_cast<uint64_t>((x + 1u) * 16u) | (16ull << 16u));
            };

            drawPixel(kFrameOutput, true, 0u);       // loads texture page 1 into the page buffer
            drawPixel(kFrameTexturePage, false, 0u); // overwrites the texel by rendering into page 1
            drawPixel(kFrameOutput, true, 1u);       // still served from the buffered page
            gs.writeRegister(GS_REG_TEXFLUSH, 0ull);
            drawPixel(kFrameOutput, true, 2u);

            t.Equals(gs.ReadVram(GS_PSM_CT32, 64u, 1u, 0u, 0u), kInitialColor, "the first sample should read the original texel");
            t.Equals(gs.ReadVram(GS_PSM_CT32, 32u, 1u, 0u, 0u), 0x80FFEEDDu, "the untextured pass should have drawn into page 1");
            t.Equals(gs.ReadVram(GS_PSM_CT32, 64u, 1u, 1u, 0u), kInitialColor,
                     "a draw into the cached page must stay hidden from texture reads until TEXFLUSH");
            t.Equals(gs.ReadVram(GS_PSM_CT32, 64u, 1u, 2u, 0u), 0x80FFEEDDu,
                     "TEXFLUSH must expose the page the GS rendered into");
        });

        tc.Run("GS texture page buffer hides local-memory writes until TEXFLUSH", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            constexpr uint32_t kTextureTbp = 32u; // Physical GS page 1.
            constexpr uint64_t kFrame =
                (0ull << 0) |
                (1ull << 16) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 24);
            constexpr uint64_t kZbuf = (1ull << 32);
            constexpr uint64_t kScissor = 2ull << 16;
            constexpr uint64_t kTex0 =
                (static_cast<uint64_t>(kTextureTbp) << 0) |
                (1ull << 14) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 20) |
                (1ull << 34) |
                (1ull << 35);
            constexpr uint64_t kPrim =
                static_cast<uint64_t>(GS_PRIM_SPRITE) |
                (1ull << 4) | // TME
                (1ull << 8);  // FST
            constexpr uint32_t kInitialColor = 0x80112233u;
            constexpr uint32_t kUpdatedColor = 0x80445566u;

            gs.WriteVram(GS_PSM_CT32, kTextureTbp, 1u, 0u, 0u, kInitialColor);
            gs.writeRegister(GS_REG_FRAME_1, kFrame);
            gs.writeRegister(GS_REG_ZBUF_1, kZbuf);
            gs.writeRegister(GS_REG_SCISSOR_1, kScissor);
            gs.writeRegister(GS_REG_XYOFFSET_1, 0ull);
            gs.writeRegister(GS_REG_TEST_1, 0x30000ull);
            gs.writeRegister(GS_REG_ALPHA_1, 0ull);
            gs.writeRegister(GS_REG_TEX0_1, kTex0);
            gs.writeRegister(GS_REG_PRIM, kPrim);
            gs.writeRegister(GS_REG_RGBAQ, 0x80808080ull);

            const auto drawPixel = [&gs](uint32_t x)
            {
                const uint64_t xy0 = static_cast<uint64_t>(x * 16u);
                const uint64_t xy1 = static_cast<uint64_t>((x + 1u) * 16u) |
                                     (static_cast<uint64_t>(16u) << 16u);
                gs.writeRegister(GS_REG_UV, 0ull);
                gs.writeRegister(GS_REG_XYZ2, xy0);
                gs.writeRegister(GS_REG_UV, 0ull);
                gs.writeRegister(GS_REG_XYZ2, xy1);
            };

            drawPixel(0u); // Fills the hardware texture page buffer.
            gs.WriteVram(GS_PSM_CT32, kTextureTbp, 1u, 0u, 0u, kUpdatedColor);
            drawPixel(1u);
            gs.writeRegister(GS_REG_TEXFLUSH, 0ull);
            drawPixel(2u);

            t.Equals(gs.ReadVram(GS_PSM_CT32, 0u, 1u, 0u, 0u), kInitialColor,
                     "the first sample should read the original texture page");
            t.Equals(gs.ReadVram(GS_PSM_CT32, 0u, 1u, 1u, 0u), kInitialColor,
                     "writes to local memory must remain hidden by the cached texture page");
            t.Equals(gs.ReadVram(GS_PSM_CT32, 0u, 1u, 2u, 0u), kUpdatedColor,
                     "TEXFLUSH must make the updated local-memory page visible to texture reads");
        });

        tc.Run("GS T8 CT32-uploaded CSM1 CLUT follows swizzled palette layout", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            constexpr uint32_t kTexTbp = 64u;
            constexpr uint32_t kClutCbp = 128u;
            constexpr uint64_t kFrameReg =
                (0ull << 0) |
                (1ull << 16) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 24);
            constexpr uint64_t kZbuf = (1ull << 32);
            constexpr uint64_t kTex0 =
                (static_cast<uint64_t>(kTexTbp) << 0) |
                (1ull << 14) |
                (static_cast<uint64_t>(GS_PSM_T8) << 20) |
                (0ull << 26) |
                (0ull << 30) |
                (1ull << 34) |
                (1ull << 35) |
                (static_cast<uint64_t>(kClutCbp) << 37) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 51) |
                (1ull << 61);
            constexpr uint64_t kPrim =
                static_cast<uint64_t>(GS_PRIM_SPRITE) |
                (1ull << 4) |  // TME
                (1ull << 8);   // FST
            constexpr uint64_t kClutBitblt =
                (0ull << 0) |
                (1ull << 16) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 24) |
                (static_cast<uint64_t>(kClutCbp) << 32) |
                (1ull << 48) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 56);
            constexpr uint64_t kClutRect =
                (16ull << 0) |
                (2ull << 32);
            constexpr uint32_t kExpectedColor = 0x80FFFFFFu;

            const uint32_t texOff = GSPSMT8::addrPSMT8(kTexTbp, 1u, 0u, 0u);
            vram[texOff] = 8u;

            std::vector<uint32_t> clut(32u, 0u);
            clut[16] = kExpectedColor;

            gs.writeRegister(GS_REG_BITBLTBUF, kClutBitblt);
            gs.writeRegister(GS_REG_TRXPOS, 0ull);
            gs.writeRegister(GS_REG_TRXREG, kClutRect);
            gs.writeRegister(GS_REG_TRXDIR, 0ull);

            std::vector<uint8_t> packet;
            appendU64(packet,
                      makeGifTag(static_cast<uint16_t>((clut.size() * sizeof(uint32_t)) / 16u),
                                 GIF_FMT_IMAGE,
                                 0u,
                                 true));
            appendU64(packet, 0ull);
            const size_t payloadOffset = packet.size();
            packet.resize(payloadOffset + clut.size() * sizeof(uint32_t));
            std::memcpy(packet.data() + payloadOffset, clut.data(), clut.size() * sizeof(uint32_t));
            gs.processGIFPacket(packet.data(), static_cast<uint32_t>(packet.size()));

            gs.writeRegister(GS_REG_FRAME_1, kFrameReg);
            gs.writeRegister(GS_REG_ZBUF_1, kZbuf);
            gs.writeRegister(GS_REG_SCISSOR_1, 0ull);
            gs.writeRegister(GS_REG_XYOFFSET_1, 0ull);
            gs.writeRegister(GS_REG_TEST_1, 0x30000ull);
            gs.writeRegister(GS_REG_ALPHA_1, 0ull);
            gs.writeRegister(GS_REG_TEX0_1, kTex0);
            gs.writeRegister(GS_REG_PRIM, kPrim);
            gs.writeRegister(GS_REG_RGBAQ, 0x80808080ull);
            gs.writeRegister(GS_REG_UV, 0ull);
            gs.writeRegister(GS_REG_XYZ2, 0ull);
            gs.writeRegister(GS_REG_UV, 0ull);
            gs.writeRegister(GS_REG_XYZ2, 0ull);

            uint32_t pixel = 0u;
            gs.writeRegister(GS_REG_FINISH, 0ull); // drawing may be batched until the GS is synchronized
            std::memcpy(&pixel, vram.data(), sizeof(pixel));
            t.Equals(pixel, kExpectedColor,
                     "T8 CSM1 CLUT sampling should read CT32-uploaded palette entries through GS swizzled addressing");
        });

        tc.Run("GS T8 CSM1 applies CSA and masks CSA bit 4 for CT32 CLUTs", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            constexpr uint32_t kTexTbp = 64u;
            constexpr uint32_t kClutCbp = 128u;
            constexpr uint64_t kFrameReg =
                (0ull << 0) |
                (1ull << 16) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 24);
            constexpr uint64_t kZbuf = (1ull << 32);
            constexpr uint64_t kTex0 =
                (static_cast<uint64_t>(kTexTbp) << 0) |
                (1ull << 14) |
                (static_cast<uint64_t>(GS_PSM_T8) << 20) |
                (0ull << 26) |
                (0ull << 30) |
                (1ull << 34) |
                (1ull << 35) |
                (static_cast<uint64_t>(kClutCbp) << 37) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 51) |
                (17ull << 56) |
                (1ull << 61);
            constexpr uint64_t kPrim =
                static_cast<uint64_t>(GS_PRIM_SPRITE) |
                (1ull << 4) |
                (1ull << 8);
            constexpr uint32_t kExpectedColor = 0xFF204080u;
            constexpr uint32_t kWrongNoCsaColor = 0xFF00FF00u;
            constexpr uint32_t kWrongBit4Color = 0xFFFF0000u;

            const uint32_t texOff = GSPSMT8::addrPSMT8(kTexTbp, 1u, 0u, 0u);
            vram[texOff] = 0u;

            // CSA=17 is CSA=1 for a CT32 CLUT. Logical entry 16 is at
            // physical CSM1 entry 8 after address bits 3 and 4 are swapped.
            gs.WriteVram(GS_PSM_CT32, kClutCbp, 1u, 0u, 0u, kWrongNoCsaColor);
            gs.WriteVram(GS_PSM_CT32, kClutCbp, 1u, 8u, 0u, kExpectedColor);
            gs.WriteVram(GS_PSM_CT32, kClutCbp, 1u, 8u, 16u, kWrongBit4Color);

            gs.writeRegister(GS_REG_FRAME_1, kFrameReg);
            gs.writeRegister(GS_REG_ZBUF_1, kZbuf);
            gs.writeRegister(GS_REG_SCISSOR_1, 0ull);
            gs.writeRegister(GS_REG_XYOFFSET_1, 0ull);
            gs.writeRegister(GS_REG_TEST_1, 0x30000ull);
            gs.writeRegister(GS_REG_ALPHA_1, 0ull);
            gs.writeRegister(GS_REG_TEX0_1, kTex0);
            gs.writeRegister(GS_REG_PRIM, kPrim);
            gs.writeRegister(GS_REG_RGBAQ, 0x80808080ull);
            gs.writeRegister(GS_REG_UV, 0ull);
            gs.writeRegister(GS_REG_XYZ2, 0ull);
            gs.writeRegister(GS_REG_UV, 0ull);
            gs.writeRegister(GS_REG_XYZ2, 0ull);

            uint32_t pixel = 0u;
            gs.writeRegister(GS_REG_FINISH, 0ull); // drawing may be batched until the GS is synchronized
            std::memcpy(&pixel, vram.data(), sizeof(pixel));
            t.Equals(pixel, kExpectedColor,
                     "T8 CSM1 should offset by CSA while CT32 ignores the fifth CSA bit");
        });

        tc.Run("GS T4 CSM1 preserves CSA bit 4 for CT16 CLUTs", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            constexpr uint32_t kTexTbp = 64u;
            constexpr uint32_t kClutCbp = 128u;
            constexpr uint64_t kFrameReg =
                (0ull << 0) |
                (1ull << 16) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 24);
            constexpr uint64_t kZbuf = (1ull << 32);
            constexpr uint64_t kTex0 =
                (static_cast<uint64_t>(kTexTbp) << 0) |
                (1ull << 14) |
                (static_cast<uint64_t>(GS_PSM_T4) << 20) |
                (0ull << 26) |
                (0ull << 30) |
                (1ull << 34) |
                (1ull << 35) |
                (static_cast<uint64_t>(kClutCbp) << 37) |
                (static_cast<uint64_t>(GS_PSM_CT16) << 51) |
                (16ull << 56) |
                (1ull << 61);
            constexpr uint64_t kTexa = (0x80ull << 32);
            constexpr uint64_t kPrim =
                static_cast<uint64_t>(GS_PRIM_SPRITE) |
                (1ull << 4) |
                (1ull << 8);
            constexpr uint16_t kExpectedRed = 0x801Fu;
            constexpr uint16_t kWrongGreen = 0x83E0u;
            constexpr uint32_t kExpectedColor = 0x800000F8u;

            writePSMT4Texel(vram, kTexTbp, 1u, 0u, 0u, 1u);

            // CSA selects the destination in the temporary buffer, not a
            // different source coordinate. Seed the lower half first, then
            // replace the same source palette before loading CSA=16.
            gs.WriteVram(GS_PSM_CT16, kClutCbp, 1u, 1u, 0u, kWrongGreen);
            const uint64_t kTex0Lower = kTex0 & ~(0x1Full << 56);
            gs.writeRegister(GS_REG_TEX0_1, kTex0Lower);
            gs.WriteVram(GS_PSM_CT16, kClutCbp, 1u, 1u, 0u, kExpectedRed);
            gs.writeRegister(GS_REG_TEXFLUSH, 0ull);

            gs.writeRegister(GS_REG_FRAME_1, kFrameReg);
            gs.writeRegister(GS_REG_ZBUF_1, kZbuf);
            gs.writeRegister(GS_REG_SCISSOR_1, 0ull);
            gs.writeRegister(GS_REG_XYOFFSET_1, 0ull);
            gs.writeRegister(GS_REG_TEST_1, 0x30000ull);
            gs.writeRegister(GS_REG_ALPHA_1, 0ull);
            gs.writeRegister(GS_REG_TEX0_1, kTex0);
            gs.writeRegister(GS_REG_TEXA, kTexa);
            gs.writeRegister(GS_REG_PRIM, kPrim);
            gs.writeRegister(GS_REG_RGBAQ, 0x80808080ull);
            gs.writeRegister(GS_REG_UV, 0ull);
            gs.writeRegister(GS_REG_XYZ2, 0ull);
            gs.writeRegister(GS_REG_UV, 0ull);
            gs.writeRegister(GS_REG_XYZ2, 0ull);

            uint32_t pixel = 0u;
            gs.writeRegister(GS_REG_FINISH, 0ull); // drawing may be batched until the GS is synchronized
            std::memcpy(&pixel, vram.data(), sizeof(pixel));
            t.Equals(pixel, kExpectedColor,
                     "CT16 CSM1 should retain CSA[4] instead of aliasing the upper palette onto the lower one");
        });

        tc.Run("GS TEX0 dimensions saturate at 1024 pixels", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            constexpr uint32_t kTexTbp = 64u;
            constexpr uint64_t kFrameReg =
                (0ull << 0) |
                (1ull << 16) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 24);
            constexpr uint64_t kZbuf = (1ull << 32);
            constexpr uint64_t kTex0 =
                (static_cast<uint64_t>(kTexTbp) << 0) |
                (16ull << 14) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 20) |
                (15ull << 26) |
                (15ull << 30) |
                (1ull << 34) |
                (1ull << 35);
            constexpr uint64_t kPrim =
                static_cast<uint64_t>(GS_PRIM_SPRITE) |
                (1ull << 4);
            constexpr uint32_t kExpectedColor = 0xFF3366CCu;
            constexpr uint32_t kUnsaturatedColor = 0xFF00FF00u;

            auto packFloat = [](float value) -> uint32_t
            {
                uint32_t bits = 0u;
                std::memcpy(&bits, &value, sizeof(bits));
                return bits;
            };
            auto packSt = [&](float s, float tValue) -> uint64_t
            {
                return static_cast<uint64_t>(packFloat(s)) |
                       (static_cast<uint64_t>(packFloat(tValue)) << 32u);
            };

            gs.WriteVram(GS_PSM_CT32, kTexTbp, 16u, 1u, 0u, kExpectedColor);
            gs.WriteVram(GS_PSM_CT32, kTexTbp, 16u, 32u, 0u, kUnsaturatedColor);
            gs.writeRegister(GS_REG_FRAME_1, kFrameReg);
            gs.writeRegister(GS_REG_ZBUF_1, kZbuf);
            gs.writeRegister(GS_REG_SCISSOR_1, 0ull);
            gs.writeRegister(GS_REG_XYOFFSET_1, 0ull);
            gs.writeRegister(GS_REG_TEST_1, 0x30000ull);
            gs.writeRegister(GS_REG_TEX0_1, kTex0);
            gs.writeRegister(GS_REG_PRIM, kPrim);
            gs.writeRegister(GS_REG_RGBAQ, 0x3F80000080808080ull);
            gs.writeRegister(GS_REG_ST, packSt(1.0f / 1024.0f, 0.0f));
            gs.writeRegister(GS_REG_XYZ2, 0ull);
            gs.writeRegister(GS_REG_ST, packSt(1.0f / 1024.0f, 0.0f));
            gs.writeRegister(GS_REG_XYZ2, (16ull << 0) | (16ull << 16));

            const uint32_t sampled = gs.ReadVram(GS_PSM_CT32, 0u, 1u, 0u, 0u);
            t.Equals(sampled, kExpectedColor,
                     "TW/TH values above 10 should address a 1024-pixel texture instead of growing beyond GS limits");
        });

        tc.Run("GS backend replacement preserves canonical local memory", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            constexpr uint32_t kColor = 0xA55A33CCu;
            gs.WriteVram(GS_PSM_CT32, 64u, 1u, 3u, 2u, kColor);
            gs.setRasterBackend(nullptr);

            t.Equals(gs.ReadVram(GS_PSM_CT32, 64u, 1u, 3u, 2u), kColor,
                     "switching raster backends must retain the logical 4 MiB GS local memory");
        });

        tc.Run("GS TEX2 updates CLUT state independently from TEX0", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            constexpr uint32_t kTexTbp = 64u;
            constexpr uint32_t kWrongClutCbp = 128u;
            constexpr uint32_t kExpectedClutCbp = 192u;
            constexpr uint64_t kFrameReg =
                (0ull << 0) |
                (1ull << 16) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 24);
            constexpr uint64_t kZbuf = (1ull << 32);
            constexpr uint64_t kTex0 =
                (static_cast<uint64_t>(kTexTbp) << 0) |
                (1ull << 14) |
                (static_cast<uint64_t>(GS_PSM_T8) << 20) |
                (0ull << 26) |
                (0ull << 30) |
                (1ull << 34) |
                (1ull << 35) |
                (static_cast<uint64_t>(kWrongClutCbp) << 37) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 51) |
                (1ull << 55) |
                (1ull << 61);
            constexpr uint64_t kTex2 =
                (static_cast<uint64_t>(GS_PSM_T8) << 20) |
                (static_cast<uint64_t>(kExpectedClutCbp) << 37) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 51) |
                (1ull << 55) |
                (1ull << 61);
            constexpr uint64_t kPrim =
                static_cast<uint64_t>(GS_PRIM_SPRITE) |
                (1ull << 4) |
                (1ull << 8);
            constexpr uint32_t kWrongColor = 0xFF00FF00u;
            constexpr uint32_t kExpectedColor = 0xFF0000FFu;

            const uint32_t texOff = GSPSMT8::addrPSMT8(kTexTbp, 1u, 0u, 0u);
            vram[texOff] = 8u;

            const uint32_t wrongClutOff = GSPSMCT32::addrPSMCT32(kWrongClutCbp, 1u, 8u, 0u);
            const uint32_t expectedClutOff = GSPSMCT32::addrPSMCT32(kExpectedClutCbp, 1u, 8u, 0u);
            std::memcpy(vram.data() + wrongClutOff, &kWrongColor, sizeof(kWrongColor));
            std::memcpy(vram.data() + expectedClutOff, &kExpectedColor, sizeof(kExpectedColor));

            gs.writeRegister(GS_REG_FRAME_1, kFrameReg);
            gs.writeRegister(GS_REG_ZBUF_1, kZbuf);
            gs.writeRegister(GS_REG_SCISSOR_1, 0ull);
            gs.writeRegister(GS_REG_XYOFFSET_1, 0ull);
            gs.writeRegister(GS_REG_TEST_1, 0x30000ull);
            gs.writeRegister(GS_REG_ALPHA_1, 0ull);
            gs.writeRegister(GS_REG_TEX0_1, kTex0);
            gs.writeRegister(GS_REG_TEX2_1, kTex2);
            gs.writeRegister(GS_REG_PRIM, kPrim);
            gs.writeRegister(GS_REG_RGBAQ, 0x80808080ull);
            gs.writeRegister(GS_REG_UV, 0ull);
            gs.writeRegister(GS_REG_XYZ2, 0ull);
            gs.writeRegister(GS_REG_UV, 0ull);
            gs.writeRegister(GS_REG_XYZ2, (16ull << 0) | (16ull << 16));

            uint32_t pixel = 0u;
            gs.writeRegister(GS_REG_FINISH, 0ull); // drawing may be batched until the GS is synchronized
            std::memcpy(&pixel, vram.data(), sizeof(pixel));
            t.Equals(pixel, kExpectedColor,
                     "TEX2 should override the active CLUT base and format state without requiring a new TEX0 write");
        });

        tc.Run("GS TEXCLUT offsets T8 CLUT fetch coordinates", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            constexpr uint32_t kTexTbp = 64u;
            constexpr uint32_t kClutCbp = 128u;
            constexpr uint64_t kFrameReg =
                (0ull << 0) |
                (1ull << 16) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 24);
            constexpr uint64_t kZbuf = (1ull << 32);
            constexpr uint64_t kTex0 =
                (static_cast<uint64_t>(kTexTbp) << 0) |
                (1ull << 14) |
                (static_cast<uint64_t>(GS_PSM_T8) << 20) |
                (0ull << 26) |
                (0ull << 30) |
                (1ull << 34) |
                (1ull << 35) |
                (static_cast<uint64_t>(kClutCbp) << 37) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 51) |
                (1ull << 55) |
                (1ull << 61);
            constexpr uint64_t kTexClut =
                (1ull << 0) |
                (3ull << 6) |
                (2ull << 12);
            constexpr uint64_t kPrim =
                static_cast<uint64_t>(GS_PRIM_SPRITE) |
                (1ull << 4) |
                (1ull << 8);
            constexpr uint32_t kWrongColor = 0xFF00FF00u;
            constexpr uint32_t kExpectedColor = 0xFF3366CCu;

            const uint32_t texOff = GSPSMT8::addrPSMT8(kTexTbp, 1u, 0u, 0u);
            vram[texOff] = 0u;

            const uint32_t wrongClutOff = GSPSMCT32::addrPSMCT32(kClutCbp, 1u, 0u, 0u);
            const uint32_t expectedClutOff = GSPSMCT32::addrPSMCT32(kClutCbp, 1u, 48u, 2u);
            std::memcpy(vram.data() + wrongClutOff, &kWrongColor, sizeof(kWrongColor));
            std::memcpy(vram.data() + expectedClutOff, &kExpectedColor, sizeof(kExpectedColor));

            gs.writeRegister(GS_REG_FRAME_1, kFrameReg);
            gs.writeRegister(GS_REG_ZBUF_1, kZbuf);
            gs.writeRegister(GS_REG_SCISSOR_1, 0ull);
            gs.writeRegister(GS_REG_XYOFFSET_1, 0ull);
            gs.writeRegister(GS_REG_TEST_1, 0x30000ull);
            gs.writeRegister(GS_REG_ALPHA_1, 0ull);
            gs.writeRegister(GS_REG_TEXCLUT, kTexClut);
            gs.writeRegister(GS_REG_TEX0_1, kTex0);
            gs.writeRegister(GS_REG_PRIM, kPrim);
            gs.writeRegister(GS_REG_RGBAQ, 0x80808080ull);
            gs.writeRegister(GS_REG_UV, 0ull);
            gs.writeRegister(GS_REG_XYZ2, 0ull);
            gs.writeRegister(GS_REG_UV, 0ull);
            gs.writeRegister(GS_REG_XYZ2, (16ull << 0) | (16ull << 16));

            uint32_t pixel = 0u;
            gs.writeRegister(GS_REG_FINISH, 0ull); // drawing may be batched until the GS is synchronized
            std::memcpy(&pixel, vram.data(), sizeof(pixel));
            t.Equals(pixel, kExpectedColor,
                     "TEXCLUT should offset the CLUT lookup coordinates instead of always starting from the CLUT base");
        });

        tc.Run("GS TEXA expands CT24 alpha and honors AEM for black texels", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            constexpr uint32_t kTexTbp = 64u;
            constexpr uint64_t kFrameReg =
                (0ull << 0) |
                (1ull << 16) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 24);
            constexpr uint64_t kZbuf = (1ull << 32);
            constexpr uint64_t kScissor =
                (0ull << 0) |
                (1ull << 16) |
                (0ull << 32) |
                (0ull << 48);
            constexpr uint64_t kTex0 =
                (static_cast<uint64_t>(kTexTbp) << 0) |
                (1ull << 14) |
                (static_cast<uint64_t>(GS_PSM_CT24) << 20) |
                (1ull << 26) |
                (0ull << 30) |
                (1ull << 34) |
                (1ull << 35);
            constexpr uint64_t kTexa =
                (0x55ull << 0) |
                (1ull << 15) |
                (0xAAull << 32);
            constexpr uint64_t kPrim =
                static_cast<uint64_t>(GS_PRIM_SPRITE) |
                (1ull << 4) |
                (1ull << 8);
            constexpr uint32_t kExpectedRed = 0x550000FFu;
            constexpr uint32_t kExpectedBlack = 0x00000000u;

            const uint32_t redOff = GSPSMCT32::addrPSMCT32(kTexTbp, 1u, 0u, 0u);
            vram[redOff + 0u] = 0xFFu;
            vram[redOff + 1u] = 0x00u;
            vram[redOff + 2u] = 0x00u;
            vram[redOff + 3u] = 0x00u;

            const uint32_t blackOff = GSPSMCT32::addrPSMCT32(kTexTbp, 1u, 1u, 0u);
            vram[blackOff + 0u] = 0x00u;
            vram[blackOff + 1u] = 0x00u;
            vram[blackOff + 2u] = 0x00u;
            vram[blackOff + 3u] = 0x00u;

            gs.writeRegister(GS_REG_FRAME_1, kFrameReg);
            gs.writeRegister(GS_REG_ZBUF_1, kZbuf);
            gs.writeRegister(GS_REG_SCISSOR_1, kScissor);
            gs.writeRegister(GS_REG_XYOFFSET_1, 0ull);
            gs.writeRegister(GS_REG_TEST_1, 0x30000ull);
            gs.writeRegister(GS_REG_ALPHA_1, 0ull);
            gs.writeRegister(GS_REG_TEX0_1, kTex0);
            gs.writeRegister(GS_REG_TEXA, kTexa);
            gs.writeRegister(GS_REG_PRIM, kPrim);
            gs.writeRegister(GS_REG_RGBAQ, 0x80808080ull);

            gs.writeRegister(GS_REG_UV, 0ull);
            gs.writeRegister(GS_REG_XYZ2, 0ull);
            gs.writeRegister(GS_REG_UV, 0ull);
            gs.writeRegister(GS_REG_XYZ2, (16ull << 0) | (16ull << 16));

            gs.writeRegister(GS_REG_UV, (16ull << 0));
            gs.writeRegister(GS_REG_XYZ2, (16ull << 0));
            gs.writeRegister(GS_REG_UV, (16ull << 0));
            gs.writeRegister(GS_REG_XYZ2, (32ull << 0) | (16ull << 16));

            gs.writeRegister(GS_REG_FINISH, 0ull); // drawing may be batched until the GS is synchronized
            const uint32_t redPixel = readReferencePSMCT32Pixel(vram, 0u, 1u, 0u, 0u);
            const uint32_t blackPixel = readReferencePSMCT32Pixel(vram, 0u, 1u, 1u, 0u);
            t.Equals(redPixel, kExpectedRed,
                     "TEXA should supply TA0 as the alpha for non-alpha CT24 texels");
            t.Equals(blackPixel, kExpectedBlack,
                     "TEXA AEM should force zero alpha when a CT24 texel is RGB=0");
        });

        tc.Run("GS TCC=0 MODULATE uses texture RGB and keeps vertex alpha", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            constexpr uint32_t kTexTbp = 64u;
            constexpr uint64_t kFrameReg =
                (0ull << 0) |
                (1ull << 16) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 24);
            constexpr uint64_t kZbuf = (1ull << 32);
            constexpr uint64_t kScissor =
                (0ull << 0) |
                (0ull << 16) |
                (0ull << 32) |
                (0ull << 48);
            constexpr uint64_t kTex0 =
                (static_cast<uint64_t>(kTexTbp) << 0) |
                (1ull << 14) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 20) |
                (0ull << 26) |
                (0ull << 30) |
                (0ull << 34) |
                (0ull << 35);
            constexpr uint64_t kPrim =
                static_cast<uint64_t>(GS_PRIM_SPRITE) |
                (1ull << 4) |
                (1ull << 8);
            constexpr uint32_t kTexturePixel =
                0x12u |
                (0x34u << 8) |
                (0x56u << 16) |
                (0x78u << 24);
            constexpr uint32_t kExpectedPixel =
                0x12u |
                (0x34u << 8) |
                (0x56u << 16) |
                (0x44u << 24);

            const uint32_t texOff = GSPSMCT32::addrPSMCT32(kTexTbp, 1u, 0u, 0u);
            std::memcpy(vram.data() + texOff, &kTexturePixel, sizeof(kTexturePixel));

            gs.writeRegister(GS_REG_FRAME_1, kFrameReg);
            gs.writeRegister(GS_REG_ZBUF_1, kZbuf);
            gs.writeRegister(GS_REG_SCISSOR_1, kScissor);
            gs.writeRegister(GS_REG_XYOFFSET_1, 0ull);
            gs.writeRegister(GS_REG_TEST_1, 0x30000ull);
            gs.writeRegister(GS_REG_ALPHA_1, 0ull);
            gs.writeRegister(GS_REG_TEX0_1, kTex0);
            gs.writeRegister(GS_REG_PRIM, kPrim);
            gs.writeRegister(GS_REG_RGBAQ, 0x44808080ull);
            gs.writeRegister(GS_REG_UV, 0ull);
            gs.writeRegister(GS_REG_XYZ2, 0ull);
            gs.writeRegister(GS_REG_UV, 0ull);
            gs.writeRegister(GS_REG_XYZ2, (16ull << 0) | (16ull << 16));

            gs.writeRegister(GS_REG_FINISH, 0ull); // drawing may be batched until the GS is synchronized
            const uint32_t pixel = readReferencePSMCT32Pixel(vram, 0u, 1u, 0u, 0u);
            t.Equals(pixel, kExpectedPixel,
                     "TCC=0 MODULATE should still use texture RGB while sourcing alpha from the shaded vertex");
        });

        tc.Run("GS HIGHLIGHT adds vertex alpha into RGB and texture alpha into A", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            constexpr uint32_t kTexTbp = 64u;
            constexpr uint64_t kFrameReg =
                (0ull << 0) |
                (1ull << 16) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 24);
            constexpr uint64_t kZbuf = (1ull << 32);
            constexpr uint64_t kScissor =
                (0ull << 0) |
                (0ull << 16) |
                (0ull << 32) |
                (0ull << 48);
            constexpr uint64_t kTex0 =
                (static_cast<uint64_t>(kTexTbp) << 0) |
                (1ull << 14) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 20) |
                (0ull << 26) |
                (0ull << 30) |
                (1ull << 34) |
                (2ull << 35);
            constexpr uint64_t kPrim =
                static_cast<uint64_t>(GS_PRIM_SPRITE) |
                (1ull << 4) |
                (1ull << 8);
            constexpr uint32_t kTexturePixel =
                0x20u |
                (0x40u << 8) |
                (0x60u << 16) |
                (0x10u << 24);
            constexpr uint32_t kExpectedPixel =
                0x40u |
                (0x60u << 8) |
                (0x80u << 16) |
                (0x30u << 24);

            const uint32_t texOff = GSPSMCT32::addrPSMCT32(kTexTbp, 1u, 0u, 0u);
            std::memcpy(vram.data() + texOff, &kTexturePixel, sizeof(kTexturePixel));

            gs.writeRegister(GS_REG_FRAME_1, kFrameReg);
            gs.writeRegister(GS_REG_ZBUF_1, kZbuf);
            gs.writeRegister(GS_REG_SCISSOR_1, kScissor);
            gs.writeRegister(GS_REG_XYOFFSET_1, 0ull);
            gs.writeRegister(GS_REG_TEST_1, 0x30000ull);
            gs.writeRegister(GS_REG_ALPHA_1, 0ull);
            gs.writeRegister(GS_REG_TEX0_1, kTex0);
            gs.writeRegister(GS_REG_PRIM, kPrim);
            gs.writeRegister(GS_REG_RGBAQ, 0x20808080ull);
            gs.writeRegister(GS_REG_UV, 0ull);
            gs.writeRegister(GS_REG_XYZ2, 0ull);
            gs.writeRegister(GS_REG_UV, 0ull);
            gs.writeRegister(GS_REG_XYZ2, (16ull << 0) | (16ull << 16));

            gs.writeRegister(GS_REG_FINISH, 0ull); // drawing may be batched until the GS is synchronized
            const uint32_t pixel = readReferencePSMCT32Pixel(vram, 0u, 1u, 0u, 0u);
            t.Equals(pixel, kExpectedPixel,
                     "HIGHLIGHT should add the shaded vertex alpha into RGB and accumulate texture plus vertex alpha");
        });

        tc.Run("GS HIGHLIGHT2 keeps texture alpha while adding vertex alpha into RGB", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            constexpr uint32_t kTexTbp = 64u;
            constexpr uint64_t kFrameReg =
                (0ull << 0) |
                (1ull << 16) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 24);
            constexpr uint64_t kZbuf = (1ull << 32);
            constexpr uint64_t kScissor =
                (0ull << 0) |
                (0ull << 16) |
                (0ull << 32) |
                (0ull << 48);
            constexpr uint64_t kTex0 =
                (static_cast<uint64_t>(kTexTbp) << 0) |
                (1ull << 14) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 20) |
                (0ull << 26) |
                (0ull << 30) |
                (1ull << 34) |
                (3ull << 35);
            constexpr uint64_t kPrim =
                static_cast<uint64_t>(GS_PRIM_SPRITE) |
                (1ull << 4) |
                (1ull << 8);
            constexpr uint32_t kTexturePixel =
                0x20u |
                (0x40u << 8) |
                (0x60u << 16) |
                (0x10u << 24);
            constexpr uint32_t kExpectedPixel =
                0x40u |
                (0x60u << 8) |
                (0x80u << 16) |
                (0x10u << 24);

            const uint32_t texOff = GSPSMCT32::addrPSMCT32(kTexTbp, 1u, 0u, 0u);
            std::memcpy(vram.data() + texOff, &kTexturePixel, sizeof(kTexturePixel));

            gs.writeRegister(GS_REG_FRAME_1, kFrameReg);
            gs.writeRegister(GS_REG_ZBUF_1, kZbuf);
            gs.writeRegister(GS_REG_SCISSOR_1, kScissor);
            gs.writeRegister(GS_REG_XYOFFSET_1, 0ull);
            gs.writeRegister(GS_REG_TEST_1, 0x30000ull);
            gs.writeRegister(GS_REG_ALPHA_1, 0ull);
            gs.writeRegister(GS_REG_TEX0_1, kTex0);
            gs.writeRegister(GS_REG_PRIM, kPrim);
            gs.writeRegister(GS_REG_RGBAQ, 0x20808080ull);
            gs.writeRegister(GS_REG_UV, 0ull);
            gs.writeRegister(GS_REG_XYZ2, 0ull);
            gs.writeRegister(GS_REG_UV, 0ull);
            gs.writeRegister(GS_REG_XYZ2, (16ull << 0) | (16ull << 16));

            gs.writeRegister(GS_REG_FINISH, 0ull); // drawing may be batched until the GS is synchronized
            const uint32_t pixel = readReferencePSMCT32Pixel(vram, 0u, 1u, 0u, 0u);
            t.Equals(pixel, kExpectedPixel,
                     "HIGHLIGHT2 should add the shaded vertex alpha into RGB while preserving the texture alpha");
        });

        tc.Run("GS TEX1 linear filter blends T4 STQ triangle samples", [](TestCase &t)
        {
            auto renderSamplePixel = [](uint64_t tex1Reg) -> uint32_t
            {
                std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
                GS gs;
                gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

                constexpr uint32_t kTexTbp = 64u;
                constexpr uint32_t kClutCbp = 128u;
                constexpr uint64_t kFrame =
                    (0ull << 0) |
                    (1ull << 16) |
                    (static_cast<uint64_t>(GS_PSM_CT32) << 24);
                constexpr uint64_t kZbuf = (1ull << 32);
                constexpr uint64_t kScissor =
                    (0ull << 0) |
                    (4ull << 16) |
                    (0ull << 32) |
                    (4ull << 48);
                constexpr uint64_t kTex0 =
                    (static_cast<uint64_t>(kTexTbp) << 0) |
                    (1ull << 14) |
                    (static_cast<uint64_t>(GS_PSM_T4) << 20) |
                    (1ull << 26) |
                    (0ull << 30) |
                    (1ull << 34) |
                    (1ull << 35) |
                    (static_cast<uint64_t>(kClutCbp) << 37) |
                    (static_cast<uint64_t>(GS_PSM_CT32) << 51) |
                    (1ull << 61);
                constexpr uint64_t kPrim =
                    static_cast<uint64_t>(GS_PRIM_TRIANGLE) |
                    (1ull << 4) |
                    (0ull << 8);
                constexpr uint64_t kRgbaq = 0x3F80000080808080ull;
                constexpr uint32_t kBlack = 0x80000000u;
                constexpr uint32_t kWhite = 0x80FFFFFFu;

                writePSMT4Texel(vram, kTexTbp, 1u, 0u, 0u, 0u);
                writePSMT4Texel(vram, kTexTbp, 1u, 1u, 0u, 1u);
                std::memcpy(vram.data() + kClutCbp * 256u + 0u * 4u, &kBlack, sizeof(kBlack));
                std::memcpy(vram.data() + kClutCbp * 256u + 1u * 4u, &kWhite, sizeof(kWhite));

                auto packFloat = [](float value) -> uint32_t
                {
                    uint32_t bits = 0u;
                    std::memcpy(&bits, &value, sizeof(bits));
                    return bits;
                };

                auto packSt = [&](float s, float tVal) -> uint64_t
                {
                    return static_cast<uint64_t>(packFloat(s)) |
                           (static_cast<uint64_t>(packFloat(tVal)) << 32);
                };

                gs.writeRegister(GS_REG_FRAME_1, kFrame);
                gs.writeRegister(GS_REG_ZBUF_1, kZbuf);
                gs.writeRegister(GS_REG_SCISSOR_1, kScissor);
                gs.writeRegister(GS_REG_XYOFFSET_1, 0ull);
                gs.writeRegister(GS_REG_TEST_1, 0x30000ull);
                gs.writeRegister(GS_REG_ALPHA_1, 0ull);
                gs.writeRegister(GS_REG_TEX0_1, kTex0);
                gs.writeRegister(GS_REG_TEX1_1, tex1Reg);
                gs.writeRegister(GS_REG_PRIM, kPrim);
                gs.writeRegister(GS_REG_RGBAQ, kRgbaq);
                gs.writeRegister(GS_REG_ST, packSt(0.0f, 0.0f));
                gs.writeRegister(GS_REG_XYZ2, 0ull);
                gs.writeRegister(GS_REG_ST, packSt(1.0f, 0.0f));
                gs.writeRegister(GS_REG_XYZ2, (64ull << 0) | (0ull << 16));
                gs.writeRegister(GS_REG_ST, packSt(0.0f, 0.0f));
                gs.writeRegister(GS_REG_XYZ2, (0ull << 0) | (64ull << 16));

                gs.writeRegister(GS_REG_FINISH, 0ull); // drawing may be batched until the GS is synchronized
                return readReferencePSMCT32Pixel(vram, 0u, 1u, 1u, 1u);
            };

            constexpr uint64_t kTex1Linear =
                (1ull << 5) |
                (1ull << 6);

            const uint32_t nearestPixel = renderSamplePixel(0ull);
            const uint32_t linearPixel = renderSamplePixel(kTex1Linear);

            t.Equals(nearestPixel, 0x80000000u,
                     "point sampling should keep the sampled STQ triangle pixel on texel 0");

            const uint8_t linearR = static_cast<uint8_t>(linearPixel & 0xFFu);
            const uint8_t linearA = static_cast<uint8_t>((linearPixel >> 24) & 0xFFu);
            t.IsTrue(linearR > 0x10u && linearR < 0x70u,
                     "linear filtering should blend the STQ triangle sample between black and white T4 texels");
            t.Equals(linearA, static_cast<uint8_t>(0x80u),
                     "linear filtering should preserve the shared opaque alpha from the CLUT entries");
        });

        tc.Run("FST sprite bilinear magnification clamps and blends texels per column and row", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            constexpr uint32_t kTexTbp = 64u;
            constexpr uint64_t kFrame = (1ull << 16) | (static_cast<uint64_t>(GS_PSM_CT32) << 24);
            constexpr uint64_t kZbuf = (1ull << 32);
            constexpr uint64_t kTex0 =
                (static_cast<uint64_t>(kTexTbp) << 0) |
                (1ull << 14) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 20) |
                (2ull << 26) |
                (2ull << 30) |
                (1ull << 34);
            constexpr uint64_t kPrim = static_cast<uint64_t>(GS_PRIM_SPRITE) | (1ull << 4) | (1ull << 8);
            uint32_t texels[4][4];
            for (uint32_t y = 0u; y < 4u; ++y)
                for (uint32_t x = 0u; x < 4u; ++x)
                {
                    texels[y][x] = 0x80000000u | ((x * 70u + y * 9u) & 0xFFu) | (((y * 80u + 5u) & 0xFFu) << 8) |
                                   (((x * 13u + y * 50u) & 0xFFu) << 16);
                    writeReferencePSMCT32Pixel(vram, kTexTbp, 1u, x, y, texels[y][x]);
                }

            gs.writeRegister(GS_REG_FRAME_1, kFrame);
            gs.writeRegister(GS_REG_ZBUF_1, kZbuf);
            gs.writeRegister(GS_REG_SCISSOR_1, (7ull << 16) | (7ull << 48));
            gs.writeRegister(GS_REG_XYOFFSET_1, 0ull);
            gs.writeRegister(GS_REG_TEST_1, 0x30000ull);
            gs.writeRegister(GS_REG_ALPHA_1, 0ull);
            gs.writeRegister(GS_REG_TEX0_1, kTex0 | (1ull << 35)); // DECAL: output the filtered texel
            gs.writeRegister(GS_REG_TEX1_1, 1ull << 5);            // MMAG linear
            gs.writeRegister(GS_REG_CLAMP_1, 1ull);                 // CLAMP in U, REPEAT in V
            gs.writeRegister(GS_REG_PRIM, kPrim);
            gs.writeRegister(GS_REG_RGBAQ, 0x80808080ull);
            gs.writeRegister(GS_REG_UV, 0ull);
            gs.writeRegister(GS_REG_XYZ2, 0ull);
            gs.writeRegister(GS_REG_UV, (64ull << 0) | (64ull << 16));
            gs.writeRegister(GS_REG_XYZ2, (static_cast<uint64_t>(8u << 4) << 0) | (static_cast<uint64_t>(8u << 4) << 16));

            // 2x magnification: pixel centres land on quarter texels, so every pixel blends four texels.
            auto axis = [](int pixel, bool clamp, int &c0, int &c1, float &frac)
            {
                const float texF = 0.0f + (4.0f - 0.0f) * ((static_cast<float>(pixel) + 0.5f) / 8.0f);
                const uint16_t fixed = static_cast<uint16_t>(static_cast<int>((texF * 16.0f) + 0.5f));
                const float sample = static_cast<float>(fixed) / 16.0f - 0.5f;
                const int base = static_cast<int>(std::floor(sample));
                frac = sample - static_cast<float>(base);
                auto wrap = [&](int c) { return clamp ? std::clamp(c, 0, 3) : (c & 3); };
                c0 = wrap(base);
                c1 = wrap(base + 1);
            };
            auto lerp = [](uint32_t a, uint32_t b, uint32_t c, uint32_t d, int shift, float fx, float fy)
            {
                const float c00 = static_cast<float>((a >> shift) & 0xFFu);
                const float c10 = static_cast<float>((b >> shift) & 0xFFu);
                const float c01 = static_cast<float>((c >> shift) & 0xFFu);
                const float c11 = static_cast<float>((d >> shift) & 0xFFu);
                const float top = c00 + (c10 - c00) * fx;
                const float bottom = c01 + (c11 - c01) * fx;
                return static_cast<uint32_t>(std::clamp(static_cast<int>(std::lround(top + (bottom - top) * fy)), 0, 255)) << shift;
            };
            gs.writeRegister(GS_REG_FINISH, 0ull); // drawing may be batched until the GS is synchronized
            bool matches = true;
            for (int y = 0; y < 8; ++y)
                for (int x = 0; x < 8; ++x)
                {
                    int u0, u1, v0, v1;
                    float fx, fy;
                    axis(x, true, u0, u1, fx);
                    axis(y, false, v0, v1, fy);
                    uint32_t expected = 0u;
                    for (int shift : {0, 8, 16, 24})
                        expected |= lerp(texels[v0][u0], texels[v0][u1], texels[v1][u0], texels[v1][u1], shift, fx, fy);
                    if (readReferencePSMCT32Pixel(vram, 0u, 1u, static_cast<uint32_t>(x), static_cast<uint32_t>(y)) != expected)
                        matches = false;
                }
            t.IsTrue(matches, "every sprite pixel should be the bilinear blend of its clamped/repeated texel neighbours");
        });

        tc.Run("GS CLAMP modes transform texture coordinates before sampling", [](TestCase &t)
        {
            auto renderConstantUv = [](uint64_t clampReg,
                                       uint16_t fixedU,
                                       uint16_t fixedV) -> uint32_t
            {
                std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
                GS gs;
                gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

                constexpr uint32_t kTexTbp = 64u;
                constexpr uint32_t kTexel0 = 0x800000FFu;
                constexpr uint32_t kTexel1 = 0x8000FF00u;
                constexpr uint32_t kTexel2 = 0x80FF0000u;
                constexpr uint32_t kTexel3 = 0x80FFFFFFu;
                constexpr uint32_t kTexelV3 = 0x80FFFF00u;
                constexpr uint64_t kFrame =
                    (1ull << 16) |
                    (static_cast<uint64_t>(GS_PSM_CT32) << 24);
                constexpr uint64_t kZbuf = (1ull << 32);
                constexpr uint64_t kTex0 =
                    (static_cast<uint64_t>(kTexTbp) << 0) |
                    (1ull << 14) |
                    (static_cast<uint64_t>(GS_PSM_CT32) << 20) |
                    (2ull << 26) |
                    (2ull << 30) |
                    (1ull << 34) |
                    (1ull << 35);
                constexpr uint64_t kPrim =
                    static_cast<uint64_t>(GS_PRIM_TRIANGLE) |
                    (1ull << 4) |
                    (1ull << 8);
                constexpr uint64_t kRgbaq = 0x3F80000080808080ull;

                writeReferencePSMCT32Pixel(vram, kTexTbp, 1u, 0u, 0u, kTexel0);
                writeReferencePSMCT32Pixel(vram, kTexTbp, 1u, 1u, 0u, kTexel1);
                writeReferencePSMCT32Pixel(vram, kTexTbp, 1u, 2u, 0u, kTexel2);
                writeReferencePSMCT32Pixel(vram, kTexTbp, 1u, 3u, 0u, kTexel3);
                writeReferencePSMCT32Pixel(vram, kTexTbp, 1u, 0u, 3u, kTexelV3);

                gs.writeRegister(GS_REG_FRAME_1, kFrame);
                gs.writeRegister(GS_REG_ZBUF_1, kZbuf);
                gs.writeRegister(GS_REG_SCISSOR_1, (3ull << 16) | (3ull << 48));
                gs.writeRegister(GS_REG_XYOFFSET_1, 0ull);
                gs.writeRegister(GS_REG_TEST_1, 0x30000ull);
                gs.writeRegister(GS_REG_TEX0_1, kTex0);
                gs.writeRegister(GS_REG_CLAMP_1, clampReg);
                gs.writeRegister(GS_REG_PRIM, kPrim);
                gs.writeRegister(GS_REG_RGBAQ, kRgbaq);

                const uint64_t uv =
                    static_cast<uint64_t>(fixedU) |
                    (static_cast<uint64_t>(fixedV) << 16);
                gs.writeRegister(GS_REG_UV, uv);
                gs.writeRegister(GS_REG_XYZ2, 0ull);
                gs.writeRegister(GS_REG_UV, uv);
                gs.writeRegister(GS_REG_XYZ2, 32ull);
                gs.writeRegister(GS_REG_UV, uv);
                gs.writeRegister(GS_REG_XYZ2, (32ull << 16));

                gs.writeRegister(GS_REG_FINISH, 0ull); // drawing may be batched until the GS is synchronized
                return readReferencePSMCT32Pixel(vram, 0u, 1u, 0u, 0u);
            };

            constexpr uint64_t kClamp = 1ull;
            constexpr uint64_t kRegionClamp =
                2ull |
                (1ull << 4) |
                (2ull << 14);
            constexpr uint64_t kRegionRepeat =
                3ull |
                (1ull << 4) |
                (2ull << 14);

            t.Equals(renderConstantUv(0ull, 4u * 16u, 0u), 0x800000FFu,
                     "REPEAT should wrap texel 4 to texel 0 for a four-wide texture");
            t.Equals(renderConstantUv(0ull, 0u, 4u * 16u), 0x800000FFu,
                     "REPEAT should wrap texel row 4 to row 0 for a four-high texture");
            t.Equals(renderConstantUv(kClamp, 4u * 16u, 0u), 0x80FFFFFFu,
                     "CLAMP should hold texel 4 at the last texel");
            t.Equals(renderConstantUv(kRegionClamp, 3u * 16u, 0u), 0x80FF0000u,
                     "REGION_CLAMP should hold texel 3 at MAXU=2");
            t.Equals(renderConstantUv(kRegionRepeat, 4u * 16u, 0u), 0x80FF0000u,
                     "REGION_REPEAT should calculate (U & UMSK) | UFIX");
        });

        tc.Run("GS STQ triangle interpolation divides homogeneous coordinates after DDA", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            constexpr uint32_t kTexTbp = 64u;
            constexpr uint64_t kFrame =
                (1ull << 16) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 24);
            constexpr uint64_t kZbuf = (1ull << 32);
            constexpr uint64_t kTex0 =
                (static_cast<uint64_t>(kTexTbp) << 0) |
                (1ull << 14) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 20) |
                (2ull << 26) |
                (1ull << 34) |
                (1ull << 35);
            constexpr uint64_t kPrim =
                static_cast<uint64_t>(GS_PRIM_TRIANGLE) |
                (1ull << 4);
            constexpr uint32_t kAffineTexel = 0x800000FFu;
            constexpr uint32_t kHomogeneousTexel = 0x8000FF00u;

            auto packFloat = [](float value) -> uint32_t
            {
                uint32_t bits = 0u;
                std::memcpy(&bits, &value, sizeof(bits));
                return bits;
            };
            auto packSt = [&](float s, float tVal) -> uint64_t
            {
                return static_cast<uint64_t>(packFloat(s)) |
                       (static_cast<uint64_t>(packFloat(tVal)) << 32);
            };
            auto packRgbaq = [&](float q) -> uint64_t
            {
                return 0x80808080ull |
                       (static_cast<uint64_t>(packFloat(q)) << 32);
            };

            writeReferencePSMCT32Pixel(vram, kTexTbp, 1u, 1u, 0u, kAffineTexel);
            writeReferencePSMCT32Pixel(vram, kTexTbp, 1u, 2u, 0u, kHomogeneousTexel);

            gs.writeRegister(GS_REG_FRAME_1, kFrame);
            gs.writeRegister(GS_REG_ZBUF_1, kZbuf);
            gs.writeRegister(GS_REG_SCISSOR_1, (4ull << 16) | (4ull << 48));
            gs.writeRegister(GS_REG_XYOFFSET_1, 0ull);
            gs.writeRegister(GS_REG_TEST_1, 0x30000ull);
            gs.writeRegister(GS_REG_TEX0_1, kTex0);
            gs.writeRegister(GS_REG_CLAMP_1, 1ull);
            gs.writeRegister(GS_REG_PRIM, kPrim);

            gs.writeRegister(GS_REG_ST, packSt(0.0f, 0.0f));
            gs.writeRegister(GS_REG_RGBAQ, packRgbaq(1.0f));
            gs.writeRegister(GS_REG_XYZ2, 0ull);
            gs.writeRegister(GS_REG_ST, packSt(2.0f, 0.0f));
            gs.writeRegister(GS_REG_RGBAQ, packRgbaq(2.0f));
            gs.writeRegister(GS_REG_XYZ2, 64ull);
            gs.writeRegister(GS_REG_ST, packSt(0.0f, 0.0f));
            gs.writeRegister(GS_REG_RGBAQ, packRgbaq(1.0f));
            gs.writeRegister(GS_REG_XYZ2, (64ull << 16));

            gs.writeRegister(GS_REG_FINISH, 0ull); // drawing may be batched until the GS is synchronized
            const uint32_t pixel =
                readReferencePSMCT32Pixel(vram, 0u, 1u, 1u, 1u);
            t.Equals(pixel, kHomogeneousTexel,
                     "the DDA should interpolate S=0.75 and Q=1.375, selecting texel 2 after S/Q");
        });

        tc.Run("GS alpha-test AFAIL independently masks framebuffer and depth", [](TestCase &t)
        {
            constexpr uint32_t kInitialFramebuffer = 0xAB030201u;
            constexpr uint32_t kInitialDepth = 0x11111111u;
            constexpr uint64_t kTestBase =
                1ull |                  // ATE
                (5ull << 1) |           // ATST = GEQUAL
                (0x80ull << 4) |       // AREF
                (1ull << 16) |         // ZTE
                (1ull << 17);          // ZTST = ALWAYS

            const GsPixelTestResult keep =
                drawGsPixelForTests(GS_PSM_CT32, kTestBase | (0ull << 12), false,
                                    kInitialFramebuffer, kInitialDepth, 0x00u);
            t.Equals(keep.framebuffer, kInitialFramebuffer,
                     "AFAIL=KEEP should preserve the framebuffer");
            t.Equals(keep.depth, kInitialDepth,
                     "AFAIL=KEEP should preserve depth");

            const GsPixelTestResult framebufferOnly =
                drawGsPixelForTests(GS_PSM_CT32, kTestBase | (1ull << 12), false,
                                    kInitialFramebuffer, kInitialDepth, 0x00u);
            t.Equals(framebufferOnly.framebuffer, 0x00563412u,
                     "AFAIL=FB_ONLY should update RGBA");
            t.Equals(framebufferOnly.depth, kInitialDepth,
                     "AFAIL=FB_ONLY should preserve depth");

            const GsPixelTestResult depthOnly =
                drawGsPixelForTests(GS_PSM_CT32, kTestBase | (2ull << 12), false,
                                    kInitialFramebuffer, kInitialDepth, 0x00u);
            t.Equals(depthOnly.framebuffer, kInitialFramebuffer,
                     "AFAIL=ZB_ONLY should preserve the framebuffer");
            t.Equals(depthOnly.depth, 0x22222222u,
                     "AFAIL=ZB_ONLY should update depth");

            const GsPixelTestResult rgbOnly =
                drawGsPixelForTests(GS_PSM_CT32, kTestBase | (3ull << 12), false,
                                    kInitialFramebuffer, kInitialDepth, 0x00u);
            t.Equals(rgbOnly.framebuffer, 0xAB563412u,
                     "AFAIL=RGB_ONLY should preserve destination alpha on CT32");
            t.Equals(rgbOnly.depth, kInitialDepth,
                     "AFAIL=RGB_ONLY should preserve depth");
        });

        tc.Run("GS RGB_ONLY falls back to FB_ONLY outside CT32", [](TestCase &t)
        {
            constexpr uint32_t kInitialDepth = 0x11111111u;
            constexpr uint64_t kTest =
                1ull |
                (5ull << 1) |
                (0x80ull << 4) |
                (3ull << 12) |
                (1ull << 16) |
                (1ull << 17);

            const GsPixelTestResult ct24 =
                drawGsPixelForTests(GS_PSM_CT24, kTest, false,
                                    0x00030201u, kInitialDepth, 0x00u);
            t.Equals(ct24.framebuffer, 0x00563412u,
                     "RGB_ONLY should write the full CT24 framebuffer pixel");
            t.Equals(ct24.depth, kInitialDepth,
                     "RGB_ONLY-as-FB_ONLY should preserve CT24 depth");

            const GsPixelTestResult ct16 =
                drawGsPixelForTests(GS_PSM_CT16, kTest, false,
                                    0x8001u, kInitialDepth, 0x00u);
            t.Equals(ct16.framebuffer, 0x28C2u,
                     "RGB_ONLY should write RGB and alpha for CT16");
            t.Equals(ct16.depth, kInitialDepth,
                     "RGB_ONLY-as-FB_ONLY should preserve CT16 depth");
        });

        tc.Run("GS ZMSK suppresses depth without suppressing framebuffer writes", [](TestCase &t)
        {
            constexpr uint64_t kTest =
                1ull |
                (5ull << 1) |
                (0x80ull << 4) |
                (1ull << 16) |
                (1ull << 17);
            const GsPixelTestResult result =
                drawGsPixelForTests(GS_PSM_CT32, kTest, true,
                                    0xAB030201u, 0x11111111u, 0x80u);

            t.Equals(result.framebuffer, 0x80563412u,
                     "a passing alpha test should write the framebuffer");
            t.Equals(result.depth, 0x11111111u,
                     "ZMSK should preserve depth");
        });

        tc.Run("GS DATE and DATM inspect the framebuffer-format alpha bit", [](TestCase &t)
        {
            constexpr uint32_t kInitialDepth = 0x11111111u;
            constexpr uint64_t kTestBase =
                (1ull << 14) |          // DATE
                (1ull << 16) |          // ZTE
                (1ull << 17);           // ZTST = ALWAYS

            const GsPixelTestResult ct32ZeroPass =
                drawGsPixelForTests(GS_PSM_CT32, kTestBase, false,
                                    0x00030201u, kInitialDepth, 0x80u);
            t.Equals(ct32ZeroPass.framebuffer, 0x80563412u,
                     "DATM=0 should accept a clear CT32 alpha bit");
            t.Equals(ct32ZeroPass.depth, 0x22222222u,
                     "a passing CT32 DATE should allow depth");

            const GsPixelTestResult ct32OneFail =
                drawGsPixelForTests(GS_PSM_CT32, kTestBase, false,
                                    0x80030201u, kInitialDepth, 0x80u);
            t.Equals(ct32OneFail.framebuffer, 0x80030201u,
                     "DATM=0 should reject a set CT32 alpha bit");
            t.Equals(ct32OneFail.depth, kInitialDepth,
                     "a failing CT32 DATE should reject depth");

            const GsPixelTestResult ct32OnePass =
                drawGsPixelForTests(GS_PSM_CT32, kTestBase | (1ull << 15), false,
                                    0x80030201u, kInitialDepth, 0x80u);
            t.Equals(ct32OnePass.framebuffer, 0x80563412u,
                     "DATM=1 should accept a set CT32 alpha bit");

            const GsPixelTestResult ct16ZeroPass =
                drawGsPixelForTests(GS_PSM_CT16, kTestBase, false,
                                    0x0001u, kInitialDepth, 0x80u);
            t.Equals(ct16ZeroPass.framebuffer, 0xA8C2u,
                     "DATM=0 should accept a clear CT16 alpha bit");

            const GsPixelTestResult ct16OneFail =
                drawGsPixelForTests(GS_PSM_CT16, kTestBase, false,
                                    0x8001u, kInitialDepth, 0x80u);
            t.Equals(ct16OneFail.framebuffer, 0x8001u,
                     "DATM=0 should reject a set CT16 alpha bit");
            t.Equals(ct16OneFail.depth, kInitialDepth,
                     "a failing CT16 DATE should reject depth");

            const GsPixelTestResult ct16OnePass =
                drawGsPixelForTests(GS_PSM_CT16, kTestBase | (1ull << 15), false,
                                    0x8001u, kInitialDepth, 0x80u);
            t.Equals(ct16OnePass.framebuffer, 0xA8C2u,
                     "DATM=1 should accept a set CT16 alpha bit");

            const GsPixelTestResult ct24DatmZero =
                drawGsPixelForTests(GS_PSM_CT24, kTestBase, false,
                                    0x00030201u, kInitialDepth, 0x80u);
            const GsPixelTestResult ct24DatmOne =
                drawGsPixelForTests(GS_PSM_CT24, kTestBase | (1ull << 15), false,
                                    0x00030201u, kInitialDepth, 0x80u);
            t.Equals(ct24DatmZero.framebuffer, 0x00563412u,
                     "CT24 DATE should pass for DATM=0");
            t.Equals(ct24DatmOne.framebuffer, 0x00563412u,
                     "CT24 DATE should pass for DATM=1");
            t.Equals(ct24DatmOne.depth, 0x22222222u,
                     "CT24 DATE should not block depth");
        });

        tc.Run("GS triangle fan subpixel quad fills rows without interior holes", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            constexpr uint64_t kFrame =
                (0ull << 0) |
                (1ull << 16) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 24);
            constexpr uint64_t kZbuf = (1ull << 32);
            constexpr uint64_t kScissor =
                (0ull << 0) |
                (31ull << 16) |
                (0ull << 32) |
                (31ull << 48);
            constexpr uint64_t kPrim =
                static_cast<uint64_t>(GS_PRIM_TRIFAN);
            constexpr uint64_t kRgbaq =
                0xFFull |
                (0xFFull << 8) |
                (0xFFull << 16) |
                (0x80ull << 24) |
                (0x3F800000ull << 32); // q = 1.0f
            auto makeXyzf = [](uint16_t x, uint16_t y) -> uint64_t
            {
                return static_cast<uint64_t>(x) |
                       (static_cast<uint64_t>(y) << 16);
            };

            gs.writeRegister(GS_REG_FRAME_1, kFrame);
            gs.writeRegister(GS_REG_ZBUF_1, kZbuf);
            gs.writeRegister(GS_REG_SCISSOR_1, kScissor);
            gs.writeRegister(GS_REG_XYOFFSET_1, 0ull);
            gs.writeRegister(GS_REG_TEST_1, 0x30000ull);
            gs.writeRegister(GS_REG_PRIM, kPrim);
            gs.writeRegister(GS_REG_RGBAQ, kRgbaq);
            gs.writeRegister(GS_REG_XYZF2, makeXyzf(102u, 102u));
            gs.writeRegister(GS_REG_XYZF2, makeXyzf(420u, 102u));
            gs.writeRegister(GS_REG_XYZF2, makeXyzf(420u, 420u));
            gs.writeRegister(GS_REG_XYZF2, makeXyzf(102u, 420u));

            gs.writeRegister(GS_REG_FINISH, 0ull); // drawing may be batched until the GS is synchronized
            bool sawFilledRow = false;
            for (uint32_t y = 6u; y <= 26u; ++y)
            {
                int first = -1;
                int last = -1;
                for (uint32_t x = 6u; x <= 26u; ++x)
                {
                    const size_t offset = (static_cast<size_t>(y) * 64u + static_cast<size_t>(x)) * 4u;
                    uint32_t pixel = 0u;
                    std::memcpy(&pixel, vram.data() + offset, sizeof(pixel));
                    if ((pixel & 0x00FFFFFFu) != 0u)
                    {
                        if (first < 0)
                        {
                            first = static_cast<int>(x);
                        }
                        last = static_cast<int>(x);
                    }
                }

                if (first < 0 || last < 0)
                {
                    continue;
                }

                sawFilledRow = true;
                for (int x = first; x <= last; ++x)
                {
                    const size_t offset = (static_cast<size_t>(y) * 64u + static_cast<size_t>(x)) * 4u;
                    uint32_t pixel = 0u;
                    std::memcpy(&pixel, vram.data() + offset, sizeof(pixel));
                    if ((pixel & 0x00FFFFFFu) == 0u)
                    {
                        t.Fail("triangle fan quad should not leave interior holes within a covered row");
                        break;
                    }
                }
            }

            t.IsTrue(sawFilledRow,
                     "triangle fan quad should light at least one framebuffer row");
        });

        tc.Run("sceGsExecLoadImage passes the libgraph block address through to BITBLTBUF", [](TestCase &t)
        {
            PS2Runtime runtime;
            t.IsTrue(runtime.memory().initialize(), "PS2Memory initialize should succeed");
            uint8_t *rdram = runtime.memory().getRDRAM();

            // Mana Khemia fills sceGsLoadImage once, then patches BITBLTBUF in place before each upload.
            constexpr uint32_t kImageAddr = 0x4000u;
            constexpr uint32_t kSrcAddr = 0x5000u;
            R5900Context defCtx{};
            setRegU32(defCtx, 4, kImageAddr);
            setRegU32(defCtx, 5, 0u);     // dbp
            setRegU32(defCtx, 6, 1u);     // dbw
            setRegU32(defCtx, 7, 0x02u);  // PSMCT16
            setRegU32(defCtx, 8, 0u);
            setRegU32(defCtx, 9, 0u);
            setRegU32(defCtx, 10, 16u);
            setRegU32(defCtx, 11, 16u);
            ps2_stubs::sceGsSetDefLoadImage(rdram, &defCtx, &runtime);
            uint64_t structBitbltbuf = 0u;
            std::memcpy(&structBitbltbuf, rdram + kImageAddr + 0x10u, sizeof(structBitbltbuf));
            t.Equals(structBitbltbuf >> 56u, 0x02ull, "sceGsSetDefLoadImage should store DPSM in the libgraph BITBLTBUF slot");
            structBitbltbuf = (structBitbltbuf & ~(0x3FFFull << 32u)) | (11202ull << 32u);
            std::memcpy(rdram + kImageAddr + 0x10u, &structBitbltbuf, sizeof(structBitbltbuf));

            R5900Context loadCtx{};
            setRegU32(loadCtx, 4, kImageAddr);
            setRegU32(loadCtx, 5, kSrcAddr);
            ps2_stubs::sceGsExecLoadImage(rdram, &loadCtx, &runtime);

            uint64_t bitbltbuf = 0u;
            std::memcpy(&bitbltbuf, rdram + runtime.guestHeapBase() + 16u, sizeof(bitbltbuf));
            t.Equals(static_cast<uint32_t>((bitbltbuf >> 32u) & 0x3FFFu), 11202u,
                     "BITBLTBUF.DBP should be the block address the game passed");
        });

        tc.Run("sceGsExecLoadImage sizes PSMT4HH uploads at four bits per pixel", [](TestCase &t)
        {
            PS2Runtime runtime;
            t.IsTrue(runtime.memory().initialize(), "PS2Memory initialize should succeed");
            uint8_t *rdram = runtime.memory().getRDRAM();

            // Mana Khemia's font sheet is a 512x512 PSMT4HH image; transfers pack it at 4 bpp.
            constexpr uint32_t kImageAddr = 0x4000u;
            constexpr uint32_t kSrcAddr = 0x5000u;
            const GsImageMem image{0u, 0u, 16u, 16u, 0u, 1u, 0x2Cu};
            writeGsImageTest(rdram, kImageAddr, image);
            std::memset(rdram + kSrcAddr, 0x31, 16u * 16u / 2u);

            R5900Context loadCtx{};
            setRegU32(loadCtx, 4, kImageAddr);
            setRegU32(loadCtx, 5, kSrcAddr);
            ps2_stubs::sceGsExecLoadImage(rdram, &loadCtx, &runtime);

            uint64_t imageTag = 0u;
            std::memcpy(&imageTag, rdram + runtime.guestHeapBase() + 5u * 16u, sizeof(imageTag));
            t.Equals(imageTag & 0x7FFFull, 8ull, "a 16x16 PSMT4HH image is 128 bytes, eight quadwords");
            t.Equals(runtime.gs().ReadVram(0x2Cu, 0u, 1u, 0u, 0u), 1u, "the first texel should land in the high nibble plane");
            t.Equals(runtime.gs().ReadVram(0x2Cu, 0u, 1u, 1u, 0u), 3u, "the second texel comes from the upper half of the byte");
        });

        // The game's own library asks for an image like this: through VIF1, which it then turns round. It is how a photograph gets to the album.
        tc.Run("an image goes back to memory through VIF1, by its DMA and by its FIFO", [](TestCase &t)
        {
            PS2Runtime runtime;
            t.IsTrue(runtime.memory().initialize(), "runtime memory initialize should succeed");
            PS2Memory &memory = runtime.memory();
            uint8_t *const rdram = memory.getRDRAM();
            constexpr uint32_t kImage = 0x4000u, kFrom = 0x5000u, kTo = 0x6000u, kPacket = 0x7000u, kVif1 = 0x10009000u;

            uint8_t pixels[64];
            for (uint32_t i = 0u; i < sizeof(pixels); ++i)
                pixels[i] = static_cast<uint8_t>(i * 3u + 1u);
            writeGsImageTest(rdram, kImage, GsImageMem{0u, 0u, 8u, 2u, 0u, 1u, 0u});
            std::memcpy(rdram + kFrom, pixels, sizeof(pixels));
            R5900Context load{};
            setRegU32(load, 4, kImage);
            setRegU32(load, 5, kFrom);
            ps2_stubs::sceGsExecLoadImage(rdram, &load, &runtime);

            const uint32_t codes[4] = {0u, 0x06008000u, 0x13000000u, 0x50000006u}; // NOP, MSKPATH3, FLUSHA, DIRECT
            const uint64_t packet[12] = {5u | (1ull << 15u) | (1ull << 60u), 0xEu, 1ull << 16u, 0x50u, 0u, 0x51u, 8u | (2ull << 32u), 0x52u, 0u, 0x61u, 1u, 0x53u};
            std::memcpy(rdram + kPacket, codes, sizeof(codes));
            std::memcpy(rdram + kPacket + 16u, packet, sizeof(packet));
            const auto move = [&memory](uint32_t address, uint32_t quadwords, uint32_t control)
            {
                memory.writeIORegister(kVif1 + 0x20u, quadwords);
                memory.writeIORegister(kVif1 + 0x10u, address);
                memory.writeIORegister(kVif1, control);
                memory.processPendingTransfers();
                return (memory.readIORegister(kVif1) & 0x100u) == 0u;
            };
            const auto turn = [&memory](bool towardsMemory)
            {
                memory.writeIORegister(0x10003C00u, towardsMemory ? 1u << 23u : 0u); // VIF1_STAT.FDR
                memory.gs().busdir = towardsMemory ? 1u : 0u;
            };

            t.IsTrue(move(kPacket, 7u, 0x101u), "the packet that asks for it is sent");
            turn(true);
            std::memset(rdram + kTo, 0xAA, 96u);
            t.IsTrue(move(kTo, 3u, 0x100u), "the DMA towards memory ends");
            t.IsTrue(std::memcmp(rdram + kTo, pixels, 48u) == 0, "and brings the first points");
            t.IsTrue(rdram[kTo + 48u] == 0xAAu, "and no more than it was asked for");
            t.IsTrue((memory.readIORegister(0x10003C00u) & 0x1F000000u) != 0u, "the FIFO says that there is more");
            uint8_t rest[16];
            _mm_storeu_si128(reinterpret_cast<__m128i *>(rest), memory.read128(0x10005000u));
            t.IsTrue(std::memcmp(rest, pixels + 48u, sizeof(rest)) == 0, "which are the last ones");
            turn(false);
            t.IsTrue((memory.readIORegister(0x10003C00u) & 0x1F000000u) == 0u, "and back as it was, nothing");
            t.IsTrue(move(kPacket, 7u, 0x101u), "when VIF1 goes towards the GS again, it takes packets as always");
            t.IsTrue(std::memcmp(rdram + kPacket + 16u, packet, sizeof(packet)) == 0, "and leaves memory alone");
        });

        tc.Run("sceGsExecLoadImage and sceGsExecStoreImage roundtrip and free guest packets", [](TestCase &t)
        {
            PS2Runtime runtime;
            t.IsTrue(runtime.memory().initialize(), "runtime memory initialize should succeed");
            uint8_t *const rdram = runtime.memory().getRDRAM();
            constexpr uint32_t kImageAddr = 0x4000u;
            constexpr uint32_t kSrcAddr = 0x5000u;
            constexpr uint32_t kDstAddr = 0x6000u;

            const GsImageMem image{0u, 0u, 2u, 2u, 0u, 1u, 0u};
            const uint8_t pixels[16] = {
                0x10u, 0x20u, 0x30u, 0x40u,
                0x50u, 0x60u, 0x70u, 0x80u,
                0x90u, 0xA0u, 0xB0u, 0xC0u,
                0xD0u, 0xE0u, 0xF0u, 0xFFu,
            };

            writeGsImageTest(rdram, kImageAddr, image);
            std::memcpy(rdram + kSrcAddr, pixels, sizeof(pixels));

            R5900Context loadCtx{};
            setRegU32(loadCtx, 4, kImageAddr);
            setRegU32(loadCtx, 5, kSrcAddr);
            ps2_stubs::sceGsExecLoadImage(rdram, &loadCtx, &runtime);
            t.Equals(static_cast<int32_t>(getRegU32Test(loadCtx, 2)), 0,
                     "sceGsExecLoadImage should succeed for a simple CT32 upload");
            uint64_t loadTag = 0u;
            std::memcpy(&loadTag, rdram + runtime.guestHeapBase(), sizeof(loadTag));
            t.Equals(loadTag, 0x1000000000008004ull,
                     "sceGsExecLoadImage should populate the packed A+D GIF tag in guest RAM");
            uint64_t loadReg1 = 0u;
            uint64_t loadReg2 = 0u;
            uint64_t loadReg3 = 0u;
            uint64_t loadReg4 = 0u;
            std::memcpy(&loadReg1, rdram + runtime.guestHeapBase() + 24u, sizeof(loadReg1));
            std::memcpy(&loadReg2, rdram + runtime.guestHeapBase() + 40u, sizeof(loadReg2));
            std::memcpy(&loadReg3, rdram + runtime.guestHeapBase() + 56u, sizeof(loadReg3));
            std::memcpy(&loadReg4, rdram + runtime.guestHeapBase() + 72u, sizeof(loadReg4));
            t.Equals(loadReg1, 0x50ull, "sceGsExecLoadImage should encode BITBLTBUF as A+D register 0x50");
            t.Equals(loadReg2, 0x51ull, "sceGsExecLoadImage should encode TRXPOS as A+D register 0x51");
            t.Equals(loadReg3, 0x52ull, "sceGsExecLoadImage should encode TRXREG as A+D register 0x52");
            t.Equals(loadReg4, 0x53ull, "sceGsExecLoadImage should encode TRXDIR as A+D register 0x53");
            expectGuestHeapReusable(t, runtime,
                                    "sceGsExecLoadImage should free its temporary GIF packet");

            R5900Context storeCtx{};
            setRegU32(storeCtx, 4, kImageAddr);
            setRegU32(storeCtx, 5, kDstAddr);
            ps2_stubs::sceGsExecStoreImage(rdram, &storeCtx, &runtime);
            t.Equals(static_cast<int32_t>(getRegU32Test(storeCtx, 2)), 0,
                     "sceGsExecStoreImage should succeed for a matching CT32 readback");
            uint64_t storeTag = 0u;
            std::memcpy(&storeTag, rdram + runtime.guestHeapBase(), sizeof(storeTag));
            t.Equals(storeTag, 0x1000000000008004ull,
                     "sceGsExecStoreImage should populate the packed A+D GIF tag in guest RAM");
            uint64_t storeReg1 = 0u;
            uint64_t storeReg2 = 0u;
            uint64_t storeReg3 = 0u;
            uint64_t storeReg4 = 0u;
            std::memcpy(&storeReg1, rdram + runtime.guestHeapBase() + 24u, sizeof(storeReg1));
            std::memcpy(&storeReg2, rdram + runtime.guestHeapBase() + 40u, sizeof(storeReg2));
            std::memcpy(&storeReg3, rdram + runtime.guestHeapBase() + 56u, sizeof(storeReg3));
            std::memcpy(&storeReg4, rdram + runtime.guestHeapBase() + 72u, sizeof(storeReg4));
            t.Equals(storeReg1, 0x50ull, "sceGsExecStoreImage should encode BITBLTBUF as A+D register 0x50");
            t.Equals(storeReg2, 0x51ull, "sceGsExecStoreImage should encode TRXPOS as A+D register 0x51");
            t.Equals(storeReg3, 0x52ull, "sceGsExecStoreImage should encode TRXREG as A+D register 0x52");
            t.Equals(storeReg4, 0x53ull, "sceGsExecStoreImage should encode TRXDIR as A+D register 0x53");
            expectGuestHeapReusable(t, runtime,
                                    "sceGsExecStoreImage should free its temporary GIF packet");

            bool roundtripOk = true;
            size_t mismatchIndex = 0u;
            for (size_t i = 0; i < sizeof(pixels); ++i)
            {
                if (rdram[kDstAddr + i] != pixels[i])
                {
                    roundtripOk = false;
                    mismatchIndex = i;
                    break;
                }
            }
            if (!roundtripOk)
            {
                t.Fail("sceGsExecLoadImage/sceGsExecStoreImage should roundtrip CT32 pixel data "
                       "(first mismatch at byte " + std::to_string(mismatchIndex) +
                       ", got " + std::to_string(rdram[kDstAddr + mismatchIndex]) +
                       ", expected " + std::to_string(pixels[mismatchIndex]) + ")");
            }
        });

        tc.Run("sceGifPkRefLoadImage seeds A+D GIFtag nloop once (no double-count)", [](TestCase &t)
        {
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0u);
            PS2Runtime runtime;
            R5900Context ctx{};

            constexpr uint32_t stateAddr = 0x1000u;
            constexpr uint32_t baseAddr = 0x2000u;
            constexpr uint32_t spAddr = 0x8000u;

            setRegU32(ctx, 4, stateAddr);
            setRegU32(ctx, 5, baseAddr);
            ps2_stubs::sceGifPkInit(rdram.data(), &ctx, &runtime);

            setRegU32(ctx, 29, spAddr);
            const uint32_t width = 16u;
            const uint32_t height = 1u;
            std::memcpy(rdram.data() + spAddr, &width, sizeof(width));
            std::memcpy(rdram.data() + spAddr + 8u, &height, sizeof(height));

            const uint32_t dbp = 0x3fc0u;
            const uint32_t dpsm = 0u;
            const uint32_t dbw = 1u;
            const uint32_t dataAddr = 0u;
            const uint32_t dsax = 0u;
            const uint32_t dsay = 0u;

            setRegU32(ctx, 4, stateAddr);
            setRegU32(ctx, 5, dbp);
            setRegU32(ctx, 6, dpsm);
            setRegU32(ctx, 7, dbw);
            setRegU32(ctx, 8, dataAddr);
            setRegU32(ctx, 9, 0u); // qwcRemaining: setup only, no image body
            setRegU32(ctx, 10, dsax);
            setRegU32(ctx, 11, dsay);
            ps2_stubs::sceGifPkRefLoadImage(rdram.data(), &ctx, &runtime);

            uint64_t tagLo = 0u;
            uint64_t tagHi = 0u;
            std::memcpy(&tagLo, rdram.data() + baseAddr + 16u, sizeof(tagLo));
            std::memcpy(&tagHi, rdram.data() + baseAddr + 24u, sizeof(tagHi));
            t.Equals(tagLo, static_cast<uint64_t>(0x1000000000000004ULL),
                      "header GIFtag lo must be nloop=4 nreg=1 A+D eop=0 (double-count would give ...0008)");
            t.Equals(tagHi, static_cast<uint64_t>(0xEULL),
                      "header GIFtag hi must be A+D register descriptor 0xE");

            uint64_t reg1Desc = 0u;
            uint64_t reg2Desc = 0u;
            uint64_t reg3Desc = 0u;
            uint64_t reg4Desc = 0u;
            std::memcpy(&reg1Desc, rdram.data() + baseAddr + 32u + 0u * 16u + 8u, sizeof(reg1Desc));
            std::memcpy(&reg2Desc, rdram.data() + baseAddr + 32u + 1u * 16u + 8u, sizeof(reg2Desc));
            std::memcpy(&reg3Desc, rdram.data() + baseAddr + 32u + 2u * 16u + 8u, sizeof(reg3Desc));
            std::memcpy(&reg4Desc, rdram.data() + baseAddr + 32u + 3u * 16u + 8u, sizeof(reg4Desc));
            t.Equals(reg1Desc, static_cast<uint64_t>(0x50ULL), "first register qword should be BITBLTBUF (0x50)");
            t.Equals(reg2Desc, static_cast<uint64_t>(0x51ULL), "second register qword should be TRXPOS (0x51)");
            t.Equals(reg3Desc, static_cast<uint64_t>(0x52ULL), "third register qword should be TRXREG (0x52)");
            t.Equals(reg4Desc, static_cast<uint64_t>(0x53ULL), "fourth register qword should be TRXDIR (0x53)");

            uint64_t reg1Payload = 0u;
            uint64_t reg2Payload = 0u;
            uint64_t reg3Payload = 0u;
            uint64_t reg4Payload = 0u;
            std::memcpy(&reg1Payload, rdram.data() + baseAddr + 32u + 0u * 16u + 0u, sizeof(reg1Payload));
            std::memcpy(&reg2Payload, rdram.data() + baseAddr + 32u + 1u * 16u + 0u, sizeof(reg2Payload));
            std::memcpy(&reg3Payload, rdram.data() + baseAddr + 32u + 2u * 16u + 0u, sizeof(reg3Payload));
            std::memcpy(&reg4Payload, rdram.data() + baseAddr + 32u + 3u * 16u + 0u, sizeof(reg4Payload));
            // BITBLTBUF: dbp=0x3fc0 (bits 32-45), dbw=1 (bits 48-53), dpsm=0 (bits 56-61).
            t.Equals(reg1Payload, static_cast<uint64_t>(0x00013FC000000000ULL),
                      "BITBLTBUF payload must encode dbp=0x3fc0, dbw=1, dpsm=0");
            // TRXPOS: dsax=0, dsay=0.
            t.Equals(reg2Payload, static_cast<uint64_t>(0x0ULL),
                      "TRXPOS payload must encode dsax=0, dsay=0");
            // TRXREG: width=16 (bits 0-31), height=1 (bits 32-63).
            t.Equals(reg3Payload, static_cast<uint64_t>(0x0000000100000010ULL),
                      "TRXREG payload must encode width=16, height=1");
            // TRXDIR: host-to-local transfer, dir=0.
            t.Equals(reg4Payload, static_cast<uint64_t>(0x0ULL),
                      "TRXDIR payload must encode dir=0 (host-to-local)");
        });

        tc.Run("sceGifPk HLE stubs leave the open DMA tag QWC to a recompiled Terminate", [](TestCase &t)
        {
            // Mana Khemia's movie strip upload builds its chain with recompiled sceGifPkCnt/Terminate
            // around HLE sceGifPkAddGsAD/CloseGifTag; Terminate adds the QWC, as libpkt does.
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0u);
            PS2Runtime runtime;
            R5900Context ctx{};

            constexpr uint32_t stateAddr = 0x1000u;
            constexpr uint32_t tagAddr = 0x2000u;
            auto writeWord = [&](uint32_t addr, uint32_t value)
            { std::memcpy(rdram.data() + addr, &value, sizeof(value)); };
            auto readWord = [&](uint32_t addr)
            {
                uint32_t value = 0u;
                std::memcpy(&value, rdram.data() + addr, sizeof(value));
                return value;
            };

            // What the recompiled sceGifPkCnt leaves behind: CNT tag with QWC 0, pDmaTag set, pCurrent past it.
            writeWord(tagAddr, 0x10000000u);
            writeWord(stateAddr + 0u, tagAddr + 16u);
            writeWord(stateAddr + 4u, tagAddr);
            writeWord(stateAddr + 8u, tagAddr);

            std::memset(&ctx, 0, sizeof(ctx));
            setRegU32(ctx, 4, stateAddr);
            ctx.r[5] = _mm_set_epi64x(0x0Eull, 0x1000000000000000ull); // A+D GIFtag, NLOOP filled on close
            ps2_stubs::sceGifPkOpenGifTag(rdram.data(), &ctx, &runtime);

            const uint32_t regs[2] = {GS_REG_BITBLTBUF, GS_REG_TRXREG};
            for (uint32_t reg : regs)
            {
                std::memset(&ctx, 0, sizeof(ctx));
                setRegU32(ctx, 4, stateAddr);
                setRegU32(ctx, 5, reg);
                ps2_stubs::sceGifPkAddGsAD(rdram.data(), &ctx, &runtime);
            }

            std::memset(&ctx, 0, sizeof(ctx));
            setRegU32(ctx, 4, stateAddr);
            ps2_stubs::sceGifPkCloseGifTag(rdram.data(), &ctx, &runtime);

            t.Equals(readWord(tagAddr), 0x10000000u, "HLE GIF packet stubs must not write the open DMA tag's QWC");
            t.Equals(readWord(tagAddr + 16u) & 0x7FFFu, 2u, "CloseGifTag should still set the GIFtag NLOOP");

            // The recompiled sceGifPkTerminate: tag.word0 += (pCurrent - pDmaTag) / 16 - 1.
            const uint32_t current = readWord(stateAddr);
            writeWord(tagAddr, readWord(tagAddr) + ((current - tagAddr) >> 4u) - 1u);
            t.Equals(readWord(tagAddr), 0x10000003u, "Terminate should leave QWC 3 (GIFtag + two A+D), not double it");
        });

        tc.Run("sceGifPk HLE Terminate still sets the QWC of an all-HLE chain", [](TestCase &t)
        {
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0u);
            PS2Runtime runtime;
            R5900Context ctx{};

            constexpr uint32_t stateAddr = 0x1000u;
            constexpr uint32_t baseAddr = 0x2000u;

            setRegU32(ctx, 4, stateAddr);
            setRegU32(ctx, 5, baseAddr);
            ps2_stubs::sceGifPkInit(rdram.data(), &ctx, &runtime);

            std::memset(&ctx, 0, sizeof(ctx));
            setRegU32(ctx, 4, stateAddr);
            ps2_stubs::sceGifPkCnt(rdram.data(), &ctx, &runtime);

            std::memset(&ctx, 0, sizeof(ctx));
            setRegU32(ctx, 4, stateAddr);
            ctx.r[5] = _mm_set_epi64x(0x0Eull, 0x1000000000000000ull);
            ps2_stubs::sceGifPkOpenGifTag(rdram.data(), &ctx, &runtime);

            std::memset(&ctx, 0, sizeof(ctx));
            setRegU32(ctx, 4, stateAddr);
            setRegU32(ctx, 5, GS_REG_TEXFLUSH);
            ps2_stubs::sceGifPkAddGsAD(rdram.data(), &ctx, &runtime);

            std::memset(&ctx, 0, sizeof(ctx));
            setRegU32(ctx, 4, stateAddr);
            ps2_stubs::sceGifPkCloseGifTag(rdram.data(), &ctx, &runtime);

            std::memset(&ctx, 0, sizeof(ctx));
            setRegU32(ctx, 4, stateAddr);
            ps2_stubs::sceGifPkTerminate(rdram.data(), &ctx, &runtime);

            uint32_t tagWord = 0u;
            std::memcpy(&tagWord, rdram.data() + baseAddr, sizeof(tagWord));
            t.Equals(tagWord & 0xFFFFu, 2u, "HLE Terminate should close the CNT tag over GIFtag + one A+D");
            t.Equals(tagWord >> 28u, 1u, "the chain head should stay a CNT tag");
        });

        tc.Run("sceGsResetGraph frees its temporary GIF packet", [](TestCase &t)
        {
            PS2Runtime runtime;
            t.IsTrue(runtime.memory().initialize(), "runtime memory initialize should succeed");

            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0u);
            R5900Context ctx{};
            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 1u);
            setRegU32(ctx, 6, 2u);
            setRegU32(ctx, 7, 1u);
            ps2_stubs::sceGsResetGraph(rdram.data(), &ctx, &runtime);

            t.Equals(static_cast<int32_t>(getRegU32Test(ctx, 2)), 0,
                     "sceGsResetGraph should succeed in reset mode");
            expectGuestHeapReusable(t, runtime,
                                    "sceGsResetGraph should free its temporary GIF packet");
        });

        tc.Run("sceGsResetGraph sets the CRT through SetGsCrt and honours mode 5", [](TestCase &t)
        {
            PS2Runtime runtime;
            t.IsTrue(runtime.memory().initialize(), "runtime memory initialize should succeed");
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0u);
            auto &gs = runtime.memory().gs();
            gs.smode2 = 0u;
            gs.display2 = 0x1234ull;

            resetGraphForTest(rdram, runtime, 1u, 0u);
            t.Equals(gs.smode2, 1ull, "ResetGraph(0, interlace, NTSC, field) should program SMODE2 like SetGsCrt");
            t.Equals(gs.display2, 0x1234ull, "ResetGraph should not invent a DISPLAY; the display env sets it");

            // Mode 5 changes the CRT parameters without a reset; libgraph's zbuf placement follows them.
            R5900Context ctx{};
            setRegU32(ctx, 4, 5u);
            setRegU32(ctx, 5, 0u);
            setRegU32(ctx, 6, 2u);
            setRegU32(ctx, 7, 0u);
            ps2_stubs::sceGsResetGraph(rdram.data(), &ctx, &runtime);
            R5900Context zctx{};
            setRegU32(zctx, 4, GS_PSM_CT32);
            setRegU32(zctx, 5, 640u);
            setRegU32(zctx, 6, 448u);
            ps2_stubs::sceGszbufaddr(rdram.data(), &zctx, &runtime);
            t.Equals(getRegU32Test(zctx, 2), 280u, "mode 5 should switch libgraph to progressive (two buffers)");
            t.Equals(gs.smode2, 0ull, "mode 5 should reprogram SMODE2 too");
            resetGraphForTest(rdram, runtime, 1u, 1u);
        });

        tc.Run("sceGsSyncV resumes through the scheduler with deterministic field parity", [](TestCase &t)
        {
            PS2Runtime runtime;
            t.IsTrue(runtime.memory().initialize(), "runtime memory initialize should succeed");
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0u);

            R5900Context resetCtx{};
            setRegU32(resetCtx, 4, 0u);
            setRegU32(resetCtx, 5, 1u);
            setRegU32(resetCtx, 6, 2u);
            setRegU32(resetCtx, 7, 1u);
            ps2_stubs::sceGsResetGraph(rdram.data(), &resetCtx, &runtime);
            runtime.registerFunction(kGsSyncWait0Pc, testGsSyncWait0);
            runtime.registerFunction(kGsSyncResume0Pc, testGsSyncResume0);
            runtime.registerFunction(kGsSyncWait1Pc, testGsSyncWait1);
            runtime.registerFunction(kGsSyncResume1Pc, testGsSyncResume1);
            g_gsSyncFirstField.store(-1, std::memory_order_release);
            g_gsSyncSecondField.store(-1, std::memory_order_release);

            R5900Context mainContext{};
            mainContext.pc = kGsSyncWait0Pc;
            runtime.eeScheduler().reset(rdram.data(), mainContext);
            runtime.eeScheduler().run();

            t.Equals(g_gsSyncFirstField.load(std::memory_order_acquire), 0,
                     "first interlaced VBlank should report even field");
            t.Equals(g_gsSyncSecondField.load(std::memory_order_acquire), 1,
                     "second interlaced VBlank should report odd field");
        });

        tc.Run("sceGsSyncVCallback runs as a scheduler invocation on its callback stack", [](TestCase &t)
        {
            g_gsSyncCallbackHits.store(0u, std::memory_order_relaxed);
            g_gsSyncCallbackLastTick.store(0u, std::memory_order_relaxed);
            g_gsSyncCallbackSp.store(0u, std::memory_order_relaxed);
            g_gsSyncCallbackGp.store(0u, std::memory_order_relaxed);
            g_gsSyncCallbackPrevious.store(0xFFFFFFFFu, std::memory_order_relaxed);

            PS2Runtime runtime;
            t.IsTrue(runtime.memory().initialize(), "runtime memory initialize should succeed");
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0u);
            runtime.configureGuestHeap(0x01F00000u, 0x01F00000u);
            runtime.registerFunction(kGsCallbackMainPc, testGsCallbackMain);
            runtime.registerFunction(kGsCallbackResumePc, testGsCallbackResume);
            runtime.registerFunction(kGsCallbackPc, testGsSyncVCallback);

            R5900Context mainContext{};
            mainContext.pc = kGsCallbackMainPc;
            runtime.eeScheduler().reset(rdram.data(), mainContext);
            runtime.eeScheduler().run();

            t.Equals(g_gsSyncCallbackPrevious.load(std::memory_order_acquire), 0u,
                     "first callback registration should return no previous callback");
            t.Equals(g_gsSyncCallbackHits.load(std::memory_order_acquire), 1u,
                     "the callback should execute once at the next VBlank boundary");
            t.IsTrue(g_gsSyncCallbackLastTick.load(std::memory_order_acquire) > 0u,
                     "VSync callback should receive a positive tick value");
            t.Equals(g_gsSyncCallbackGp.load(std::memory_order_acquire), kGsCallbackGp,
                     "callback invocation should preserve the registered GP");
            const uint32_t callbackSp = g_gsSyncCallbackSp.load(std::memory_order_acquire);
            t.IsTrue(callbackSp >= 0x00080000u && callbackSp < 0x00100000u,
                     "callback invocation should use the reserved async stack pool below 1 MB");
            t.IsTrue(g_gsSyncCallbackSp.load(std::memory_order_acquire) != kGsCallbackCallerSp,
                     "callback invocation must not reuse the caller stack");
        });

        tc.Run("GS T4HL/T4HH shared-plane upload preserves both index planes via RMW", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            constexpr uint32_t kDbp = 64u;
            constexpr uint32_t kDbw = 1u;
            constexpr uint32_t kRrw = 8u;
            constexpr uint32_t kRrh = 8u;
            constexpr uint64_t kRect = (static_cast<uint64_t>(kRrw) << 0) | (static_cast<uint64_t>(kRrh) << 32);

            // Two independent, differing index patterns for the T4HL and T4HH planes.
            auto indexA = [](uint32_t x, uint32_t y) -> uint8_t
            {
                return static_cast<uint8_t>((x * 3u + y * 5u + 1u) & 0xFu);
            };
            auto indexB = [](uint32_t x, uint32_t y) -> uint8_t
            {
                return static_cast<uint8_t>((x * 7u + y * 2u + 9u) & 0xFu);
            };

            auto buildPacked = [&](const auto &indexFn) -> std::vector<uint8_t>
            {
                std::vector<uint8_t> packed((kRrw * kRrh) / 2u, 0u);
                for (uint32_t y = 0; y < kRrh; ++y)
                {
                    for (uint32_t x = 0; x < kRrw; x += 2u)
                    {
                        const uint8_t lo = indexFn(x, y) & 0xFu;
                        const uint8_t hi = indexFn(x + 1u, y) & 0xFu;
                        packed[(y * kRrw + x) / 2u] = static_cast<uint8_t>(lo | (hi << 4));
                    }
                }
                return packed;
            };

            const std::vector<uint8_t> packedA = buildPacked(indexA);
            const std::vector<uint8_t> packedB = buildPacked(indexB);

            constexpr uint64_t kUploadHLBitblt =
                (static_cast<uint64_t>(kDbp) << 32) |
                (static_cast<uint64_t>(kDbw) << 48) |
                (static_cast<uint64_t>(GS_PSM_T4HL) << 56);
            constexpr uint64_t kUploadHHBitblt =
                (static_cast<uint64_t>(kDbp) << 32) |
                (static_cast<uint64_t>(kDbw) << 48) |
                (static_cast<uint64_t>(GS_PSM_T4HH) << 56);

            gs.writeRegister(GS_REG_BITBLTBUF, kUploadHLBitblt);
            gs.writeRegister(GS_REG_TRXPOS, 0ull);
            gs.writeRegister(GS_REG_TRXREG, kRect);
            gs.writeRegister(GS_REG_TRXDIR, 0ull);

            std::vector<uint8_t> packetA;
            appendU64(packetA, makeGifTag(static_cast<uint16_t>(packedA.size() / 16u), GIF_FMT_IMAGE, 0u, true));
            appendU64(packetA, 0ull);
            packetA.insert(packetA.end(), packedA.begin(), packedA.end());
            gs.processGIFPacket(packetA.data(), static_cast<uint32_t>(packetA.size()));

            gs.writeRegister(GS_REG_BITBLTBUF, kUploadHHBitblt);
            gs.writeRegister(GS_REG_TRXPOS, 0ull);
            gs.writeRegister(GS_REG_TRXREG, kRect);
            gs.writeRegister(GS_REG_TRXDIR, 0ull);

            std::vector<uint8_t> packetB;
            appendU64(packetB, makeGifTag(static_cast<uint16_t>(packedB.size() / 16u), GIF_FMT_IMAGE, 0u, true));
            appendU64(packetB, 0ull);
            packetB.insert(packetB.end(), packedB.begin(), packedB.end());
            gs.processGIFPacket(packetB.data(), static_cast<uint32_t>(packetB.size()));

            bool planesMatch = true;
            bool memReadersMatch = true;
            for (uint32_t y = 0; y < kRrh; ++y)
            {
                for (uint32_t x = 0; x < kRrw; ++x)
                {
                    const uint32_t off = GSPSMCT32::addrPSMCT32(kDbp, kDbw, x, y);
                    uint32_t word = 0u;
                    std::memcpy(&word, vram.data() + off, sizeof(word));

                    const uint8_t expectedA = indexA(x, y);
                    const uint8_t expectedB = indexB(x, y);
                    const uint8_t gotA = static_cast<uint8_t>((word >> 24) & 0xFu);
                    const uint8_t gotB = static_cast<uint8_t>((word >> 28) & 0xFu);
                    if (gotA != expectedA || gotB != expectedB)
                        planesMatch = false;

                    const uint32_t memA = GSMem::ReadP4HL(vram.data(), kDbp, kDbw, x, y);
                    const uint32_t memB = GSMem::ReadP4HH(vram.data(), kDbp, kDbw, x, y);
                    if (memA != expectedA || memB != expectedB)
                        memReadersMatch = false;
                }
            }
            t.IsTrue(planesMatch,
                     "T4HL and T4HH uploads to the same shared CT32 word must not clobber each other's nibble");
            t.IsTrue(memReadersMatch,
                     "GSMem::ReadP4HL/ReadP4HH should agree with the raw shared-word nibble extraction");

            // --- T8H coverage: full-byte upload, round-trip via GSMem::ReadP8H, and the
            // --- clobber interaction when a later T4HL nibble upload lands on the same word.

            constexpr uint32_t kDbpT8H = 128u;
            constexpr uint32_t kDbwT8H = 1u;

            // Full 0..255 range so both nibbles of the uploaded byte vary independently.
            auto byteT8H = [](uint32_t x, uint32_t y) -> uint8_t
            {
                return static_cast<uint8_t>((x * 11u + y * 13u + 7u) & 0xFFu);
            };

            std::vector<uint8_t> packedT8H(kRrw * kRrh, 0u);
            for (uint32_t y = 0; y < kRrh; ++y)
            {
                for (uint32_t x = 0; x < kRrw; ++x)
                {
                    packedT8H[y * kRrw + x] = byteT8H(x, y);
                }
            }

            constexpr uint64_t kUploadT8HBitblt =
                (static_cast<uint64_t>(kDbpT8H) << 32) |
                (static_cast<uint64_t>(kDbwT8H) << 48) |
                (static_cast<uint64_t>(GS_PSM_T8H) << 56);

            gs.writeRegister(GS_REG_BITBLTBUF, kUploadT8HBitblt);
            gs.writeRegister(GS_REG_TRXPOS, 0ull);
            gs.writeRegister(GS_REG_TRXREG, kRect);
            gs.writeRegister(GS_REG_TRXDIR, 0ull);

            std::vector<uint8_t> packetT8H;
            appendU64(packetT8H, makeGifTag(static_cast<uint16_t>(packedT8H.size() / 16u), GIF_FMT_IMAGE, 0u, true));
            appendU64(packetT8H, 0ull);
            packetT8H.insert(packetT8H.end(), packedT8H.begin(), packedT8H.end());
            gs.processGIFPacket(packetT8H.data(), static_cast<uint32_t>(packetT8H.size()));

            bool t8hByteMatches = true;
            bool t8hMemReaderMatches = true;
            for (uint32_t y = 0; y < kRrh; ++y)
            {
                for (uint32_t x = 0; x < kRrw; ++x)
                {
                    const uint32_t off = GSPSMCT32::addrPSMCT32(kDbpT8H, kDbwT8H, x, y);
                    uint32_t word = 0u;
                    std::memcpy(&word, vram.data() + off, sizeof(word));

                    const uint8_t expected = byteT8H(x, y);
                    const uint8_t got = static_cast<uint8_t>((word >> 24) & 0xFFu);
                    if (got != expected)
                        t8hByteMatches = false;

                    const uint32_t memByte = GSMem::ReadP8H(vram.data(), kDbpT8H, kDbwT8H, x, y);
                    if (memByte != expected)
                        t8hMemReaderMatches = false;
                }
            }
            t.IsTrue(t8hByteMatches,
                     "T8H upload must land the full byte in bits 24-31 of the shared CT32 word");
            t.IsTrue(t8hMemReaderMatches,
                     "GSMem::ReadP8H should agree with the raw shared-word byte extraction after a T8H upload");

            // Clobber interaction: upload a T8H byte plane, then upload a T4HL nibble plane to
            // the same shared word. WriteP4HL's nibble RMW should overwrite bits 24-27 with the
            // new nibble while preserving bits 28-31 (the T8H byte's high nibble).
            constexpr uint32_t kDbpMix = 192u;
            constexpr uint32_t kDbwMix = 1u;

            auto byteMix = [](uint32_t x, uint32_t y) -> uint8_t
            {
                return static_cast<uint8_t>((x * 7u + y * 5u + 3u) & 0xFFu);
            };
            auto nibbleN = [](uint32_t x, uint32_t y) -> uint8_t
            {
                return static_cast<uint8_t>((x * 3u + y + 1u) & 0xFu);
            };

            std::vector<uint8_t> packedMixT8H(kRrw * kRrh, 0u);
            for (uint32_t y = 0; y < kRrh; ++y)
            {
                for (uint32_t x = 0; x < kRrw; ++x)
                {
                    packedMixT8H[y * kRrw + x] = byteMix(x, y);
                }
            }

            constexpr uint64_t kUploadMixT8HBitblt =
                (static_cast<uint64_t>(kDbpMix) << 32) |
                (static_cast<uint64_t>(kDbwMix) << 48) |
                (static_cast<uint64_t>(GS_PSM_T8H) << 56);

            gs.writeRegister(GS_REG_BITBLTBUF, kUploadMixT8HBitblt);
            gs.writeRegister(GS_REG_TRXPOS, 0ull);
            gs.writeRegister(GS_REG_TRXREG, kRect);
            gs.writeRegister(GS_REG_TRXDIR, 0ull);

            std::vector<uint8_t> packetMixT8H;
            appendU64(packetMixT8H,
                      makeGifTag(static_cast<uint16_t>(packedMixT8H.size() / 16u), GIF_FMT_IMAGE, 0u, true));
            appendU64(packetMixT8H, 0ull);
            packetMixT8H.insert(packetMixT8H.end(), packedMixT8H.begin(), packedMixT8H.end());
            gs.processGIFPacket(packetMixT8H.data(), static_cast<uint32_t>(packetMixT8H.size()));

            std::vector<uint8_t> packedMixNibble((kRrw * kRrh) / 2u, 0u);
            for (uint32_t y = 0; y < kRrh; ++y)
            {
                for (uint32_t x = 0; x < kRrw; x += 2u)
                {
                    const uint8_t lo = nibbleN(x, y) & 0xFu;
                    const uint8_t hi = nibbleN(x + 1u, y) & 0xFu;
                    packedMixNibble[(y * kRrw + x) / 2u] = static_cast<uint8_t>(lo | (hi << 4));
                }
            }

            constexpr uint64_t kUploadMixHLBitblt =
                (static_cast<uint64_t>(kDbpMix) << 32) |
                (static_cast<uint64_t>(kDbwMix) << 48) |
                (static_cast<uint64_t>(GS_PSM_T4HL) << 56);

            gs.writeRegister(GS_REG_BITBLTBUF, kUploadMixHLBitblt);
            gs.writeRegister(GS_REG_TRXPOS, 0ull);
            gs.writeRegister(GS_REG_TRXREG, kRect);
            gs.writeRegister(GS_REG_TRXDIR, 0ull);

            std::vector<uint8_t> packetMixNibble;
            appendU64(packetMixNibble,
                      makeGifTag(static_cast<uint16_t>(packedMixNibble.size() / 16u), GIF_FMT_IMAGE, 0u, true));
            appendU64(packetMixNibble, 0ull);
            packetMixNibble.insert(packetMixNibble.end(), packedMixNibble.begin(), packedMixNibble.end());
            gs.processGIFPacket(packetMixNibble.data(), static_cast<uint32_t>(packetMixNibble.size()));

            bool mixClobberMatches = true;
            for (uint32_t y = 0; y < kRrh; ++y)
            {
                for (uint32_t x = 0; x < kRrw; ++x)
                {
                    const uint32_t off = GSPSMCT32::addrPSMCT32(kDbpMix, kDbwMix, x, y);
                    uint32_t word = 0u;
                    std::memcpy(&word, vram.data() + off, sizeof(word));

                    const uint8_t gotLow = static_cast<uint8_t>((word >> 24) & 0xFu);
                    const uint8_t gotHigh = static_cast<uint8_t>((word >> 28) & 0xFu);
                    const uint8_t expectedLow = nibbleN(x, y);
                    const uint8_t expectedHigh = static_cast<uint8_t>((byteMix(x, y) >> 4) & 0xFu);
                    if (gotLow != expectedLow || gotHigh != expectedHigh)
                        mixClobberMatches = false;
                }
            }
            t.IsTrue(mixClobberMatches,
                     "T4HL nibble upload over a T8H byte must overwrite bits 24-27 with the nibble and preserve "
                     "bits 28-31 from the T8H byte's high nibble");
        });

        tc.Run("GS T4HL/T4HH sampling reads only its own plane through independent CLUTs", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            constexpr uint32_t kTexTbp = 64u;
            constexpr uint32_t kClutCbpA = 128u;
            constexpr uint32_t kClutCbpB = 192u;
            constexpr uint8_t kIndexA = 4u; // T4HL plane index at the sampled texel (0..7 -> identity swizzle)
            constexpr uint8_t kIndexB = 0u; // T4HH plane index at the sampled texel; must differ from kIndexA

            // Shared CT32 word at texel (0,0): T4HL nibble occupies bits 24-27, T4HH bits 28-31.
            const uint32_t sharedWordOff = GSPSMCT32::addrPSMCT32(kTexTbp, 1u, 0u, 0u);
            const uint32_t sharedWord =
                (static_cast<uint32_t>(kIndexB) << 28) | (static_cast<uint32_t>(kIndexA) << 24);
            std::memcpy(vram.data() + sharedWordOff, &sharedWord, sizeof(sharedWord));

            constexpr uint32_t kExpectedColorA = 0x800000FFu; // RGBA = (255,0,0,128)
            constexpr uint32_t kExpectedColorB = 0x8000FF00u; // RGBA = (0,255,0,128)
            constexpr uint32_t kDistractorColor = 0x800000AAu;

            // Place each plane's expected color at its own CLUT's entry for the sampled index.
            const uint32_t clutAOff = GSPSMCT32::addrPSMCT32(kClutCbpA, 1u, kIndexA, 0u);
            const uint32_t clutBOff = GSPSMCT32::addrPSMCT32(kClutCbpB, 1u, kIndexB, 0u);
            std::memcpy(vram.data() + clutAOff, &kExpectedColorA, sizeof(kExpectedColorA));
            std::memcpy(vram.data() + clutBOff, &kExpectedColorB, sizeof(kExpectedColorB));

            // Seed distractor entries at the *other* plane's index in each CLUT so that a
            // cross-plane nibble read (a bug reading the wrong plane, or the wrong CLUT) would
            // resolve to a non-matching color instead of accidentally matching by coincidence.
            const uint32_t clutADistractorOff = GSPSMCT32::addrPSMCT32(kClutCbpA, 1u, kIndexB, 0u);
            const uint32_t clutBDistractorOff = GSPSMCT32::addrPSMCT32(kClutCbpB, 1u, kIndexA, 0u);
            std::memcpy(vram.data() + clutADistractorOff, &kDistractorColor, sizeof(kDistractorColor));
            std::memcpy(vram.data() + clutBDistractorOff, &kDistractorColor, sizeof(kDistractorColor));

            constexpr uint64_t kFrameReg =
                (0ull << 0) |
                (1ull << 16) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 24);
            constexpr uint64_t kZbuf = (1ull << 32);
            constexpr uint64_t kPrim =
                static_cast<uint64_t>(GS_PRIM_SPRITE) |
                (1ull << 4) |  // TME
                (1ull << 8);   // FST

            const uint64_t kTex0HL =
                (static_cast<uint64_t>(kTexTbp) << 0) |
                (1ull << 14) |
                (static_cast<uint64_t>(GS_PSM_T4HL) << 20) |
                (0ull << 26) |
                (0ull << 30) |
                (1ull << 34) |
                (1ull << 35) |
                (static_cast<uint64_t>(kClutCbpA) << 37) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 51) |
                (1ull << 61);

            gs.writeRegister(GS_REG_FRAME_1, kFrameReg);
            gs.writeRegister(GS_REG_ZBUF_1, kZbuf);
            gs.writeRegister(GS_REG_SCISSOR_1, 0ull);
            gs.writeRegister(GS_REG_XYOFFSET_1, 0ull);
            gs.writeRegister(GS_REG_TEST_1, 0x30000ull);
            gs.writeRegister(GS_REG_ALPHA_1, 0ull);
            gs.writeRegister(GS_REG_TEX0_1, kTex0HL);
            gs.writeRegister(GS_REG_PRIM, kPrim);
            gs.writeRegister(GS_REG_RGBAQ, 0x80808080ull);
            gs.writeRegister(GS_REG_UV, 0ull);
            gs.writeRegister(GS_REG_XYZ2, 0ull);
            gs.writeRegister(GS_REG_UV, 0ull);
            gs.writeRegister(GS_REG_XYZ2, 0ull);

            uint32_t pixelHL = 0u;
            gs.writeRegister(GS_REG_FINISH, 0ull); // drawing may be batched until the GS is synchronized
            std::memcpy(&pixelHL, vram.data(), sizeof(pixelHL));
            t.Equals(pixelHL, kExpectedColorA,
                     "T4HL sampling should resolve through its own CLUT plane, unaffected by the co-resident T4HH nibble");

            const uint64_t kTex0HH =
                (static_cast<uint64_t>(kTexTbp) << 0) |
                (1ull << 14) |
                (static_cast<uint64_t>(GS_PSM_T4HH) << 20) |
                (0ull << 26) |
                (0ull << 30) |
                (1ull << 34) |
                (1ull << 35) |
                (static_cast<uint64_t>(kClutCbpB) << 37) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 51) |
                (1ull << 61);

            gs.writeRegister(GS_REG_TEX0_1, kTex0HH);
            gs.writeRegister(GS_REG_UV, 0ull);
            gs.writeRegister(GS_REG_XYZ2, 0ull);
            gs.writeRegister(GS_REG_UV, 0ull);
            gs.writeRegister(GS_REG_XYZ2, 0ull);

            uint32_t pixelHH = 0u;
            gs.writeRegister(GS_REG_FINISH, 0ull); // drawing may be batched until the GS is synchronized
            std::memcpy(&pixelHH, vram.data(), sizeof(pixelHH));
            t.Equals(pixelHH, kExpectedColorB,
                     "T4HH sampling should resolve through its own CLUT plane, unaffected by the co-resident T4HL nibble");
        });

        tc.Run("GS T4HL upload deactivates the transfer at total_pixels and discards excess bytes", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            constexpr uint32_t kDbw = 1u;
            constexpr uint32_t kRrw = 8u;
            constexpr uint32_t kRrh = 8u;
            constexpr uint64_t kRect = (static_cast<uint64_t>(kRrw) << 0) | (static_cast<uint64_t>(kRrh) << 32);

            auto buildPacked = [&](const auto &indexFn) -> std::vector<uint8_t>
            {
                std::vector<uint8_t> packed((kRrw * kRrh) / 2u, 0u);
                for (uint32_t y = 0; y < kRrh; ++y)
                {
                    for (uint32_t x = 0; x < kRrw; x += 2u)
                    {
                        const uint8_t lo = indexFn(x, y) & 0xFu;
                        const uint8_t hi = indexFn(x + 1u, y) & 0xFu;
                        packed[(y * kRrw + x) / 2u] = static_cast<uint8_t>(lo | (hi << 4));
                    }
                }
                return packed;
            };

            // --- First transfer: an ~8x oversized IMAGE payload (256 bytes / 16 qwords) for a
            // rect that only needs 32 bytes (64 texels). The first 32 bytes carry a known
            // pattern; the remaining 224 bytes are a 0xFF sentinel that must be discarded.
            constexpr uint32_t kDbp1 = 0u;
            constexpr uint64_t kUploadBitblt1 =
                (static_cast<uint64_t>(kDbp1) << 32) |
                (static_cast<uint64_t>(kDbw) << 48) |
                (static_cast<uint64_t>(GS_PSM_T4HL) << 56);

            auto indexPattern1 = [](uint32_t x, uint32_t y) -> uint8_t
            {
                return static_cast<uint8_t>((x + y * 3u + 2u) & 0xFu);
            };
            const std::vector<uint8_t> packed1 = buildPacked(indexPattern1);
            t.Equals(packed1.size(), static_cast<size_t>(32), "sanity: packed rect should be 32 bytes (64 texels)");

            gs.writeRegister(GS_REG_BITBLTBUF, kUploadBitblt1);
            gs.writeRegister(GS_REG_TRXPOS, 0ull);
            gs.writeRegister(GS_REG_TRXREG, kRect);
            gs.writeRegister(GS_REG_TRXDIR, 0ull);

            constexpr uint32_t kOversizedBytes = 256u; // 16 qwords, 8x the required 32 bytes
            std::vector<uint8_t> packet;
            appendU64(packet, makeGifTag(static_cast<uint16_t>(kOversizedBytes / 16u), GIF_FMT_IMAGE, 0u, true));
            appendU64(packet, 0ull);
            const size_t payloadOffset = packet.size();
            packet.resize(payloadOffset + kOversizedBytes, 0xFFu);
            std::memcpy(packet.data() + payloadOffset, packed1.data(), packed1.size());
            gs.processGIFPacket(packet.data(), static_cast<uint32_t>(packet.size()));

            const GSDebugSnapshot snap1 = gs.getDebugSnapshot();
            t.Equals(snap1.transferCopiedPixels, 64u, "T4HL transfer should stop after copying exactly rrw*rrh texels");
            t.Equals(snap1.trxdir, 3u, "T4HL transfer should deactivate (trxdir=3) once total_pixels is reached");

            bool pattern1Ok = true;
            for (uint32_t y = 0; y < kRrh; ++y)
            {
                for (uint32_t x = 0; x < kRrw; ++x)
                {
                    const uint32_t off = GSPSMCT32::addrPSMCT32(kDbp1, kDbw, x, y);
                    uint32_t word = 0u;
                    std::memcpy(&word, vram.data() + off, sizeof(word));
                    if (((word >> 24) & 0xFu) != indexPattern1(x, y))
                        pattern1Ok = false;
                }
            }
            t.IsTrue(pattern1Ok,
                     "the first 64 texels of the oversized T4HL transfer should match the known pattern; sentinel bytes must not leak in");

            // --- Second, correctly-sized transfer to a different DBP: proves the discarded
            // excess bytes from the first transfer were not mis-accounted into later state.
            constexpr uint32_t kDbp2 = 128u;
            constexpr uint64_t kUploadBitblt2 =
                (static_cast<uint64_t>(kDbp2) << 32) |
                (static_cast<uint64_t>(kDbw) << 48) |
                (static_cast<uint64_t>(GS_PSM_T4HL) << 56);

            auto indexPattern2 = [](uint32_t x, uint32_t y) -> uint8_t
            {
                return static_cast<uint8_t>((x * 5u + y + 3u) & 0xFu);
            };
            const std::vector<uint8_t> packed2 = buildPacked(indexPattern2);

            gs.writeRegister(GS_REG_BITBLTBUF, kUploadBitblt2);
            gs.writeRegister(GS_REG_TRXPOS, 0ull);
            gs.writeRegister(GS_REG_TRXREG, kRect);
            gs.writeRegister(GS_REG_TRXDIR, 0ull);

            std::vector<uint8_t> packet2;
            appendU64(packet2, makeGifTag(static_cast<uint16_t>(packed2.size() / 16u), GIF_FMT_IMAGE, 0u, true));
            appendU64(packet2, 0ull);
            packet2.insert(packet2.end(), packed2.begin(), packed2.end());
            gs.processGIFPacket(packet2.data(), static_cast<uint32_t>(packet2.size()));

            const GSDebugSnapshot snap2 = gs.getDebugSnapshot();
            t.Equals(snap2.transferCopiedPixels, 64u, "second, correctly-sized T4HL transfer should copy exactly rrw*rrh texels");
            t.Equals(snap2.trxdir, 3u, "second T4HL transfer should also deactivate cleanly");

            bool pattern2Ok = true;
            for (uint32_t y = 0; y < kRrh; ++y)
            {
                for (uint32_t x = 0; x < kRrw; ++x)
                {
                    const uint32_t off = GSPSMCT32::addrPSMCT32(kDbp2, kDbw, x, y);
                    uint32_t word = 0u;
                    std::memcpy(&word, vram.data() + off, sizeof(word));
                    if (((word >> 24) & 0xFu) != indexPattern2(x, y))
                        pattern2Ok = false;
                }
            }
            t.IsTrue(pattern2Ok,
                     "second T4HL transfer to a different DBP should be byte-correct, proving the discarded excess bytes from the first transfer did not leak into subsequent transfer state");
        });

        tc.Run("bilinear texel blend matches the scalar float arithmetic for every weight", [](TestCase &t)
        {
            // What GSInternal::lerpTexels has to reproduce: each channel blended in floats, rounded half away from zero.
            auto referenceChannel = [](uint8_t c00, uint8_t c10, uint8_t c01, uint8_t c11, float fx, float fy) -> uint8_t
            {
                const float top = static_cast<float>(c00) + (static_cast<float>(c10) - static_cast<float>(c00)) * fx;
                const float bottom = static_cast<float>(c01) + (static_cast<float>(c11) - static_cast<float>(c01)) * fx;
                return GSInternal::clampU8(static_cast<int>(std::lround(top + (bottom - top) * fy)));
            };
            auto reference = [&](uint32_t c00, uint32_t c10, uint32_t c01, uint32_t c11, float fx, float fy)
            {
                uint32_t out = 0u;
                for (uint32_t shift = 0u; shift < 32u; shift += 8u)
                    out |= static_cast<uint32_t>(referenceChannel(static_cast<uint8_t>(c00 >> shift), static_cast<uint8_t>(c10 >> shift),
                                                                  static_cast<uint8_t>(c01 >> shift), static_cast<uint8_t>(c11 >> shift),
                                                                  fx, fy))
                           << shift;
                return out;
            };

            uint32_t mismatches = 0u;
            std::string firstMismatch;
            auto check = [&](uint32_t c00, uint32_t c10, uint32_t c01, uint32_t c11, float fx, float fy)
            {
                const uint32_t got = GSInternal::lerpTexels(c00, c10, c01, c11, fx, fy);
                const uint32_t want = reference(c00, c10, c01, c11, fx, fy);
                if (got == want)
                    return;
                if (mismatches++ == 0u)
                {
                    char text[200];
                    std::snprintf(text, sizeof(text), "c00=%08X c10=%08X c01=%08X c11=%08X fx=%.9g fy=%.9g got=%08X want=%08X",
                                  c00, c10, c01, c11, static_cast<double>(fx), static_cast<double>(fy), got, want);
                    firstMismatch = text;
                }
            };

            // Weights of sixteenths make exact halves (a blend of 0 and 1 at one half must give 1, not 0), the rest
            // sit right next to the edges and the half.
            std::vector<float> weights;
            for (uint32_t k = 0u; k <= 16u; ++k)
                weights.push_back(static_cast<float>(k) / 16.0f);
            weights.push_back(1.0f / 3.0f);
            weights.push_back(0.4999999f);
            weights.push_back(0.5000001f);
            weights.push_back(0.999999f);
            weights.push_back(1.0e-7f);

            // Each lane sees every combination of corner values, in every corner (the rotation keeps lanes apart,
            // so a swapped lane would show).
            const uint32_t levels[] = {0u, 1u, 2u, 127u, 128u, 129u, 254u, 255u};
            auto pack = [](uint32_t a, uint32_t b, uint32_t c, uint32_t d) { return a | (b << 8) | (c << 16) | (d << 24); };
            for (uint32_t a : levels)
                for (uint32_t b : levels)
                    for (uint32_t c : levels)
                        for (uint32_t d : levels)
                        {
                            const uint32_t c00 = pack(a, b, c, d);
                            const uint32_t c10 = pack(b, c, d, a);
                            const uint32_t c01 = pack(c, d, a, b);
                            const uint32_t c11 = pack(d, a, b, c);
                            for (float fx : weights)
                                for (float fy : weights)
                                    check(c00, c10, c01, c11, fx, fy);
                        }

            uint32_t state = 0x2545F491u;
            auto next = [&state]()
            {
                state ^= state << 13;
                state ^= state >> 17;
                state ^= state << 5;
                return state;
            };
            for (uint32_t i = 0u; i < 300000u; ++i)
            {
                const float fx = static_cast<float>(next() >> 8) / 16777216.0f;
                const float fy = static_cast<float>(next() >> 8) / 16777216.0f;
                check(next(), next(), next(), next(), fx, fy);
            }

            t.Equals(mismatches, 0u, "lerpTexels must give what the scalar lerpChannel computes; first mismatch: " + firstMismatch);
        });

        tc.Run("page bit sets match the bitset span arithmetic they replace", [](TestCase &t)
        {
            // The shift-based mask the queue used to build for each span.
            auto referenceMask = [](uint32_t first, uint32_t count)
            {
                std::bitset<512> mask;
                if (count == 0u)
                    return mask;
                if (count >= 512u)
                    return mask.set();
                mask.set();
                mask >>= 512u - count;
                if (first + count <= 512u)
                    return mask << first;
                return (mask << first) | (mask >> (512u - first));
            };
            auto wordOf = [](const std::bitset<512> &bits, uint32_t index)
            {
                return ((bits >> (index * 64u)) & std::bitset<512>(~0ull)).to_ullong();
            };
            auto sameBits = [&](const GSMem::PageBits &bits, const std::bitset<512> &expected)
            {
                for (uint32_t i = 0u; i < GSMem::PageBits::kWordCount; ++i)
                {
                    if (bits.words()[i] != wordOf(expected, i))
                        return false;
                }
                return true;
            };

            // Every span a page range can describe: first page 0..511, count 0..512 (a count past the end wraps).
            uint32_t markMismatches = 0u;
            uint32_t firstBadFirst = 0u;
            uint32_t firstBadCount = 0u;
            for (uint32_t first = 0u; first < 512u; ++first)
            {
                for (uint32_t count = 0u; count <= 512u; ++count)
                {
                    GSMem::PageBits bits;
                    bits.markSpan(first, count);
                    if (!sameBits(bits, referenceMask(first, count)) && markMismatches++ == 0u)
                    {
                        firstBadFirst = first;
                        firstBadCount = count;
                    }
                }
            }
            t.Equals(markMismatches, 0u, "markSpan(" + std::to_string(firstBadFirst) + ", " + std::to_string(firstBadCount) +
                                             ") must set the pages the shifted mask sets");

            // Overlap tests, set operations and single-page tests against random page sets: single pages, a few,
            // and about half of them.
            uint32_t state = 0x9E3779B9u;
            auto next = [&state]()
            {
                state ^= state << 13;
                state ^= state >> 17;
                state ^= state << 5;
                return state;
            };
            uint32_t anyMismatches = 0u;
            uint32_t andMismatches = 0u;
            uint32_t testMismatches = 0u;
            for (uint32_t round = 0u; round < 600u; ++round)
            {
                GSMem::PageBits bits;
                GSMem::PageBits other;
                std::bitset<512> expected;
                std::bitset<512> expectedOther;
                const uint32_t density = round % 3u == 0u ? 1u : (round % 3u == 1u ? 5u : 256u);
                for (uint32_t i = 0u; i < density; ++i)
                {
                    const uint32_t page = next() % 512u;
                    bits.markSpan(page, 1u);
                    expected.set(page);
                    const uint32_t otherPage = next() % 512u;
                    other.markSpan(otherPage, 1u);
                    expectedOther.set(otherPage);
                }
                for (uint32_t page = 0u; page < 512u; ++page)
                {
                    if (bits.test(page) != expected.test(page))
                        ++testMismatches;
                }
                if (!sameBits(bits & other, expected & expectedOther))
                    ++andMismatches;
                for (uint32_t i = 0u; i < 1500u; ++i)
                {
                    const uint32_t first = next() % 512u;
                    const uint32_t count = (i % 4u == 0u) ? next() % 513u : (next() % 6u);
                    if (bits.anyInSpan(first, count) != (expected & referenceMask(first, count)).any())
                        ++anyMismatches;
                }
            }
            t.Equals(testMismatches, 0u, "test(page) must read the page's bit");
            t.Equals(andMismatches, 0u, "operator& must intersect the page sets");
            t.Equals(anyMismatches, 0u, "anyInSpan must tell whether the set holds a page of the span");

            GSMem::PageBits cleared;
            cleared.markSpan(100u, 50u);
            cleared.reset();
            t.IsFalse(cleared.anyInSpan(0u, 512u), "reset must clear every page");
        });
    });
}
