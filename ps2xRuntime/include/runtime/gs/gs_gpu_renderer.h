#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <unordered_map>
#include <vector>

class GS;
struct GSRegisters;
struct GSPresentationRequest;
struct PresentationFrame;

// A GS renderer on the host GPU. While one is attached to a GS front end, the front end hands it the raw graphics
// traffic instead of parsing it for the CPU rasterizer, and takes presentation frames and local-to-host transfers from
// it. Like ps2_gfx_thread.h, this stays out of gs_frontend.h and of everything recompiled game code includes.
namespace ps2gs
{
    // A picture that stays in the memory of the GPU, for a window that draws there with another library.
    struct SharedPicture
    {
        uint32_t slot = 0u;                // which of the renderer's pictures
        void *memory = nullptr;            // when the slot has new memory, a handle to it (opaque Win32), to be closed by whoever gets it
        uint64_t bytes = 0u;               // of that memory, which holds an RGBA8 image with optimal tiling
        uint32_t width = 0u, height = 0u;
        std::array<uint8_t, 16> device{};  // the UUID of the GPU
        uint64_t tick = 0u;                // the vblank that it is of
        uint64_t flips = 0u;               // how many times the game had put another one up: a slow game shows each for several vblanks
        int64_t drawnAt = 0;               // when all of it had been handed to the GPU, in nanoseconds of the steady clock
    };

    // To be drawn in the place of a texture of the game, at any size: 8 bits for each of red (the lowest), green, blue and alpha, of which 128
    // lets nothing through.
    struct TexturePicture
    {
        uint32_t width = 0u, height = 0u;
        std::vector<uint32_t> texels;
    };
    using TexturePictures = std::unordered_map<uint64_t, TexturePicture>; // by what the one of the game holds: PS2X_GS_TEXTURES tells

    class GpuRenderer
    {
    public:
        virtual ~GpuRenderer() = default;

        // `privileged` receives FINISH, SIGNAL and LABEL. `display` holds the display registers as of the graphics
        // being processed: a new vblank there means the frame before it is complete.
        virtual void bind(GSRegisters &privileged, const GSRegisters &display) = 0;
        virtual void reset() = 0;

        // One complete GIF packet, as the GIF receives it.
        virtual void gifTransfer(const uint8_t *data, uint32_t sizeBytes) = 0;
        // A register written outside a packet, by its A+D address.
        virtual void writeRegister(uint8_t address, uint64_t value) = 0;
        // The data of a host-to-local transfer whose registers have been written.
        virtual void transferData(const uint8_t *data, uint32_t sizeBytes) = 0;
        // Reads a local-to-host transfer.
        virtual uint32_t readTransfer(uint8_t *destination, uint32_t maxBytes) = 0;

        // The picture of the newest vblank. With no graphics queued behind `live` (`upToDate`), a vblank in it that
        // nothing has been processed after is shown too; what the renderer itself still holds is processed first.
        // Returns false when there is no picture yet.
        virtual bool present(const GSPresentationRequest &live, bool upToDate, PresentationFrame &frame) = 0;

        // With `shared`, present leaves the frame without pixels and takeShared gives the picture instead. Returns whether it is so.
        virtual bool setShared(bool shared) { return !shared; }
        // The picture for this refresh of the monitor, to be asked for once in each: the next one, when every picture stays for `each`
        // refreshes, or the newest with 0. The renderer does not touch it again until releaseShared.
        virtual bool takeShared(SharedPicture &picture, int each) { return static_cast<void>(picture), static_cast<void>(each), false; }
        virtual void releaseShared(uint32_t slot) { static_cast<void>(slot); }

        // With `async`, gifTransfer, writeRegister and transferData only copy what they are given and a thread of the
        // renderer's own works through it in order, so the caller is not held up by the GPU driver or by the work of
        // setting the graphics up. bind, reset, readTransfer and present wait for what was handed over before them.
        virtual void setAsync(bool async) = 0;
        // How long it has had to wait for the GPU to finish older pictures, in seconds since the start.
        virtual double secondsWaitingForGpu() const { return 0.0; }
        // How long the GPU has worked for it, in seconds since the start; 0 when it does not say.
        virtual double secondsOfGpu() const { return 0.0; }
        // Another number of samples per pixel (1, 2, 4, 8 or 16), from the next picture on.
        virtual void setSamples(uint32_t samples) { static_cast<void>(samples); }

        // Draws with the card's own circuits for triangles instead of doing all that the GS does, from the next picture on: several times
        // faster, at any size, with so many samples for each point (1, 2, 4 or 8). From any thread. No width goes back to the other way.
        virtual void setNative(uint32_t width, uint32_t height, uint32_t samples) { static_cast<void>(width), static_cast<void>(height), static_cast<void>(samples); }
        virtual bool drawsNatively() const { return false; }
        // Only for that way of drawing, from the next picture on. From any thread.
        virtual void setTexturePictures(TexturePictures pictures) { static_cast<void>(pictures); }
        // Whether letters, icons and whatever else lies flat on the screen is drawn again larger, with its edges clean. The same.
        virtual void setSharpArt(bool sharp) { static_cast<void>(sharp); }
        // There is a new vblank in `display` (see bind), and nothing to draw after it yet: the picture before it is finished.
        virtual void endPicture() {}
        // Returns once everything handed over so far has been processed (at once without `async`).
        virtual void waitIdle() = 0;
    };

    // Routes `gs` through `renderer` until called again with nullptr. The caller owns the renderer and detaches it
    // before destroying it or `gs`. One GS at a time.
    void AttachGpuRenderer(GS &gs, GpuRenderer *renderer);
    GpuRenderer *AttachedGpuRenderer(const GS &gs);
    // Waits for the attached renderer, if there is one, to get through what it was handed (see GpuRenderer::waitIdle).
    void WaitGpuRendererIdle();
    void EndGpuRendererPicture();

    // paraLLEl-GS on a Vulkan device of its own, with 1, 2, 4, 8 or 16 samples per pixel; nullptr when no device can
    // run it. Only in builds configured with PS2X_PARALLEL_GS_DIR.
    std::unique_ptr<GpuRenderer> CreateParallelGsRenderer(uint32_t superSampling);
}
