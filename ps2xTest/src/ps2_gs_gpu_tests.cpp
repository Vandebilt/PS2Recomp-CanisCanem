#include "MiniTest.h"
#include "runtime/gs/gs_frontend.h"
#include "runtime/ps2_memory.h"

#ifdef PS2X_HAS_PARALLEL_GS

#include "../../ps2xRuntime/src/lib/gs/gs_native_memory.h"
#include "../../ps2xRuntime/src/lib/gs/gs_sharp_art.h"
#include "runtime/gs/gs_cpu_backend.h"
#include "runtime/gs/gs_gpu_renderer.h"
#include "runtime/ps2_host_options.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <thread>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <random>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace
{
    using Writes = std::vector<std::pair<uint8_t, uint64_t>>;

    void append64(std::vector<uint8_t> &packet, uint64_t value)
    {
        const size_t offset = packet.size();
        packet.resize(offset + 8u);
        std::memcpy(packet.data() + offset, &value, 8u);
    }

    // A PACKED A+D packet: one GIFtag followed by (data, address) pairs.
    std::vector<uint8_t> adPacket(const Writes &writes)
    {
        std::vector<uint8_t> packet;
        append64(packet, static_cast<uint64_t>(writes.size()) | (1ull << 15u) | (1ull << 60u));
        append64(packet, 0xEu);
        for (const auto &[address, value] : writes)
        {
            append64(packet, value);
            append64(packet, address);
        }
        return packet;
    }

    // An IMAGE packet carrying `data`, a multiple of 16 bytes.
    std::vector<uint8_t> imagePacket(const std::vector<uint8_t> &data)
    {
        std::vector<uint8_t> packet;
        append64(packet, static_cast<uint64_t>(data.size() / 16u) | (1ull << 15u) | (2ull << 58u));
        append64(packet, 0u);
        packet.insert(packet.end(), data.begin(), data.end());
        return packet;
    }

    uint64_t xyz(uint32_t x, uint32_t y) { return (x * 16ull) | ((y * 16ull) << 16u); }
    uint64_t uv(uint32_t u, uint32_t v) { return (u * 16ull) | ((v * 16ull) << 16u); }
    uint64_t rgba(uint32_t r, uint32_t g, uint32_t b) { return r | (g << 8u) | (static_cast<uint64_t>(b) << 16u) | (0x80ull << 24u) | (0x3F800000ull << 32u); }

    // A 448-line NTSC interlaced frame `width` pixels wide (640 or 512) in the buffer at page 0.
    void setDisplay(GSRegisters &regs, uint32_t width = 640u)
    {
        regs.pmode = 1u | (1u << 2u) | (1u << 5u) | (1u << 7u) | (0xFFu << 8u);
        regs.smode1 = (32u << 3u) | (2u << 13u);
        regs.smode2 = 1u;
        regs.dispfb1 = static_cast<uint64_t>(width / 64u) << 9u;
        // 2560 video clocks across, so the magnification says how many framebuffer pixels they show.
        regs.display1 = 636ull | (50ull << 12u) | (static_cast<uint64_t>(2560u / width - 1u) << 23u) | (2559ull << 32u) |
                        (447ull << 44u);
    }

    struct Frame
    {
        std::vector<uint8_t> pixels;
        uint32_t width = 0u;
        uint32_t height = 0u;

        uint32_t rgb(uint32_t x, uint32_t y) const
        {
            const size_t offset = (static_cast<size_t>(y) * width + x) * 4u;
            if (offset + 4u > pixels.size())
                return 0xFFFFFFFFu;
            return pixels[offset] | (pixels[offset + 1u] << 8u) | (pixels[offset + 2u] << 16u);
        }
    };

    struct Result
    {
        Frame first;  // after the first drawing
        Frame second; // after drawing over it
        Frame third;  // after a vblank the graphics stream reached, with more drawing behind it
        std::vector<uint8_t> readBack;
        std::vector<uint8_t> photo; // 16 by 8 points of what was drawn, as the game's camera takes them
        uint64_t csr = 0u;
        uint64_t siglblid = 0u;
        bool nativePacket = false;
        bool attached = false;
    };

    constexpr uint32_t kTextureBlock = 0x2000u;
    constexpr uint32_t kNativeTextureBlock = 0x2100u;

    // 64x32 CT32 texels whose color says where they are.
    std::vector<uint8_t> makeTexels(uint32_t redStep, uint32_t greenStep, uint8_t blue)
    {
        std::vector<uint8_t> texels(64u * 32u * 4u);
        for (uint32_t y = 0; y < 32u; ++y)
        {
            for (uint32_t x = 0; x < 64u; ++x)
            {
                uint8_t *texel = texels.data() + (y * 64u + x) * 4u;
                texel[0] = static_cast<uint8_t>(x * redStep);
                texel[1] = static_cast<uint8_t>(y * greenStep);
                texel[2] = blue;
                texel[3] = 0x80u;
            }
        }
        return texels;
    }

    Writes flatSprite(uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1, uint64_t color)
    {
        return {{0x00u, 6u}, {0x01u, color}, {0x05u, xyz(x0, y0)}, {0x05u, xyz(x1, y1)}};
    }

    Writes texturedSprite(uint32_t block, uint32_t x, uint32_t y)
    {
        return {{0x06u, block | (1ull << 14u) | (6ull << 26u) | (5ull << 30u) | (1ull << 34u) | (1ull << 35u)},
                {0x3Fu, 0u},                  // TEXFLUSH
                {0x00u, 6u | 0x10u | 0x100u}, // PRIM: textured sprite with UV
                {0x01u, rgba(128u, 128u, 128u)},
                {0x03u, uv(0u, 0u)},
                {0x05u, xyz(x, y)},
                {0x03u, uv(64u, 32u)},
                {0x05u, xyz(x + 64u, y + 32u)}};
    }

    void append(Writes &writes, const Writes &more) { writes.insert(writes.end(), more.begin(), more.end()); }

    // Uploads through packets and through the native image path, sprites through packets and register writes, shown at
    // vblanks, and a local-to-host read. `gpuSamples` picks the GPU renderer and its samples per pixel; 0, the CPU one.
    // `async` has the GPU renderer work through what it is given on a thread of its own, and `nativeSamples` has it draw natively.
    Result render(uint32_t gpuSamples, uint32_t width = 640u, bool async = false, uint32_t nativeSamples = 0u)
    {
        std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
        GSRegisters regs{};
        setDisplay(regs, width);
        GS gs;
        gs.init(vram.data(), static_cast<uint32_t>(vram.size()), &regs);

        Result result;
        std::unique_ptr<ps2gs::GpuRenderer> renderer;
        if (gpuSamples != 0u)
        {
            renderer = ps2gs::CreateParallelGsRenderer(gpuSamples);
            result.attached = renderer != nullptr;
            if (!result.attached)
                return result;
            renderer->bind(regs, regs);
            renderer->setAsync(async);
            if (nativeSamples != 0u)
            {
                renderer->setNative(640u, 448u, nativeSamples);
                regs.vsyncTick.store(1u); // it changes between two pictures
            }
            ps2gs::AttachGpuRenderer(gs, renderer.get());
        }

        auto send = [&](const Writes &writes)
        {
            const std::vector<uint8_t> packet = adPacket(writes);
            gs.processGIFPacket(packet.data(), static_cast<uint32_t>(packet.size()));
        };

        const std::vector<uint8_t> texels = makeTexels(4u, 8u, 128u);
        send({{0x50u, (static_cast<uint64_t>(kTextureBlock) << 32u) | (1ull << 48u)},
              {0x51u, 0u},
              {0x52u, 64u | (32ull << 32u)},
              {0x53u, 0u}});
        const std::vector<uint8_t> image = imagePacket(texels);
        gs.processGIFPacket(image.data(), static_cast<uint32_t>(image.size()));
        const std::vector<uint8_t> nativeTexels = makeTexels(2u, 4u, 40u);
        gs.uploadImageNative((static_cast<uint64_t>(kNativeTextureBlock) << 32u) | (1ull << 48u), 0u,
                             64u | (32ull << 32u), 0u, nativeTexels.data(), static_cast<uint32_t>(nativeTexels.size()));

        Writes draw = {
            {0x1Au, 1u},                                // PRMODECONT
            {0x4Cu, static_cast<uint64_t>(width / 64u) << 16u}, // FRAME_1: page 0, CT32
            {0x4Eu, 1ull << 32u},                       // ZBUF_1: no depth writes
            {0x18u, 0u},                                // XYOFFSET_1
            {0x40u, (static_cast<uint64_t>(width - 1u) << 16u) | (447ull << 48u)}, // SCISSOR_1
            {0x47u, (1ull << 16u) | (1ull << 17u)},     // TEST_1: depth always passes
            {0x45u, 0u},                                // DTHE
            {0x46u, 1u},                                // COLCLAMP
            {0x49u, 0u},                                // PABE
            {0x4Au, 0u},                                // FBA_1
            {0x42u, 0u},                                // ALPHA_1
            {0x08u, 0u},                                // CLAMP_1: repeat
            {0x14u, 0u},                                // TEX1_1: nearest
        };
        append(draw, flatSprite(100u, 100u, 200u, 200u, rgba(255u, 0u, 0u)));
        append(draw, texturedSprite(kTextureBlock, 300u, 100u));
        append(draw, texturedSprite(kNativeTextureBlock, 400u, 100u));
        // Two in one draw, as letters and their shadow: the one below fails the alpha test, which only costs it its depth.
        append(draw, {{0x47u, 1u | (5u << 1u) | (64u << 4u) | (1u << 12u) | (1u << 16u) | (1u << 17u)}, {0x42u, 0x44u}, {0x00u, 6u | 0x40u},
                      {0x01u, (rgba(0u, 255u, 0u) & ~0xFF000000ull) | (40ull << 24u)}, {0x05u, xyz(480u, 10u)}, {0x05u, xyz(500u, 30u)},
                      {0x01u, rgba(255u, 0u, 0u)}, {0x05u, xyz(490u, 10u)}, {0x05u, xyz(510u, 30u)}, {0x42u, 0u}});
        append(draw, {{0x60u, 0x1234ull | (0xFFFFFFFFull << 32u)},   // SIGNAL
                      {0x62u, 0x5678ull | (0xFFFFFFFFull << 32u)},   // LABEL
                      {0x61u, 0u}});                                 // FINISH
        // A packet cut short after its first register: the next one still starts at its tag.
        const std::vector<uint8_t> cut = adPacket(flatSprite(0u, 0u, 8u, 8u, rgba(255u, 255u, 255u)));
        gs.processGIFPacket(cut.data(), 32u);
        send(draw);
        for (const auto &[address, value] : flatSprite(400u, 300u, 450u, 350u, rgba(0u, 0u, 255u)))
            gs.writeRegister(address, value);
        // FINISH, SIGNAL and LABEL arrive when the renderer gets to them.
        if (renderer)
            renderer->waitIdle();
        result.csr = regs.csr.load();
        result.siglblid = regs.siglblid;

        auto latch = [&](Frame &frame)
        {
            // The picture of a vblank is the one the renderer has drawn up to it.
            if (renderer)
                renderer->waitIdle();
            gs.latchHostPresentationFrame();
            gs.copyLatchedHostPresentationFrame(frame.pixels, frame.width, frame.height);
        };
        regs.vsyncTick.store(2u);
        latch(result.first);

        const std::vector<uint8_t> green = adPacket(flatSprite(100u, 100u, 200u, 200u, rgba(0u, 255u, 0u)));
        result.nativePacket = gs.processNativePackedGIFPacket(green.data(), static_cast<uint32_t>(green.size()));
        regs.vsyncTick.store(3u);
        latch(result.second);

        regs.vsyncTick.store(4u);
        send(flatSprite(100u, 100u, 200u, 200u, rgba(255u, 255u, 0u)));
        latch(result.third);

        gs.writeRegister(0x50u, kTextureBlock | (1ull << 16u));
        gs.writeRegister(0x51u, 0u);
        gs.writeRegister(0x52u, 64u | (32ull << 32u));
        gs.writeRegister(0x53u, 1u);
        result.readBack.assign(texels.size(), 0u);
        gs.consumeLocalToHostBytes(result.readBack.data(), static_cast<uint32_t>(result.readBack.size()));

        gs.writeRegister(0x50u, static_cast<uint64_t>(width / 64u) << 16u);
        gs.writeRegister(0x51u, 192u | (150u << 16u)); // half of them outside of the sprite
        gs.writeRegister(0x52u, 16u | (8ull << 32u));
        gs.writeRegister(0x53u, 1u);
        result.photo.assign(16u * 8u * 4u, 0u);
        gs.consumeLocalToHostBytes(result.photo.data(), static_cast<uint32_t>(result.photo.size()));

        ps2gs::AttachGpuRenderer(gs, nullptr);
        return result;
    }
}

void register_ps2_gs_gpu_tests()
{
    MiniTest::Case("PS2 GS on the GPU", [](TestCase &tc)
                   {
        static const auto asTheCpu = [](TestCase &t, const Result &gpu)
        {
            const Result cpu = render(0u);
            t.IsTrue(gpu.attached, "a Vulkan device is needed for the GPU renderer");
            if (!gpu.attached)
                return;

            t.Equals(cpu.first.rgb(150u, 150u), 0x0000FFu, "CPU reference: the flat sprite is red");
            t.Equals(cpu.first.rgb(310u, 105u), 0x802828u, "CPU reference: the textured sprite samples its upload");
            t.Equals(cpu.first.rgb(420u, 320u), 0xFF0000u, "CPU reference: register writes draw");
            t.Equals(gpu.first.width, cpu.first.width, "frame width");
            t.Equals(gpu.first.height, cpu.first.height, "frame height");
            const std::pair<uint32_t, uint32_t> points[] = {
                {50u, 50u},   {100u, 100u}, {150u, 150u}, {199u, 199u}, {200u, 200u}, {300u, 100u},
                {310u, 105u}, {363u, 131u}, {364u, 132u}, {400u, 100u}, {433u, 121u}, {464u, 132u},
                {400u, 300u}, {449u, 349u}, {450u, 350u}, {485u, 20u}, {495u, 20u}, {505u, 20u}};
            for (const auto &[x, y] : points)
            {
                const std::string at = " at " + std::to_string(x) + "," + std::to_string(y);
                t.Equals(gpu.first.rgb(x, y), cpu.first.rgb(x, y), "first frame" + at);
                t.Equals(gpu.second.rgb(x, y), cpu.second.rgb(x, y), "second frame" + at);
                t.Equals(gpu.third.rgb(x, y), gpu.second.rgb(x, y), "a vblank in the stream ends its frame" + at);
            }
            t.Equals(gpu.second.rgb(150u, 150u), 0x00FF00u, "the second frame shows the later drawing");
            t.IsTrue(cpu.nativePacket && gpu.nativePacket, "packed packets are taken whole");

            t.Equals(cpu.csr & 3u, static_cast<uint64_t>(3u), "CPU reference: SIGNAL and FINISH");
            t.Equals(gpu.csr & 3u, cpu.csr & 3u, "SIGNAL and FINISH raise their CSR bits");
            t.Equals(gpu.siglblid, cpu.siglblid, "SIGNAL and LABEL write their ids");
            t.Equals(cpu.siglblid, 0x0000567800001234ull, "CPU reference: the ids");

            const std::vector<uint8_t> texels = makeTexels(4u, 8u, 128u);
            t.IsTrue(cpu.readBack == texels, "CPU reference: a local-to-host read returns the upload");
            t.IsTrue(gpu.readBack == texels, "a local-to-host read returns what was uploaded");
            t.IsTrue(cpu.photo[0] == 255u && cpu.photo[1] == 255u && cpu.photo[15u * 4u] == 0u, "CPU reference: the edge of the yellow sprite");
            t.IsTrue(gpu.photo == cpu.photo, "and one of the picture, what was drawn");
        };

        tc.Run("the GPU renderer shows what the CPU one does, frame by frame", [](TestCase &t) { asTheCpu(t, render(1u)); });

        tc.Run("and also when it draws natively", [](TestCase &t)
        {
            asTheCpu(t, render(1u, 640u, false, 1u));
            asTheCpu(t, render(1u, 640u, true, 4u));
        });

        tc.Run("the ways of drawing that one run needed are ready in the next, which shows the same", [&](TestCase &t)
        {
            const char *const kept = std::getenv("PS2X_SHADER_CACHE");
            const std::filesystem::path ways = (kept != nullptr ? std::string(kept) : (std::filesystem::temp_directory_path() / "ps2x_gs_shaders.bin").string()) + ".ways";
            std::error_code error;
            std::filesystem::remove(ways, error);
            const auto known = [&]()
            {
                std::ifstream file(ways);
                return std::string(std::istreambuf_iterator<char>(file), {});
            };
            asTheCpu(t, render(1u, 640u, false, 1u));
            const std::string first = known();
            t.IsTrue(!first.empty(), "the first run should leave the ones it used");
            asTheCpu(t, render(1u, 640u, true, 1u));
            t.IsTrue(known() == first, "and the next one, which had them ready, needs no other");
            asTheCpu(t, render(1u, 640u, false, 4u)); // they are the same ways with any number of samples
        });

        tc.Run("a texture of the game can be drawn with another picture, and goes back", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GSRegisters regs{};
            setDisplay(regs, 640u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), &regs);
            const std::unique_ptr<ps2gs::GpuRenderer> renderer = ps2gs::CreateParallelGsRenderer(1u);
            t.IsTrue(renderer != nullptr, "a Vulkan device is needed for the GPU renderer");
            if (!renderer)
                return;
            renderer->bind(regs, regs);
            renderer->setNative(640u, 448u, 1u);
            uint64_t tick = 1u;
            regs.vsyncTick.store(tick);
            ps2gs::AttachGpuRenderer(gs, renderer.get());
            const std::vector<uint8_t> texels = makeTexels(4u, 8u, 128u);
            constexpr uint64_t kWhere = static_cast<uint64_t>(kTextureBlock) << 32u | 1ull << 48u, kSize = 64u | 32ull << 32u;
            gs.uploadImageNative(kWhere, 0u, kSize, 0u, texels.data(), static_cast<uint32_t>(texels.size()));
            const auto next = [&]()
            {
                Writes draw = {{0x1Au, 1u}, {0x4Cu, 10ull << 16u}, {0x4Eu, 1ull << 32u}, {0x18u, 0u}, {0x40u, 639ull << 16u | 447ull << 48u}, {0x47u, 3ull << 16u},
                               {0x45u, 0u}, {0x46u, 1u}, {0x49u, 0u}, {0x4Au, 0u}, {0x42u, 0u}, {0x08u, 0u}, {0x14u, 0u}};
                append(draw, texturedSprite(kTextureBlock, 300u, 100u));
                const std::vector<uint8_t> packet = adPacket(draw);
                gs.processGIFPacket(packet.data(), static_cast<uint32_t>(packet.size()));
                regs.vsyncTick.store(++tick);
                gs.latchHostPresentationFrame();
                Frame frame;
                gs.copyLatchedHostPresentationFrame(frame.pixels, frame.width, frame.height);
                return frame.rgb(310u, 110u);
            };
            constexpr uint32_t kOwn = 40u | 80u << 8u | 128u << 16u, kOther = 200u | 10u << 8u | 20u << 16u;
            t.Equals(next(), kOwn, "its own");

            // The same bytes in a memory of this test say what the texture holds.
            ps2gs::NativeMemory memory;
            memory.beginUpload(kWhere, 0u, kSize);
            memory.upload(texels.data(), texels.size());
            const uint64_t holds = memory.hash({kTextureBlock, 1u, ps2gs::NativeMemory::kCt32, 64u, 32u}, 0u);
            renderer->setTexturePictures({{holds, {128u, 64u, std::vector<uint32_t>(128u * 64u, kOther | 128u << 24u)}}});
            next();
            t.Equals(next(), kOther, "the other one, from the next picture on, whatever its size");
            renderer->setTexturePictures({});
            next();
            t.Equals(next(), kOwn, "and its own again");
            ps2gs::AttachGpuRenderer(gs, nullptr);
        });

        tc.Run("the memory of the native drawing is laid out as the console's", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u), data;
            GSCpuBackend reference;
            reference.Initialize(vram.data(), static_cast<uint32_t>(vram.size()));
            ps2gs::NativeMemory memory;
            std::mt19937 random(20261223u);
            const auto upTo = [&random](uint32_t most) { return static_cast<uint32_t>(random() % most); };
            for (const uint32_t format : {0x00u, 0x01u, 0x02u, 0x0Au, 0x13u, 0x14u, 0x1Bu, 0x24u, 0x2Cu, 0x00u, 0x02u})
            {
                for (int times = 0; times < 12; ++times)
                {
                    GSTransferCommand command;
                    command.bitbltbuf.dbp = upTo(0x3800u);
                    command.bitbltbuf.dbw = static_cast<uint8_t>(2u + upTo(9u));
                    command.bitbltbuf.dpsm = static_cast<uint8_t>(format);
                    command.trxpos.dsax = static_cast<uint16_t>(upTo(8u) * 8u);
                    command.trxpos.dsay = static_cast<uint16_t>(upTo(64u));
                    command.trxreg.rrw = static_cast<uint16_t>((1u + upTo(8u)) * 8u);
                    command.trxreg.rrh = static_cast<uint16_t>((1u + upTo(16u)) * 4u);
                    command.direction = 0u;
                    const uint32_t bits = format == 0x01u ? 24u : format == 0x02u || format == 0x0Au ? 16u : format == 0x13u || format == 0x1Bu ? 8u : format == 0x00u ? 32u : 4u;
                    data.resize(static_cast<size_t>(command.trxreg.rrw) * command.trxreg.rrh * bits / 8u);
                    for (uint8_t &byte : data)
                        byte = static_cast<uint8_t>(random());
                    reference.BeginTransfer(command);
                    reference.UploadImage(data.data(), static_cast<uint32_t>(data.size()));
                    memory.beginUpload(static_cast<uint64_t>(command.bitbltbuf.dbp) << 32u | static_cast<uint64_t>(command.bitbltbuf.dbw) << 48u | static_cast<uint64_t>(format) << 56u,
                                       static_cast<uint64_t>(command.trxpos.dsax) << 32u | static_cast<uint64_t>(command.trxpos.dsay) << 48u,
                                       command.trxreg.rrw | static_cast<uint64_t>(command.trxreg.rrh) << 32u);
                    const size_t half = data.size() / 2u; // they come in pieces
                    memory.upload(data.data(), half);
                    memory.upload(data.data() + half, data.size() - half);
                }
                std::vector<uint8_t> expected;
                reference.SnapshotVram(expected);
                t.IsTrue(expected.size() == ps2gs::NativeMemory::kBytes && std::memcmp(expected.data(), memory.data(), expected.size()) == 0, "after transfers of format " + std::to_string(format));
            }
        });

        tc.Run("with four samples per pixel the GPU renderer shows twice the resolution", [](TestCase &t)
        {
            const Result cpu = render(0u);
            const Result gpu = render(4u);
            t.IsTrue(gpu.attached, "a Vulkan device is needed for the GPU renderer");
            if (!gpu.attached)
                return;

            t.Equals(gpu.first.width, cpu.first.width * 2u, "frame width");
            t.Equals(gpu.first.height, cpu.first.height * 2u, "frame height");
            t.Equals(gpu.first.rgb(300u, 300u), 0x0000FFu, "the flat sprite, at twice its coordinates");
            t.Equals(gpu.first.rgb(398u, 398u), 0x0000FFu, "up to its edge");
            t.Equals(gpu.first.rgb(400u, 400u), 0x000000u, "and no further");
            t.Equals(gpu.first.rgb(620u, 210u), cpu.first.rgb(310u, 105u), "the textured sprite");
            t.Equals(gpu.first.rgb(840u, 640u), 0xFF0000u, "the sprite drawn by register writes");
        });

        tc.Run("a display the game has not set up yet does not stretch the picture", [](TestCase &t)
        {
            // At boot the BIOS selects interlaced output and enables circuit 1 before anything has programmed its
            // DISPLAY register.
            for (const uint64_t dispfb : {0ull, 10ull << 9u})
            {
                std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
                GSRegisters regs{};
                regs.pmode = 1u;
                regs.smode2 = 1u;
                regs.dispfb1 = dispfb;
                GS gs;
                gs.init(vram.data(), static_cast<uint32_t>(vram.size()), &regs);
                const std::unique_ptr<ps2gs::GpuRenderer> renderer = ps2gs::CreateParallelGsRenderer(4u);
                t.IsTrue(renderer != nullptr, "a Vulkan device is needed for the GPU renderer");
                if (!renderer)
                    return;
                renderer->bind(regs, regs);
                ps2gs::AttachGpuRenderer(gs, renderer.get());

                regs.vsyncTick.store(1u);
                gs.latchHostPresentationFrame();
                Frame frame;
                const bool shown = gs.copyLatchedHostPresentationFrame(frame.pixels, frame.width, frame.height);
                const std::string at = " with DISPFB " + std::to_string(dispfb);
                t.IsTrue(!shown || (frame.width <= 1280u && frame.height <= 896u), "no larger than a normal picture" + at);
                if (dispfb != 0u)
                {
                    // As the CPU backend, which shows 640x448 of the frame buffer it was given.
                    t.Equals(frame.width, 1280u, "frame width" + at);
                    t.Equals(frame.height, 896u, "frame height" + at);
                }
                ps2gs::AttachGpuRenderer(gs, nullptr);
            }
        });

        tc.Run("working through the graphics on a second thread shows the same frames", [](TestCase &t)
        {
            const Result direct = render(1u);
            const Result queued = render(1u, 640u, true);
            t.IsTrue(direct.attached && queued.attached, "a Vulkan device is needed for the GPU renderer");
            if (!direct.attached || !queued.attached)
                return;

            t.Equals(queued.first.width, direct.first.width, "frame width");
            t.Equals(queued.first.height, direct.first.height, "frame height");
            const std::pair<uint32_t, uint32_t> points[] = {
                {50u, 50u},   {100u, 100u}, {150u, 150u}, {199u, 199u}, {200u, 200u}, {300u, 100u},
                {310u, 105u}, {363u, 131u}, {364u, 132u}, {400u, 100u}, {433u, 121u}, {464u, 132u},
                {400u, 300u}, {449u, 349u}, {450u, 350u}};
            for (const auto &[x, y] : points)
            {
                const std::string at = " at " + std::to_string(x) + "," + std::to_string(y);
                t.Equals(queued.first.rgb(x, y), direct.first.rgb(x, y), "first frame" + at);
                t.Equals(queued.second.rgb(x, y), direct.second.rgb(x, y), "second frame" + at);
                t.Equals(queued.third.rgb(x, y), direct.third.rgb(x, y), "a vblank in the stream still ends its frame" + at);
            }
            t.Equals(queued.csr, direct.csr, "FINISH and SIGNAL are raised as they are without the thread");
            t.Equals(queued.siglblid, direct.siglblid, "SIGNAL and LABEL ids");
            t.IsTrue(queued.readBack == direct.readBack, "a local-to-host read waits for the drawing before it");
        });

        tc.Run("the far blur is left out when it is turned off, and what is not part of it stays", [](TestCase &t)
        {
            for (const bool blur : {true, false})
            {
                ps2_host::farBlur.store(blur);
                std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
                GSRegisters regs{};
                setDisplay(regs);
                GS gs;
                gs.init(vram.data(), static_cast<uint32_t>(vram.size()), &regs);
                const std::unique_ptr<ps2gs::GpuRenderer> renderer = ps2gs::CreateParallelGsRenderer(1u);
                t.IsTrue(renderer != nullptr, "a Vulkan device is needed for the GPU renderer");
                if (!renderer)
                    break;
                renderer->bind(regs, regs);
                ps2gs::AttachGpuRenderer(gs, renderer.get());
                const auto send = [&gs](const Writes &writes)
                {
                    const std::vector<uint8_t> packet = adPacket(writes);
                    gs.processGIFPacket(packet.data(), static_cast<uint32_t>(packet.size()));
                };
                Writes picture = {{0x1Au, 1u}, {0x4Cu, 10ull << 16u}, {0x4Eu, 1ull << 32u}, {0x18u, 0u}, {0x40u, (639ull << 16u) | (447ull << 48u)},
                                  {0x47u, (1ull << 16u) | (1ull << 17u)}, {0x45u, 0u}, {0x46u, 1u}, {0x49u, 0u}, {0x4Au, 0u}, {0x42u, 0u}};
                append(picture, flatSprite(100u, 100u, 200u, 200u, rgba(255u, 0u, 0u)));
                send(picture);
                // The game's own list: the blend with the weight in the picture's alpha, which is 0x80 here, all of the new colour.
                Writes list = {{0x42u, 0x54u}};
                append(list, {{0x00u, 6u | 0x40u}, {0x01u, rgba(0u, 0u, 255u)}, {0x05u, xyz(120u, 120u)}, {0x05u, xyz(160u, 160u)}});
                send(list);
                // The next one draws as always, and with the blend that the list left behind.
                send({{0x00u, 6u | 0x40u}, {0x01u, rgba(0u, 255u, 0u)}, {0x05u, xyz(170u, 170u)}, {0x05u, xyz(190u, 190u)}});
                regs.vsyncTick.store(1u);
                gs.latchHostPresentationFrame();
                Frame frame;
                gs.copyLatchedHostPresentationFrame(frame.pixels, frame.width, frame.height);
                ps2gs::AttachGpuRenderer(gs, nullptr);
                t.Equals(frame.rgb(110u, 110u), 0x0000FFu, "the picture");
                t.Equals(frame.rgb(140u, 140u), blur ? 0xFF0000u : 0x0000FFu, blur ? "with the blur" : "without the blur");
                t.Equals(frame.rgb(180u, 180u), 0x00FF00u, "what comes after it");
            }
            ps2_host::farBlur.store(true);
        });

        // The camera of the game has no colours. The game takes each point of the picture for two of 16 bits, to have the green where the alpha
        // goes, and paints that byte over the picture through a palette.
        tc.Run("one channel of the picture through a palette looks as on the console", [](TestCase &t)
        {
            std::vector<uint8_t> kept; // the photograph, a row each time, as the game asks for it to put it in the album
            const auto seen = [&t, &kept](uint32_t nativeSamples)
            {
                std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
                GSRegisters regs{};
                setDisplay(regs);
                GS gs;
                gs.init(vram.data(), static_cast<uint32_t>(vram.size()), &regs);
                std::unique_ptr<ps2gs::GpuRenderer> renderer;
                if (nativeSamples != 0u)
                {
                    renderer = ps2gs::CreateParallelGsRenderer(1u);
                    t.IsTrue(renderer != nullptr, "a Vulkan device is needed for the GPU renderer");
                    if (!renderer)
                        return Frame{};
                    renderer->bind(regs, regs);
                    renderer->setNative(640u, 448u, nativeSamples);
                    regs.vsyncTick.store(1u);
                    ps2gs::AttachGpuRenderer(gs, renderer.get());
                }
                const auto send = [&gs](const Writes &writes)
                {
                    const std::vector<uint8_t> packet = adPacket(writes);
                    gs.processGIFPacket(packet.data(), static_cast<uint32_t>(packet.size()));
                };
                constexpr uint32_t kDepthPage = 280u, kPalette = 0x3840u;
                std::vector<uint8_t> colours(16u * 16u * 4u);
                for (uint32_t i = 0u; i < 256u; ++i)
                {
                    uint8_t *const entry = &colours[((i & ~0x18u) | (i & 8u) << 1u | (i & 16u) >> 1u) * 4u];
                    entry[0] = static_cast<uint8_t>(255u - i);
                    entry[1] = static_cast<uint8_t>(i / 2u);
                    entry[2] = 40u;
                    entry[3] = 0x80u;
                }
                send({{0x50u, (static_cast<uint64_t>(kPalette) << 32u) | (1ull << 48u)}, {0x51u, 0u}, {0x52u, 16u | (16ull << 32u)}, {0x53u, 0u}});
                const std::vector<uint8_t> image = imagePacket(colours);
                gs.processGIFPacket(image.data(), static_cast<uint32_t>(image.size()));

                constexpr uint64_t kPicture = 10ull << 16u, kWhole = (639ull << 16u) | (447ull << 48u);
                Writes all = {{0x1Au, 1u}, {0x4Cu, kPicture}, {0x4Eu, kDepthPage | (1ull << 24u)}, {0x18u, 0u}, {0x40u, kWhole},
                              {0x47u, (1ull << 16u) | (1ull << 17u)}, {0x45u, 0u}, {0x46u, 1u}, {0x49u, 0u}, {0x4Au, 0u}, {0x42u, 0u}, {0x08u, 0u}};
                append(all, flatSprite(0u, 0u, 640u, 448u, rgba(10u, 20u, 200u)));
                append(all, flatSprite(100u, 100u, 200u, 200u, rgba(255u, 100u, 0u)));
                append(all, flatSprite(200u, 100u, 303u, 200u, rgba(0u, 250u, 90u)));
                // The low half of each point, which has the red and the green, over the high one of another picture: that of the depth.
                append(all, {{0x4Cu, kDepthPage | kPicture | (2ull << 24u)}, {0x4Eu, kDepthPage | (1ull << 24u) | (1ull << 32u)}, {0x40u, (639ull << 16u) | (895ull << 48u)},
                             {0x42u, 0xA8u | (128ull << 32u)}, {0x14u, 0u}, {0x3Bu, 0x80ull << 32u},
                             {0x06u, (10ull << 14u) | (2ull << 20u) | (10ull << 26u) | (10ull << 30u) | (1ull << 34u) | (1ull << 35u)}, {0x3Fu, 0u}, {0x00u, 6u | 0x10u | 0x40u | 0x100u}});
                for (uint32_t x = 0u; x < 640u; x += 16u)
                    append(all, {{0x03u, (x * 16u + 8u) | (8u << 16u)}, {0x05u, xyz(x + 8u, 0u)}, {0x03u, (x * 16u + 136u) | (14344u << 16u)}, {0x05u, xyz(x + 16u, 896u)}});
                append(all, {{0x4Cu, kPicture}, {0x40u, kWhole}, {0x42u, 0x44u}, {0x14u, (1ull << 5u) | (1ull << 6u)},
                             {0x06u, (kDepthPage * 32u) | (10ull << 14u) | (27ull << 20u) | (10ull << 26u) | (10ull << 30u) | (1ull << 34u) | (static_cast<uint64_t>(kPalette) << 37u) | (1ull << 61u)},
                             {0x3Fu, 0u}, {0x01u, 0x7F7F7F7Full | (0x3F800000ull << 32u)},
                             {0x03u, 8u | (8u << 16u)}, {0x05u, xyz(0u, 0u)}, {0x03u, 10248u | (7176u << 16u)}, {0x05u, xyz(640u, 448u)}});
                // The photograph: a part of that, shrunk over the depth to 256 by 256 points, and shown from there.
                append(all, {{0x4Cu, kDepthPage | (4ull << 16u) | (1ull << 24u) | (0xFF000000ull << 32u)},
                             {0x06u, (10ull << 14u) | (10ull << 26u) | (10ull << 30u) | (1ull << 35u)}, {0x3Fu, 0u}, {0x00u, 6u | 0x10u | 0x100u},
                             {0x03u, 1288u | (1288u << 16u)}, {0x05u, xyz(0u, 0u)}, {0x03u, 5384u | (3336u << 16u)}, {0x05u, xyz(256u, 256u)},
                             {0x4Cu, kPicture}, {0x06u, (kDepthPage * 32u) | (4ull << 14u) | (8ull << 26u) | (8ull << 30u) | (1ull << 34u)}, {0x3Fu, 0u},
                             {0x01u, rgba(128u, 128u, 128u)}, {0x03u, 8u | (8u << 16u)}, {0x05u, xyz(330u, 10u)}, {0x03u, 4088u | (4088u << 16u)}, {0x05u, xyz(586u, 266u)}});
                append(all, flatSprite(400u, 300u, 450u, 350u, rgba(9u, 8u, 7u))); // and what comes later has its own
                send(all);
                regs.vsyncTick.store(2u);
                if (renderer)
                    renderer->waitIdle();
                gs.latchHostPresentationFrame();
                Frame frame;
                gs.copyLatchedHostPresentationFrame(frame.pixels, frame.width, frame.height);
                kept.assign(256u * 256u * 4u, 0u);
                for (uint32_t y = 0u; y < 256u; ++y)
                {
                    send({{0x50u, (kDepthPage * 32u) | (4ull << 16u)}, {0x51u, static_cast<uint64_t>(y) << 16u}, {0x52u, 256u | (1ull << 32u)}, {0x53u, 1u}});
                    gs.consumeLocalToHostBytes(&kept[y * 1024u], 1024u);
                }
                ps2gs::AttachGpuRenderer(gs, nullptr);
                return frame;
            };
            const Frame console = seen(0u);
            const std::vector<uint8_t> album = kept;
            const auto near = [](uint32_t a, uint32_t b)
            {
                for (uint32_t shift = 0u; shift < 24u; shift += 8u)
                    if (std::abs(static_cast<int>(a >> shift & 0xFFu) - static_cast<int>(b >> shift & 0xFFu)) > 2)
                        return false;
                return true;
            };
            t.IsTrue(near(console.rgb(150u, 150u), 155u | 50u << 8u | 40u << 16u), "CPU reference: a green of 100 through the palette");
            for (const uint32_t samples : {1u, 4u})
            {
                const Frame frame = seen(samples);
                for (const uint32_t at : {(90u * 256u + 70u) * 4u, (90u * 256u + 170u) * 4u, (5u * 256u + 5u) * 4u})
                    t.IsTrue(near(kept[at] | kept[at + 1u] << 8u | kept[at + 2u] << 16u, album[at] | album[at + 1u] << 8u | album[at + 2u] << 16u),
                             "in the album, with " + std::to_string(samples) + " samples: " + std::to_string(kept[at]) + "," + std::to_string(kept[at + 1u]) + " for " + std::to_string(album[at]) +
                                 "," + std::to_string(album[at + 1u]));
                for (const auto &[x, y] : {std::pair{5u, 5u}, {150u, 150u}, {199u, 199u}, {201u, 101u}, {290u, 150u}, {301u, 150u}, {320u, 440u}, {635u, 2u}, {420u, 320u}, {380u, 200u}, {400u, 100u}, {500u, 100u}, {500u, 220u}})
                    t.IsTrue(near(frame.rgb(x, y), console.rgb(x, y)), "with " + std::to_string(samples) + " samples at " + std::to_string(x) + "," + std::to_string(y) + ": " +
                                                                           std::to_string(frame.rgb(x, y)) + " for " + std::to_string(console.rgb(x, y)));
            }
        });

        tc.Run("a blend that gives back what was there changes nothing, and its neighbours do", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GSRegisters regs{};
            setDisplay(regs);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), &regs);
            const std::unique_ptr<ps2gs::GpuRenderer> renderer = ps2gs::CreateParallelGsRenderer(1u);
            t.IsTrue(renderer != nullptr, "a Vulkan device is needed for the GPU renderer");
            if (!renderer)
                return;
            renderer->bind(regs, regs);
            ps2gs::AttachGpuRenderer(gs, renderer.get());
            const auto blended = [](uint64_t alpha, uint32_t x, uint64_t frame)
            {
                return Writes{{0x4Cu, frame}, {0x42u, alpha}, {0x00u, 6u | 0x40u}, {0x01u, rgba(0u, 0u, 200u)}, {0x05u, xyz(x, 100u)}, {0x05u, xyz(x + 20u, 120u)}};
            };
            constexpr uint64_t kColor = (10ull << 16u) | (0xFF000000ull << 32u), kAll = 10ull << 16u; // with the alpha masked, and without
            Writes all = {{0x1Au, 1u}, {0x4Cu, kAll}, {0x4Eu, 1ull << 32u}, {0x18u, 0u}, {0x40u, (639ull << 16u) | (447ull << 48u)},
                          {0x47u, (1ull << 16u) | (1ull << 17u)}, {0x45u, 0u}, {0x46u, 1u}, {0x49u, 0u}, {0x4Au, 0u}, {0x42u, 0u}};
            append(all, flatSprite(0u, 0u, 640u, 448u, rgba(100u, 0u, 0u)));
            append(all, blended(0x68u, 100u, kColor));                         // Cs * 0 + Cd
            append(all, blended(0x68u | (0x80ull << 32u), 140u, kColor));      // Cs * 1 + Cd
            append(all, blended(0x68u, 180u, kAll));                           // Cs * 0 + Cd, and the alpha of the sprite
            const std::vector<uint8_t> packet = adPacket(all);
            gs.processGIFPacket(packet.data(), static_cast<uint32_t>(packet.size()));
            // (Cs - Cd) * Ad + Cd reads the alpha that the third left, 0x80 like the rest
            const std::vector<uint8_t> after = adPacket(blended(0x44u, 180u, kColor));
            gs.processGIFPacket(after.data(), static_cast<uint32_t>(after.size()));
            regs.vsyncTick.store(1u);
            gs.latchHostPresentationFrame();
            Frame frame;
            gs.copyLatchedHostPresentationFrame(frame.pixels, frame.width, frame.height);
            ps2gs::AttachGpuRenderer(gs, nullptr);
            t.Equals(frame.rgb(110u, 110u), 100u, "times zero");
            t.Equals(frame.rgb(150u, 110u), 100u | (200u << 16u), "times one");
            t.Equals(frame.rgb(190u, 110u), 200u << 16u, "a plain blend over the third");
        });

        tc.Run("a picture can stay on the GPU for the window, which gives it back", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GSRegisters regs{};
            setDisplay(regs, 640u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), &regs);
            const std::unique_ptr<ps2gs::GpuRenderer> renderer = ps2gs::CreateParallelGsRenderer(4u);
            t.IsTrue(renderer != nullptr, "a Vulkan device is needed for the GPU renderer");
            if (!renderer || !renderer->setShared(true))
                return; // this GPU cannot share its memory
            renderer->bind(regs, regs);
            ps2gs::AttachGpuRenderer(gs, renderer.get());

            ps2gs::SharedPicture picture;
            t.IsTrue(!renderer->takeShared(picture, 0), "before the first vblank there is none");
            std::set<uint32_t> held;
            uint64_t tick = 0u;
            for (int i = 0; i < 4; ++i)
            {
                regs.vsyncTick.store(++tick);
                gs.latchHostPresentationFrame();
                picture = {};
                t.IsTrue(renderer->takeShared(picture, 0), "every vblank has its picture");
                t.IsTrue(picture.width == 1280u && picture.height == 896u, "at the size it is drawn");
                t.IsTrue(picture.memory != nullptr && picture.bytes >= 1280u * 896u * 4u, "with memory that can be opened");
                held.insert(picture.slot);
            }
            t.Equals(held.size(), static_cast<size_t>(4u), "one that is being shown is not drawn over");
            for (const uint32_t slot : held)
                renderer->releaseShared(slot);
            for (int i = 0; i < 8; ++i)
            {
                regs.vsyncTick.store(++tick);
                gs.latchHostPresentationFrame();
                t.IsTrue(renderer->takeShared(picture, 0), "and it goes on when they are given back");
                renderer->releaseShared(picture.slot);
            }

            // The window asks far more often than the game puts pictures up.
            const auto next = [&](uint64_t page)
            {
                regs.dispfb1 = (regs.dispfb1 & ~0x1FFull) | page;
                regs.vsyncTick.store(++tick);
                gs.latchHostPresentationFrame();
                ps2gs::SharedPicture taken;
                t.IsTrue(renderer->takeShared(taken, 0), "there is always one");
                renderer->releaseShared(taken.slot);
                return taken;
            };
            const ps2gs::SharedPicture first = next(0u), second = next(0u), flipped = next(70u);
            ps2gs::SharedPicture again;
            t.IsTrue(renderer->takeShared(again, 0) && again.tick == flipped.tick && again.flips == flipped.flips, "asking again gives the same");
            renderer->releaseShared(again.slot);
            t.IsTrue(second.tick != first.tick && second.flips == first.flips, "another vblank with the same page: the game has nothing new");
            t.Equals(flipped.flips, second.flips + 1u, "another page: a new picture");

            // Two that are ready at once, when each has to be seen: first one, and in the next refresh the other.
            const auto put = [&]()
            {
                regs.vsyncTick.store(++tick);
                tick % 2u == 0u ? renderer->endPicture() : renderer->writeRegister(0x3Fu, 0u); // whatever comes after a vblank ends the picture before it
            };
            const auto takeAfter = [&](uint64_t last)
            {
                ps2gs::SharedPicture taken;
                for (int i = 0; i < 1000 && taken.tick <= last; ++i)
                {
                    std::this_thread::sleep_for(std::chrono::milliseconds(1)); // the GPU has to finish it
                    renderer->takeShared(taken, 1);
                }
                renderer->releaseShared(taken.slot);
                return taken;
            };
            const uint64_t before = tick;
            put();
            put();
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            const ps2gs::SharedPicture older = takeAfter(before), newer = takeAfter(older.tick);
            t.IsTrue(older.tick == before + 1u && newer.tick == before + 2u, "both are kept, in their order");
            t.IsTrue(older.drawnAt != 0 && newer.drawnAt >= older.drawnAt, "and it is known when they were drawn");

            t.IsTrue(renderer->setShared(false), "it can go back to the CPU");
            regs.vsyncTick.store(++tick);
            gs.latchHostPresentationFrame();
            Frame frame;
            t.IsTrue(gs.copyLatchedHostPresentationFrame(frame.pixels, frame.width, frame.height) && frame.width == 1280u, "where the pixels are again");
            ps2gs::AttachGpuRenderer(gs, nullptr);
        });

        tc.Run("a drawing that is made larger has clean edges, and nothing else changes", [](TestCase &t)
        {
            using ps2gs::SharpArt;
            constexpr uint32_t kSide = 16u, kLarge = kSide * SharpArt::kTimes, kWhite = 0x80FFFFFFu;
            const auto alphaOf = [](uint32_t texel) { return static_cast<int>(texel >> 24u); };
            std::vector<uint32_t> disc(kSide * kSide), level(kSide * kSide), slope(kSide * kSide);
            for (uint32_t y = 0u; y < kSide; ++y)
                for (uint32_t x = 0u; x < kSide; ++x)
                {
                    const float away = std::hypot(static_cast<float>(x) - 7.5f, static_cast<float>(y) - 7.5f);
                    disc[y * kSide + x] = static_cast<uint32_t>(std::clamp(5.5f - away, 0.0f, 1.0f) * 128.0f) << 24u | 0xFFFFFFu;
                    level[y * kSide + x] = 0x80305070u;
                    slope[y * kSide + x] = 0x80000000u | (100u + x) * 0x10101u;
                }
            const std::vector<uint32_t> large = SharpArt::enlarged(disc, kSide, kSide, true);
            t.Equals(large.size(), static_cast<size_t>(kLarge) * kLarge, "four times each side");
            const auto row = [&](uint32_t column) { return alphaOf(large[kLarge / 2u * kLarge + column]); };
            t.IsTrue(row(0u) == 0 && row(kLarge / 2u) == 128 && large[kLarge / 2u * kLarge + kLarge / 2u] == kWhite, "what is out stays out and what is in, in");
            int between = 0;
            for (uint32_t x = 0u; x < kLarge / 2u; ++x)
                between += row(x) > 6 && row(x) < 122 ? 1 : 0;
            t.IsTrue(between >= 1 && between <= 3, "the edge takes less than one of its points: " + std::to_string(between));
            bool round = true, white = true;
            for (uint32_t y = 0u; y < kLarge; ++y)
                for (uint32_t x = 0u; x < kLarge; ++x)
                {
                    const float away = std::hypot((static_cast<float>(x) + 0.5f) / 4.0f - 8.0f, (static_cast<float>(y) + 0.5f) / 4.0f - 8.0f);
                    const int alpha = alphaOf(large[y * kLarge + x]);
                    round = round && (away > 4.5f || alpha > 100) && (away < 5.6f || alpha < 28);
                    white = white && (alpha == 0 || (large[y * kLarge + x] & 0xFFFFFFu) == 0xFFFFFFu);
                }
            t.IsTrue(round, "it is as round as it was");
            t.IsTrue(white, "and no other colour comes out at its edge");
            const std::vector<uint32_t> same = SharpArt::enlarged(level, kSide, kSide, true);
            t.IsTrue(std::all_of(same.begin(), same.end(), [](uint32_t texel) { return texel == 0x80305070u; }), "what has no edges is the same");
            const std::vector<uint32_t> soft = SharpArt::enlarged(slope, kSide, kSide, true);
            bool smooth = true;
            for (uint32_t x = 1u; x < kLarge; ++x)
                smooth = smooth && (soft[x] & 0xFFu) >= (soft[x - 1u] & 0xFFu) && (soft[x] & 0xFFu) - (soft[x - 1u] & 0xFFu) <= 1u;
            t.IsTrue(smooth, "and what goes little by little still does");

            std::array<size_t, 12> starts = {};
            std::vector<uint32_t> all = same;
            t.Equals(SharpArt::addSmaller(all, kLarge, kLarge, starts), 7u, "its smaller sizes, down to one point");
            t.IsTrue(all.size() == 5461u && starts[6] == 5460u && all.back() == 0x80305070u, "one after another");
        });

        tc.Run("only what a game puts over its picture is drawn again, and nothing of its world", [](TestCase &t)
        {
            using ps2gs::SharpArt;
            using Lies = SharpArt::Lies;
            const SharpArt::Corner a = {100u, 100u, 1.0f, 0u}, b = {900u, 100u, 1.0f, 0u}, c = {100u, 700u, 1.0f, 0u};
            t.IsTrue(SharpArt::liesAt(false, a, b, c) == Lies::OnTop, "a letter: flat, with no depth, whatever there is behind it");
            t.IsTrue(SharpArt::liesAt(true, a, b, c) == Lies::InTheWorld, "a leaf that faces the camera may be behind a wall");
            t.IsTrue(SharpArt::liesAt(true, a, a, a) == Lies::InTheWorld, "a wall says so even with a triangle that has nothing inside");
            t.IsTrue(SharpArt::liesAt(false, a, a, a) == Lies::NotSaid && SharpArt::liesAt(false, a, b, b) == Lies::NotSaid, "between two strips there are triangles with nothing inside: the next one will say");
            SharpArt::Corner far = c;
            far.q = 0.5f;
            t.IsTrue(SharpArt::liesAt(false, a, b, far) == Lies::InTheWorld, "a shadow on the ground goes away from whoever looks");
            SharpArt::Corner deep[3] = {a, b, c};
            for (SharpArt::Corner &corner : deep)
                corner.depth = 66742u;
            t.IsTrue(SharpArt::liesAt(false, deep[0], deep[1], deep[2]) == Lies::InTheWorld, "the light of a lamp has the depth of the lamp");
        });

        tc.Run("larger drawings are worked out apart, and whoever asked may go away", [](TestCase &t)
        {
            using ps2gs::SharpArt;
            const auto drawing = [](uint64_t hash)
            {
                SharpArt::Drawing one;
                one.hash = hash;
                one.columns = one.rows = 128u;
                one.texels.assign(128u * 128u, 0x40102030u);
                return one;
            };
            {
                SharpArt art;
                t.IsTrue(art.ask(drawing(7u)) && art.ask(drawing(9u)), "there is room for them");
                SharpArt::Drawing done;
                std::set<uint64_t> found;
                for (int i = 0; i < 2000 && found.size() < 2u; ++i)
                {
                    if (!art.take(done))
                    {
                        std::this_thread::sleep_for(std::chrono::milliseconds(5));
                        continue;
                    }
                    found.insert(done.hash);
                    t.IsTrue(done.columns == 512u && done.rows == 512u && done.levels == 10u && done.leastAlpha == 0x40u && done.mostAlpha == 0x40u, "with all its sizes");
                }
                t.IsTrue(found == std::set<uint64_t>{7u, 9u} && !art.take(done), "each of them once");
            }
            SharpArt gone;
            int asked = 0;
            while (asked < 200 && gone.ask(drawing(1u)))
                ++asked;
            t.IsTrue(asked >= 64 && asked < 200, "it does not take more than it can do");
        });

        tc.Run("a 512-wide picture reaches the screen as the CPU one does", [](TestCase &t)
        {
            const Result cpu = render(0u, 512u);
            const Result gpu = render(1u, 512u);
            t.IsTrue(gpu.attached, "a Vulkan device is needed for the GPU renderer");
            if (!gpu.attached)
                return;

            t.Equals(cpu.first.width, 512u, "CPU reference: frame width");
            t.Equals(gpu.first.width, cpu.first.width, "frame width");
            t.Equals(gpu.first.height, cpu.first.height, "frame height");
            const std::pair<uint32_t, uint32_t> points[] = {
                {100u, 100u}, {150u, 150u}, {199u, 199u}, {200u, 200u}, {310u, 105u}, {400u, 300u}, {449u, 349u}};
            for (const auto &[x, y] : points)
                t.Equals(gpu.first.rgb(x, y), cpu.first.rgb(x, y), "at " + std::to_string(x) + "," + std::to_string(y));
        }); });
}

#else

void register_ps2_gs_gpu_tests()
{
}

#endif
