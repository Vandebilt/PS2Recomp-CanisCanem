#include "MiniTest.h"
#include "runtime/gs/gs_frontend.h"
#include "runtime/ps2_memory.h"

#ifdef PS2X_HAS_PARALLEL_GS

#include "runtime/gs/gs_gpu_renderer.h"
#include "runtime/ps2_host_options.h"

#include <cstdint>
#include <cstring>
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
    // `async` has the GPU renderer work through what it is given on a thread of its own.
    Result render(uint32_t gpuSamples, uint32_t width = 640u, bool async = false)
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
        regs.vsyncTick.store(1u);
        latch(result.first);

        const std::vector<uint8_t> green = adPacket(flatSprite(100u, 100u, 200u, 200u, rgba(0u, 255u, 0u)));
        result.nativePacket = gs.processNativePackedGIFPacket(green.data(), static_cast<uint32_t>(green.size()));
        regs.vsyncTick.store(2u);
        latch(result.second);

        regs.vsyncTick.store(3u);
        send(flatSprite(100u, 100u, 200u, 200u, rgba(255u, 255u, 0u)));
        latch(result.third);

        gs.writeRegister(0x50u, kTextureBlock | (1ull << 16u));
        gs.writeRegister(0x51u, 0u);
        gs.writeRegister(0x52u, 64u | (32ull << 32u));
        gs.writeRegister(0x53u, 1u);
        result.readBack.assign(texels.size(), 0u);
        gs.consumeLocalToHostBytes(result.readBack.data(), static_cast<uint32_t>(result.readBack.size()));

        ps2gs::AttachGpuRenderer(gs, nullptr);
        return result;
    }
}

void register_ps2_gs_gpu_tests()
{
    MiniTest::Case("PS2 GS on the GPU", [](TestCase &tc)
                   {
        tc.Run("the GPU renderer shows what the CPU one does, frame by frame", [](TestCase &t)
        {
            const Result cpu = render(0u);
            const Result gpu = render(1u);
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
                {400u, 300u}, {449u, 349u}, {450u, 350u}};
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
            t.IsTrue(!renderer->takeShared(picture), "before the first vblank there is none");
            std::set<uint32_t> held;
            uint64_t tick = 0u;
            for (int i = 0; i < 4; ++i)
            {
                regs.vsyncTick.store(++tick);
                gs.latchHostPresentationFrame();
                picture = {};
                t.IsTrue(renderer->takeShared(picture), "every vblank has its picture");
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
                t.IsTrue(renderer->takeShared(picture), "and it goes on when they are given back");
                renderer->releaseShared(picture.slot);
            }

            // The window asks far more often than the game puts pictures up.
            const auto next = [&](uint64_t page)
            {
                regs.dispfb1 = (regs.dispfb1 & ~0x1FFull) | page;
                regs.vsyncTick.store(++tick);
                gs.latchHostPresentationFrame();
                ps2gs::SharedPicture taken;
                t.IsTrue(renderer->takeShared(taken), "there is always one");
                renderer->releaseShared(taken.slot);
                return taken;
            };
            const ps2gs::SharedPicture first = next(0u), second = next(0u), flipped = next(70u);
            ps2gs::SharedPicture again;
            t.IsTrue(renderer->takeShared(again) && again.tick == flipped.tick && again.flips == flipped.flips, "asking again gives the same");
            renderer->releaseShared(again.slot);
            t.IsTrue(second.tick != first.tick && second.flips == first.flips, "another vblank with the same page: the game has nothing new");
            t.Equals(flipped.flips, second.flips + 1u, "another page: a new picture");

            t.IsTrue(renderer->setShared(false), "it can go back to the CPU");
            regs.vsyncTick.store(++tick);
            gs.latchHostPresentationFrame();
            Frame frame;
            t.IsTrue(gs.copyLatchedHostPresentationFrame(frame.pixels, frame.width, frame.height) && frame.width == 1280u, "where the pixels are again");
            ps2gs::AttachGpuRenderer(gs, nullptr);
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
