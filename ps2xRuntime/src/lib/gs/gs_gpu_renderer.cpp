#include "runtime/ps2_host_options.h"
#include "../ps2_picture_pacer.h"
#include "../ps2_thread_turns.h"
#include "runtime/gs/gs_gpu_renderer.h"
#include "runtime/gs/gs_shader_cache.h"
#include "runtime/gs/gs_types.h"
#include "runtime/ps2_memory.h"

#include "gs_native.h"

#include "context.hpp"
#include "device.hpp"
#include "gs_interface.hpp"
#include "thread_id.hpp"

#include <string>
#include <emmintrin.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace ps2gs
{
    namespace
    {
        // Positions of the privileged registers in paraLLEl-GS's copy: they are 16 bytes apart, as on the PS2.
        enum PrivSlot : uint32_t
        {
            kPmode = 0,
            kSmode1 = 2,
            kSmode2 = 4,
            kDispfb1 = 14,
            kDisplay1 = 16,
            kDispfb2 = 18,
            kDisplay2 = 20,
            kBgcolor = 28,
        };

        // A PresentationFrame's rows are at least this many pixels apart, as the CPU backend lays them out.
        constexpr uint32_t kRowPixels = 640u;

        // 640x448 at the usual NTSC position: the picture the CPU backend shows for a display of no usable size.
        constexpr uint64_t kStandardDisplay =
            636ull | (50ull << 12u) | (3ull << 23u) | (2559ull << 32u) | (447ull << 44u);

        // Whether a display circuit has anything set up, by the CPU backend's rule.
        bool isSetUp(uint64_t display, uint64_t dispfb)
        {
            const bool sized = (display >> 32u) != 0u || ((display >> 23u) & 0xFu) != 0u;
            return sized || ((dispfb >> 9u) & 0x3Fu) != 0u;
        }

        // Before the game programs DISPLAY, its size reads as one pixel, which paraLLEl-GS would stretch to a picture
        // thousands of pixels wide.
        uint64_t usableDisplay(uint64_t display)
        {
            const uint32_t width = (static_cast<uint32_t>((display >> 32u) & 0xFFFu) + 1u) /
                                   (static_cast<uint32_t>((display >> 23u) & 0xFu) + 1u);
            const uint32_t height = static_cast<uint32_t>((display >> 44u) & 0x7FFu) + 1u;
            return width < 64u || height < 64u ? kStandardDisplay : display;
        }

        struct Display
        {
            uint64_t pmode = 0;
            uint64_t smode2 = 0;
            uint64_t dispfb1 = 0;
            uint64_t display1 = 0;
            uint64_t dispfb2 = 0;
            uint64_t display2 = 0;
            uint64_t bgcolor = 0;
            uint64_t tick = 0;
        };

        // The most that waits for the thread of an asynchronous renderer before whoever hands graphics over has to wait: so much
        // data, or so many vblanks, which is what keeps the picture from falling behind the controls.
        constexpr size_t kMaxQueuedBytes = 32u * 1024u * 1024u;
        constexpr uint32_t kMaxQueuedFrames = 2u;

        // One thing from the graphics stream, kept until the worker thread gets to it.
        struct Item
        {
            enum class Kind : uint8_t
            {
                Packet,   // data: whole quadwords of one GIF packet
                Register, // `address` and `value`
                Image,    // data: that of a host-to-local transfer
                Nothing,  // only the vblank before it
            };
            Kind kind = Kind::Packet;
            uint8_t address = 0u;
            bool newFrame = false; // a vblank passed since the item before; the next of `displays` is what it left behind
            uint32_t size = 0u;    // the data is at `offset` of the batch
            size_t offset = 0u;
            uint64_t value = 0u;
        };

        // What the worker takes at once. A frame has thousands of packets, most of them of a few hundred bytes, so their data
        // share one buffer that is used again and again.
        struct Batch
        {
            std::vector<Item> items;
            std::vector<uint8_t> bytes;
            std::vector<Display> displays;

            void clear()
            {
                items.clear();
                bytes.clear();
                displays.clear();
            }
        };

        // Bully's blur of what is far is one list of registers: it turns the depth into the alpha of the picture (which takes
        // three passes over the whole screen and eighty strips), shrinks the picture and lays that twice over it with the blend
        // (Cs - Cd) * Ad + Cd, which nothing else uses. This finds the list: where its entries are, and how many. See
        // ps2_host::farBlur.
        struct RegisterList
        {
            size_t at = 0u, count = 0u;
        };

        RegisterList farBlurList(const uint8_t *data, size_t bytes)
        {
            size_t at = 0u;
            while (at + 16u <= bytes)
            {
                uint64_t tag, registers;
                std::memcpy(&tag, data + at, 8u);
                std::memcpy(&registers, data + at + 8u, 8u);
                at += 16u;
                const size_t loops = tag & 0x7FFFu, perLoop = (tag >> 60u) != 0u ? tag >> 60u : 16u;
                switch (tag >> 58u & 3u)
                {
                case 0u: // PACKED: only lists of address and data can set it
                    if (perLoop == 1u && (registers & 15u) == 14u)
                    {
                        for (size_t i = 0u; i < loops && at + (i + 1u) * 16u <= bytes; ++i)
                            if (data[at + i * 16u + 8u] == 0x42u && data[at + i * 16u] == 0x54u)
                                return {at, std::min(loops, (bytes - at) / 16u)};
                    }
                    at += loops * perLoop * 16u;
                    break;
                case 1u: // REGLIST
                    at += (loops * perLoop * 8u + 15u) & ~size_t{15u};
                    break;
                default: // IMAGE
                    at += loops * 16u;
                    break;
                }
            }
            return {};
        }

        // PS2X_GIF_DUMP="file;seconds" writes the GIF packets of the 60 ms that follow that second of the run, each after its
        // size, to look at how a game puts a picture together.
        void recordPacket(const uint8_t *data, size_t bytes)
        {
            using clock = std::chrono::steady_clock;
            struct Recorder
            {
                std::FILE *file = nullptr;
                clock::time_point from, to;
                Recorder()
                {
                    const char *text = std::getenv("PS2X_GIF_DUMP");
                    const char *split = text != nullptr ? std::strchr(text, ';') : nullptr;
                    if (split == nullptr)
                        return;
                    file = std::fopen(std::string(text, split).c_str(), "wb");
                    from = clock::now() + std::chrono::milliseconds(static_cast<int>(std::atof(split + 1) * 1000.0));
                    to = from + std::chrono::milliseconds(60);
                }
            };
            static Recorder s_recorder;
            if (s_recorder.file == nullptr)
                return;
            const auto now = clock::now();
            if (now < s_recorder.from)
                return;
            if (now > s_recorder.to)
            {
                std::fclose(s_recorder.file);
                s_recorder.file = nullptr;
                return;
            }
            const uint32_t size = static_cast<uint32_t>(bytes);
            std::fwrite(&size, 4u, 1u, s_recorder.file);
            std::fwrite(data, 1u, bytes, s_recorder.file);
        }

        // A vblank's picture on its way back from the GPU.
        struct Capture
        {
            Vulkan::BufferHandle buffer;
            Vulkan::Fence fence;
            uint32_t width = 0u;
            uint32_t height = 0u;
            uint32_t displayFbp = 0u;
            uint64_t tick = 0u; // the vblank that it is of
            uint64_t flips = 0u; // see SharedPicture
            int64_t drawnAt = 0;
            bool reading = false;
            // The picture when it stays on the GPU: an image for others to use, the handle that nobody has taken yet, and whether
            // somebody is showing it.
            Vulkan::ImageHandle image;
            void *handle = nullptr;
            bool shown = false;
            bool shared = false; // the newest thing in the slot is in `image`, not in `buffer`
            bool drawing = false; // it is being filled: nobody else looks at it
        };

        ParallelGS::SuperSampling superSamplingFor(uint32_t samples)
        {
            return samples >= 16u  ? ParallelGS::SuperSampling::X16
                   : samples >= 8u ? ParallelGS::SuperSampling::X8
                   : samples >= 4u ? ParallelGS::SuperSampling::X4
                   : samples >= 2u ? ParallelGS::SuperSampling::X2
                                   : ParallelGS::SuperSampling::X1;
        }

        // Granite asks for what it uses itself, and gs_native.h needs one thing more: blending with two outputs of the program.
        struct WithDualSource final : Vulkan::DeviceFactory
        {
            bool has = false;

            VkDevice create_device(VkPhysicalDevice gpu, const VkDeviceCreateInfo *info) override
            {
                VkPhysicalDeviceFeatures can = {};
                vkGetPhysicalDeviceFeatures(gpu, &can);
                has = can.dualSrcBlend == VK_TRUE;
                for (auto *next = static_cast<VkBaseOutStructure *>(const_cast<void *>(info->pNext)); next != nullptr; next = next->pNext)
                    if (next->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2)
                        reinterpret_cast<VkPhysicalDeviceFeatures2 *>(next)->features.dualSrcBlend = can.dualSrcBlend;
                if (info->pEnabledFeatures != nullptr)
                    const_cast<VkPhysicalDeviceFeatures *>(info->pEnabledFeatures)->dualSrcBlend = can.dualSrcBlend;
                VkDevice device = VK_NULL_HANDLE;
                return vkCreateDevice(gpu, info, nullptr, &device) == VK_SUCCESS ? device : VK_NULL_HANDLE;
            }
        };

        class ParallelGsRenderer final : public GpuRenderer, public ParallelGS::SignalInterface, private NativeGs::Listener
        {
        public:
            bool init(uint32_t superSampling)
            {
                Util::register_thread_index(0u);
                if (!Vulkan::Context::init_loader(nullptr))
                    return false;
                m_context.set_device_factory(&m_factory);
                m_context.set_num_thread_indices(1u);
                if (!m_context.init_instance_and_device(nullptr, 0u, nullptr, 0u,
                                                        Vulkan::CONTEXT_CREATION_ENABLE_PUSH_DESCRIPTOR_BIT |
                                                            Vulkan::CONTEXT_CREATION_ENABLE_DESCRIPTOR_HEAP_BIT |
                                                            Vulkan::CONTEXT_CREATION_ENABLE_DESCRIPTOR_BUFFER_BIT))
                    return false;
                m_device.set_context(m_context);
                // The renderer has some hundreds of programs compiled when it starts, which takes several cores a minute or more, and
                // waits for those that are not ready when it needs them. PS2X_SHADER_CACHE=<file> says where to keep them, some 200 MB;
                // without it, among the temporary files.
                const char *kept = std::getenv("PS2X_SHADER_CACHE");
                std::error_code noFolder;
                const std::filesystem::path shaders = kept != nullptr ? std::filesystem::path(kept) : std::filesystem::temp_directory_path(noFolder) / "ps2x_gs_shaders.bin";
                m_shaders = GsShaderCache(shaders);
                const std::vector<uint8_t> compiled = m_shaders.load();
                m_device.init_pipeline_cache(compiled.data(), compiled.size());
                loadWays(shaders);
                // The renderer hands its work to the GPU every few thousand primitives, a dozen times per picture of a crowded
                // street, and each time takes the next of these, whose own work must be over. With few of them it waits for the GPU
                // several times per picture and the two take turns instead of working at once. What bounds the delay is
                // waitForOldPicture.
                const char *contexts = std::getenv("PS2X_GPU_CONTEXTS");
                m_device.init_frame_contexts(contexts != nullptr ? static_cast<unsigned>(std::clamp(std::atoi(contexts), 2, 64)) : 16u);

                ParallelGS::GSOptions options = {};
                options.super_sampling = superSamplingFor(superSampling);
                options.dynamic_super_sampling = true; // see setSamples
                // Games copy the finished picture before showing it (Bully does, for its effects). Without this the copy
                // reads one sample per pixel, and everything on the screen is back at the console's resolution.
                options.super_sampled_textures = superSampling >= 4u;
                if (!m_gs.init(&m_device, options))
                    return false;
                // With four samples the picture comes out at twice the resolution each way instead of averaged down; with
                // eight or sixteen at four times (2560x1792), eight filling every other point like a chessboard.
                m_highResolution = superSampling >= 4u;
                m_samples = superSampling;
                m_wantedSamples.store(superSampling, std::memory_order_relaxed);
                m_gs.set_signal_interface(this);
                const char *stats = std::getenv("PS2X_GFX_STATS");
                m_gpuStats = stats != nullptr && stats[0] == '2';
                ParallelGS::DebugMode mode = {};
                mode.timestamps = true; // a few dozen for each picture
                m_gs.set_debug_mode(mode);
                m_shaderKeeper = std::thread([this]() { keepShaders(); });
                return true;
            }

            ~ParallelGsRenderer() override
            {
                {
                    std::lock_guard<std::mutex> lock(m_queueMutex);
                    m_stopping = true;
                }
                m_queueReady.notify_all();
                m_queueProgress.notify_all();
                if (m_worker.joinable())
                    m_worker.join();
                {
                    std::lock_guard<std::mutex> lock(m_keeperMutex);
                    m_keeperStopping = true;
                }
                m_keeperWakes.notify_all();
                if (m_shaderKeeper.joinable())
                {
                    m_shaderKeeper.join();
                    saveShaders();
                    saveWays();
                }
            }

            void setAsync(bool async) override
            {
                if (async)
                {
                    {
                        std::lock_guard<std::mutex> lock(m_queueMutex);
                        if (!m_worker.joinable())
                        {
                            const char *stats = std::getenv("PS2X_GFX_STATS");
                            m_stats = stats && stats[0] != '\0' && stats[0] != '0';
                            m_stopping = false;
                            m_worker = std::thread([this]() { work(); });
                        }
                    }
                    m_async.store(true, std::memory_order_release);
                    return;
                }
                m_async.store(false, std::memory_order_release);
                waitIdle();
            }

            void setSamples(uint32_t samples) override { m_wantedSamples.store(samples, std::memory_order_relaxed); }

            void setNative(uint32_t width, uint32_t height, uint32_t samples) override
            {
                const uint64_t size = width == 0u ? 0u : std::min(width, 8192u) | std::min(height, 8192u) << 16u | static_cast<uint64_t>(std::clamp(std::bit_floor(samples), 1u, 8u)) << 32u;
                m_wantedNative.store(size, std::memory_order_relaxed);
            }

            bool drawsNatively() const override { return m_isNative.load(std::memory_order_relaxed); }

            void setSharpArt(bool sharp) override { m_sharpArt.store(sharp, std::memory_order_relaxed); }

            void setTexturePictures(TexturePictures pictures) override
            {
                const std::lock_guard<std::mutex> lock(m_picturesMutex);
                m_texturePictures = std::move(pictures);
                m_newTexturePictures.store(true, std::memory_order_relaxed);
            }

            double secondsWaitingForGpu() const override { return static_cast<double>(m_gpuWaitNs.load(std::memory_order_relaxed)) / 1.0e9; }
            double secondsOfGpu() const override { return m_gpuSeconds.load(std::memory_order_relaxed); }

            void waitIdle() override
            {
                std::unique_lock<std::mutex> lock(m_queueMutex);
                m_queueProgress.wait(lock, [this]() { return m_processed == m_enqueued; });
            }

            void bind(GSRegisters &privileged, const GSRegisters &display) override
            {
                waitIdle();
                std::lock_guard<std::mutex> lock(m_mutex);
                m_privileged = &privileged;
                m_display = &display;
            }

            void reset() override
            {
                waitIdle();
                std::lock_guard<std::mutex> lock(m_mutex);
                Util::register_thread_index(0u);
                if (m_native)
                {
                    m_native->flush();
                    m_native->reset();
                }
                m_gs.reset_context_state();
            }

            void gifTransfer(const uint8_t *data, uint32_t sizeBytes) override
            {
                recordPacket(data, sizeBytes);
                thread_local std::vector<uint8_t> t_patched;
                if (!ps2_host::farBlur.load(std::memory_order_relaxed))
                {
                    if (const RegisterList list = farBlurList(data, sizeBytes); list.count != 0u)
                    {
                        // Its registers stay, for what comes after them, but its vertices no longer draw: XYZ2 becomes XYZ3.
                        t_patched.assign(data, data + sizeBytes);
                        for (size_t i = 0u; i < list.count; ++i)
                        {
                            uint8_t &address = t_patched[list.at + i * 16u + 8u];
                            if (address == 0x05u)
                                address = 0x0Du;
                        }
                        data = t_patched.data();
                    }
                }
                const uint32_t size = sizeBytes & ~15u;
                if (m_async.load(std::memory_order_acquire))
                {
                    enqueue({Item::Kind::Packet}, data, size);
                    return;
                }
                std::lock_guard<std::mutex> lock(m_mutex);
                enterStream();
                processPacket(data, size);
            }

            void writeRegister(uint8_t address, uint64_t value) override
            {
                if (m_async.load(std::memory_order_acquire))
                {
                    Item item{Item::Kind::Register, address};
                    item.value = value;
                    enqueue(item, nullptr, 0u);
                    return;
                }
                std::lock_guard<std::mutex> lock(m_mutex);
                enterStream();
                processRegister(address, value);
            }

            void endPicture() override
            {
                if (m_async.load(std::memory_order_acquire))
                {
                    enqueue(Item{Item::Kind::Nothing}, nullptr, 0u);
                    return;
                }
                std::lock_guard<std::mutex> lock(m_mutex);
                enterStream();
            }

            void transferData(const uint8_t *data, uint32_t sizeBytes) override
            {
                if (m_async.load(std::memory_order_acquire))
                {
                    enqueue({Item::Kind::Image}, data, sizeBytes);
                    return;
                }
                std::lock_guard<std::mutex> lock(m_mutex);
                enterStream();
                processImage(data, sizeBytes);
            }

            uint32_t readTransfer(uint8_t *destination, uint32_t maxBytes) override
            {
                waitIdle();
                std::lock_guard<std::mutex> lock(m_mutex);
                enterStream();
                if (m_nativeSize != 0u)
                {
                    m_native->memory().download(destination, maxBytes);
                    return maxBytes;
                }
                const uint32_t quadwords = maxBytes / 16u;
                m_gs.read_transfer_fifo(destination, quadwords);
                if (maxBytes % 16u != 0u)
                {
                    alignas(16) uint8_t tail[16] = {};
                    m_gs.read_transfer_fifo(tail, 1u);
                    std::memcpy(destination + static_cast<size_t>(quadwords) * 16u, tail, maxBytes % 16u);
                }
                return maxBytes;
            }

            bool present(const GSPresentationRequest &live, bool upToDate, PresentationFrame &frame) override
            {
                // What this renderer was handed and has not drawn yet is behind `live` as well.
                upToDate = upToDate && idle();
                Capture *newest = nullptr;
                Vulkan::Fence fence;
                {
                    const std::unique_lock<std::mutex> lock = lockInTurn();
                    Util::register_thread_index(0u);
                    if (upToDate && live.vsyncTick > m_capturedTick)
                    {
                        capture({live.pmode, live.smode2, live.dispfb1, live.display1, live.dispfb2, live.display2,
                                 live.bgcolor, live.vsyncTick});
                    }
                    const std::lock_guard<std::mutex> captures(m_captureMutex);
                    if (!m_newest)
                        return false;
                    newest = upToDate ? m_newest : newestFinished();
                    newest->reading = true;
                    fence = newest->fence;
                }

                fence->wait();
                if (newest->shared)
                {
                    const std::unique_lock<std::mutex> lock = lockInTurn();
                    Util::register_thread_index(0u);
                    frame.pixels.clear();
                    frame.width = newest->width;
                    frame.height = newest->height;
                    frame.displayFbp = frame.sourceFbp = newest->displayFbp;
                    frame.usedPreferred = false;
                    const std::lock_guard<std::mutex> captures(m_captureMutex);
                    newest->reading = false;
                    m_complete = newest;
                    fence.reset();
                    return true;
                }

                std::unique_lock<std::mutex> lock = lockInTurn();
                Util::register_thread_index(0u);
                const size_t rowBytes = static_cast<size_t>(newest->width) * 4u;
                const size_t stride = static_cast<size_t>(std::max(newest->width, kRowPixels)) * 4u;
                const auto *mapped = static_cast<const uint8_t *>(
                    m_device.map_host_buffer(*newest->buffer, Vulkan::MEMORY_ACCESS_READ_BIT));
                // The copy goes on without the lock, so that the drawing does not wait for it: nobody touches a capture
                // that is being read. One pass, alpha included, over memory that is there from the last picture.
                lock.unlock();
                const size_t bytes = stride * newest->height;
                if (frame.pixels.size() != bytes || stride != rowBytes)
                    frame.pixels.assign(bytes, 0u);
                const __m128i opaque = _mm_set1_epi32(static_cast<int>(0xFF000000u));
                for (uint32_t y = 0u; y < newest->height; ++y)
                {
                    uint8_t *row = frame.pixels.data() + y * stride;
                    const uint8_t *from = mapped + y * rowBytes;
                    size_t offset = 0u;
                    for (; offset + 16u <= rowBytes; offset += 16u)
                        _mm_storeu_si128(reinterpret_cast<__m128i *>(row + offset),
                                         _mm_or_si128(_mm_loadu_si128(reinterpret_cast<const __m128i *>(from + offset)), opaque));
                    for (; offset < rowBytes; offset += 4u)
                    {
                        std::memcpy(row + offset, from + offset, 4u);
                        row[offset + 3u] = 0xFFu;
                    }
                }
                lock = lockInTurn();
                m_device.unmap_host_buffer(*newest->buffer, Vulkan::MEMORY_ACCESS_READ_BIT);
                frame.width = newest->width;
                frame.height = newest->height;
                frame.displayFbp = frame.sourceFbp = newest->displayFbp;
                frame.usedPreferred = false;
                {
                    const std::lock_guard<std::mutex> captures(m_captureMutex);
                    newest->reading = false;
                }
                // Drop this reference while still holding the lock: it may be the last one, which gives the fence back.
                fence.reset();
                return true;
            }

            bool setShared(bool shared) override
            {
                const std::unique_lock<std::mutex> lock = lockInTurn();
                m_share = shared && m_device.get_device_features().supports_external;
                return m_share == shared;
            }

            bool takeShared(SharedPicture &picture, int each) override
            {
                // The window asks many times for each picture, and a turn with the thread that draws can take longer than a refresh of the
                // monitor: this only looks at which captures the GPU has finished.
                const std::lock_guard<std::mutex> lock(m_captureMutex);
                std::array<Capture *, kCaptures> waiting{}; // from the oldest one
                int count = 0;
                for (Capture &candidate : m_captures)
                {
                    const bool newer = !candidate.drawing && candidate.shared && candidate.fence && (m_complete == nullptr || candidate.tick > m_complete->tick);
                    if (newer && candidate.fence.get() != m_waitedFor.load(std::memory_order_acquire) && candidate.fence->wait_timeout(0u))
                        waiting[static_cast<size_t>(count++)] = &candidate;
                }
                std::sort(waiting.begin(), waiting.begin() + count, [](const Capture *a, const Capture *b) { return a->tick < b->tick; });
                if (const int next = m_pacer.next(count, each); next >= 0)
                    m_complete = waiting[static_cast<size_t>(next)];
                if (m_complete == nullptr || !m_complete->shared || !m_complete->image)
                    return false;
                Capture &slot = *m_complete;
                slot.shown = true;
                picture.slot = static_cast<uint32_t>(&slot - m_captures.data());
                picture.memory = std::exchange(slot.handle, nullptr);
                picture.bytes = slot.image->get_allocation().get_size();
                picture.width = slot.width;
                picture.height = slot.height;
                picture.tick = slot.tick;
                picture.flips = slot.flips;
                picture.drawnAt = slot.drawnAt;
                std::memcpy(picture.device.data(), m_device.get_device_features().vk11_props.deviceUUID, picture.device.size());
                return true;
            }

            void releaseShared(uint32_t slot) override
            {
                const std::lock_guard<std::mutex> lock(m_captureMutex);
                if (slot < m_captures.size())
                    m_captures[slot].shown = false;
            }

            bool on_signal(uint64_t payload) override
            {
                if (m_privileged)
                {
                    writeSignalId(payload, 0u);
                    m_privileged->csr.fetch_or(0x1);
                }
                return false;
            }

            bool on_finish(uint64_t) override
            {
                if (m_privileged)
                    m_privileged->csr.fetch_or(0x2);
                return false;
            }

            bool on_label(uint64_t payload) override
            {
                if (m_privileged)
                    writeSignalId(payload, 32u);
                return false;
            }

        private:
            // True when the driver had something new.
            bool saveShaders()
            {
                const size_t size = m_device.get_pipeline_cache_size();
                if (size <= m_shaders.size())
                    return false;
                std::vector<uint8_t> compiled(size);
                return m_device.get_pipeline_cache_data(compiled.data(), size) && m_shaders.save(compiled);
            }

            // The ways of drawing natively that were ever needed (NativeGs::ways), next to those programs: a number in each line.
            void loadWays(const std::filesystem::path &shaders)
            {
                m_waysPath = shaders;
                m_waysPath += ".ways";
                std::ifstream file(m_waysPath);
                file >> std::hex;
                for (uint32_t way; file >> way;)
                    m_knownWays.insert(way);
            }

            // Those of the file and those of this run.
            std::vector<uint32_t> allWays(const NativeGs &native) const
            {
                std::set<uint32_t> all = m_knownWays;
                for (const uint32_t way : native.ways())
                    all.insert(way);
                return {all.begin(), all.end()};
            }

            void saveWays()
            {
                const NativeGs *const native = m_drawsNatively.load(std::memory_order_acquire);
                if (native == nullptr)
                    return;
                const std::vector<uint32_t> all = allWays(*native);
                if (all.size() == std::exchange(m_savedWays, all.size()) || all.size() == m_knownWays.size())
                    return;
                std::ofstream file(m_waysPath, std::ios::trunc);
                file << std::hex;
                for (const uint32_t way : all)
                    file << way << '\n';
            }

            void warmUp()
            {
                const auto start = std::chrono::steady_clock::now();
                const std::vector<uint32_t> ways = allWays(*m_native);
                m_native->warmUp(ways);
                std::fprintf(stderr, "[native] %zu ways of drawing ready in %.0f ms\n", ways.size(), std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
            }

            // The programs that the driver compiles as the game asks for them, kept for the next time.
            void keepShaders()
            {
                // The driver takes a tenth of a second to say how much it has compiled, and draws nothing meanwhile. It is asked when the
                // game stops putting pictures up, as while it loads, and at the end.
                std::unique_lock<std::mutex> lock(m_keeperMutex);
                uint64_t seen = ~0ull;
                bool asked = true;
                while (!m_keeperWakes.wait_for(lock, std::chrono::seconds(1), [this]() { return m_keeperStopping; }))
                {
                    const uint64_t flips = m_flips.load(std::memory_order_relaxed);
                    const bool still = std::exchange(seen, flips) == flips;
                    if (still && !asked)
                    {
                        lock.unlock();
                        saveShaders();
                        saveWays();
                        lock.lock();
                    }
                    asked = still;
                }
            }

            // The renderer for a thread other than its own. That one lets go of it and takes it again thousands of times per
            // picture, so fast that whoever sleeps waiting for it never finds it free: it has to know that somebody is.
            std::unique_lock<std::mutex> lockInTurn()
            {
                m_waitingForTurn.fetch_add(1u, std::memory_order_acq_rel);
                std::unique_lock<std::mutex> lock(m_mutex);
                m_waitingForTurn.fetch_sub(1u, std::memory_order_acq_rel);
                return lock;
            }

            // The newest picture that the GPU has finished. While it is behind, waiting for the newest of all would hold the window
            // back for a picture or two each time.
            Capture *newestFinished()
            {
                Capture *found = nullptr;
                for (Capture &candidate : m_captures)
                {
                    if (!candidate.drawing && candidate.fence && (found == nullptr || candidate.tick > found->tick) && candidate.fence->wait_timeout(0u))
                        found = &candidate;
                }
                return found != nullptr ? found : m_newest;
            }

            // The display state of a vblank that came after tick `seen`, if one has.
            bool newVblank(Display &frame, uint64_t seen) const
            {
                if (!m_display)
                    return false;
                const uint64_t tick = m_display->vsyncTick.load(std::memory_order_acquire);
                if (tick <= seen)
                    return false;
                frame = {m_display->pmode,  m_display->smode2, m_display->dispfb1, m_display->display1,
                         m_display->dispfb2, m_display->display2, m_display->bgcolor, tick};
                return true;
            }

            // Every entry from the graphics stream: a vblank reached there ends the frame drawn before it. With `frame`
            // the state of such a vblank, as it was when the entry was handed over.
            void streamEntry(const Display *frame)
            {
                Util::register_thread_index(0u);
                if (frame && frame->tick > m_capturedTick)
                    capture(*frame);
                // Each packet starts at a tag, as the CPU front end parses them.
                ParallelGS::GIFPath &path = m_gs.get_gif_path(0u);
                path.loop = path.tag.NLOOP;
            }

            // streamEntry for work done on the spot, with the display as it is now.
            void enterStream()
            {
                Display frame;
                streamEntry(newVblank(frame, m_capturedTick) ? &frame : nullptr);
            }

            // PS2X_GS_DUMP="prefix;vblank;vblank..." keeps in a file of its own, for each of those vblanks, the GS's memory and registers and
            // all that it is told in the four that follow, to draw it again as many times and ways as one wants.
            struct Dump
            {
                std::string prefix;
                std::vector<uint64_t> wanted;
                std::FILE *file = nullptr;
                uint32_t left = 0u;

                Dump()
                {
                    const char *text = std::getenv("PS2X_GS_DUMP");
                    std::stringstream parts(text != nullptr ? text : "");
                    std::getline(parts, prefix, ';');
                    for (std::string part; std::getline(parts, part, ';');)
                        wanted.push_back(std::strtoull(part.c_str(), nullptr, 10));
                }

                void put(uint32_t kind, const void *data, uint32_t bytes)
                {
                    if (file == nullptr)
                        return;
                    const uint32_t head[2] = {kind, bytes};
                    std::fwrite(head, 4u, 2u, file);
                    std::fwrite(data, 1u, bytes, file);
                }
            };

            void dumpVblank(const Display &display)
            {
                m_dump.put(3u, &display, sizeof(display));
                if (m_dump.file != nullptr && --m_dump.left == 0u)
                {
                    std::fclose(m_dump.file);
                    m_dump.file = nullptr;
                }
                if (m_dump.wanted.empty() || display.tick < m_dump.wanted.front() || m_dump.file != nullptr)
                    return;
                m_dump.file = std::fopen((m_dump.prefix + "_" + std::to_string(m_dump.wanted.front()) + ".gsd").c_str(), "wb");
                m_dump.wanted.erase(m_dump.wanted.begin());
                m_dump.left = 4u;
                const bool native = m_nativeSize != 0u;
                if (!native)
                    m_gs.flush();
                m_dump.put(4u, native ? m_native->memory().data() : m_gs.map_vram_read(0u, NativeMemory::kBytes), NativeMemory::kBytes);
                eachRegister([this, native](uint8_t address, uint64_t value)
                             {
                                 const uint64_t pair[2] = {address, native ? m_native->registerValue(address) : value};
                                 m_dump.put(1u, pair, sizeof(pair));
                             });
            }

            void processPacket(const uint8_t *data, uint32_t sizeBytes)
            {
                m_dump.put(0u, data, sizeBytes);
                if (m_nativeSize != 0u)
                    m_native->packet(data, sizeBytes);
                else
                    m_gs.gif_transfer(0u, data, sizeBytes);
            }

            void processRegister(uint8_t address, uint64_t value)
            {
                if (m_dump.file != nullptr)
                {
                    const uint64_t pair[2] = {address, value};
                    m_dump.put(1u, pair, sizeof(pair));
                }
                if (m_nativeSize != 0u)
                    m_native->writeRegister(address, value);
                else if (address < 128u)
                    m_gs.write_register(static_cast<ParallelGS::RegisterAddr>(address), value);
            }

            void processImage(const uint8_t *data, uint32_t sizeBytes)
            {
                m_dump.put(2u, data, sizeBytes);
                if (m_nativeSize != 0u)
                {
                    m_native->image(data, sizeBytes);
                    return;
                }
                // The GIF's IMAGE mode, whose tag counts at most 0x7FFF quadwords.
                const uint32_t quadwords = sizeBytes / 16u;
                for (uint32_t done = 0u; done < quadwords;)
                {
                    const uint32_t count = std::min(quadwords - done, 0x7FFFu);
                    sendImage(data + static_cast<size_t>(done) * 16u, count);
                    done += count;
                }
                if (sizeBytes % 16u != 0u)
                {
                    alignas(16) uint8_t tail[16] = {};
                    std::memcpy(tail, data + static_cast<size_t>(quadwords) * 16u, sizeBytes % 16u);
                    sendImage(tail, 1u);
                }
            }

            // Whether everything handed over so far has been drawn.
            bool idle()
            {
                std::lock_guard<std::mutex> lock(m_queueMutex);
                return m_processed == m_enqueued;
            }

            // Hands `item` to the worker, noting the vblank that came before it, and waits while the queue is full.
            void enqueue(Item item, const uint8_t *data, uint32_t bytes)
            {
                Display display;
                item.newFrame = newVblank(display, m_producedTick.load(std::memory_order_relaxed));
                if (item.newFrame)
                    m_producedTick.store(display.tick, std::memory_order_relaxed);
                std::unique_lock<std::mutex> lock(m_queueMutex);
                const auto hasRoom = [this, bytes, &item]()
                {
                    if (item.newFrame && m_queuedFrames >= kMaxQueuedFrames)
                        return false;
                    return m_queue.items.empty() || m_queue.bytes.size() + bytes <= kMaxQueuedBytes;
                };
                if (!hasRoom())
                {
                    const auto begin = std::chrono::steady_clock::now();
                    m_queueProgress.wait(lock, hasRoom);
                    if (m_stats)
                    {
                        m_producerWaitNs.fetch_add(
                            static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                      std::chrono::steady_clock::now() - begin)
                                                      .count()),
                            std::memory_order_relaxed);
                    }
                }
                item.offset = m_queue.bytes.size();
                item.size = bytes;
                if (bytes != 0u)
                    m_queue.bytes.insert(m_queue.bytes.end(), data, data + bytes);
                if (item.newFrame)
                {
                    m_queue.displays.push_back(display);
                    ++m_queuedFrames;
                }
                m_queue.items.push_back(item);
                m_waiting.store(m_queue.items.size(), std::memory_order_relaxed);
                ++m_enqueued;
                const bool asleep = m_workerAsleep;
                lock.unlock();
                if (asleep)
                    m_queueReady.notify_one();
            }

            // Waits for something to do and takes all there is. False when the renderer is going away.
            bool takeBatch(Batch &batch)
            {
                // While a frame is being built packets come every few microseconds. Watching for a moment before going to sleep
                // saves a trip through the system for each of them.
                using Clock = std::chrono::steady_clock;
                constexpr size_t kWorthTaking = 16u;
                const auto giveUp = Clock::now() + std::chrono::microseconds(100);
                while (m_waiting.load(std::memory_order_relaxed) < kWorthTaking && Clock::now() < giveUp)
                {
                    for (int i = 0; i < 32; ++i)
                        _mm_pause();
                }
                std::unique_lock<std::mutex> lock(m_queueMutex);
                m_workerAsleep = true;
                m_queueReady.wait(lock, [this]() { return m_stopping || !m_queue.items.empty(); });
                m_workerAsleep = false;
                if (m_queue.items.empty())
                    return false;
                std::swap(batch, m_queue);
                m_waiting.store(0u, std::memory_order_relaxed);
                return true;
            }

            // The worker thread: what was handed over, in the order it was handed over.
            void work()
            {
                ps2_host::goFirst();
                using Clock = std::chrono::steady_clock;
                auto windowStart = Clock::now();
                uint64_t busyNs = 0u, gpuWaitedNs = 0u;
                uint64_t items = 0u;
                uint64_t bytes = 0u;
                Batch batch;
                while (takeBatch(batch))
                {
                    m_queueProgress.notify_all(); // there is room again
                    const auto begin = m_stats ? Clock::now() : Clock::time_point{};
                    size_t displaysSeen = 0u;
                    for (const Item &item : batch.items)
                    {
                        const uint8_t *const data = batch.bytes.data() + item.offset;
                        while (m_waitingForTurn.load(std::memory_order_acquire) != 0u)
                            std::this_thread::yield();
                        {
                            std::lock_guard<std::mutex> lock(m_mutex);
                            streamEntry(item.newFrame ? &batch.displays[displaysSeen++] : nullptr);
                            switch (item.kind)
                            {
                            case Item::Kind::Packet:
                                if (item.size != 0u)
                                    processPacket(data, item.size);
                                break;
                            case Item::Kind::Register:
                                processRegister(item.address, item.value);
                                break;
                            case Item::Kind::Image:
                                processImage(data, item.size);
                                break;
                            case Item::Kind::Nothing:
                                break;
                            }
                        }
                        if (item.newFrame)
                        {
                            waitForOldPicture();
                            {
                                std::lock_guard<std::mutex> lock(m_queueMutex);
                                --m_queuedFrames;
                            }
                            m_queueProgress.notify_all();
                        }
                    }
                    if (m_stats)
                    {
                        const auto end = Clock::now();
                        busyNs += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(end - begin).count());
                        items += batch.items.size();
                        bytes += batch.bytes.size();
                        const double seconds = std::chrono::duration<double>(end - windowStart).count();
                        if (seconds >= 5.0)
                        {
                            const double waitedMs = static_cast<double>(m_producerWaitNs.exchange(0u)) / 1.0e6;
                            const uint64_t gpuWaitNs = m_gpuWaitNs.load(std::memory_order_relaxed);
                            std::fprintf(stderr,
                                         "[gpusubmit] items/s=%.0f MB/s=%.1f busy=%.0f%% producer-wait ms/s=%.0f gpu-wait ms/s=%.0f pictures/s=%.1f without-room/s=%.1f\n",
                                         static_cast<double>(items) / seconds,
                                         static_cast<double>(bytes) / (1024.0 * 1024.0) / seconds,
                                         100.0 * static_cast<double>(busyNs) / 1.0e9 / seconds, waitedMs / seconds,
                                         static_cast<double>(gpuWaitNs - gpuWaitedNs) / 1.0e6 / seconds,
                                         m_kept.exchange(0u) / seconds, m_noRoom.exchange(0u) / seconds);
                            gpuWaitedNs = gpuWaitNs;
                            if (m_gpuStats)
                                printGpuStats(seconds);
                            windowStart = end;
                            busyNs = items = bytes = 0u;
                        }
                    }
                    {
                        std::lock_guard<std::mutex> lock(m_queueMutex);
                        m_processed += batch.items.size();
                    }
                    m_queueProgress.notify_all();
                    batch.clear();
                }
            }

            // The GPU may be behind by as many pictures as m_behind holds. Letting it fall further back would not give more of them,
            // only more delay between the hand and the screen.
            void waitForOldPicture()
            {
                Vulkan::Fence old;
                {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    if (!m_newest || m_newest->fence == m_behind[m_behindNext])
                        return;
                    m_behindNext = (m_behindNext + 1u) % m_behind.size();
                    old = std::exchange(m_behind[m_behindNext], m_newest->fence);
                }
                if (!old)
                    return;
                const auto begin = std::chrono::steady_clock::now();
                m_waitedFor.store(old.get(), std::memory_order_release); // looking at a fence that somebody waits for is waiting for it too
                old->wait();
                m_waitedFor.store(nullptr, std::memory_order_release);
                m_gpuWaitNs.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - begin).count()),
                                      std::memory_order_relaxed);
                std::lock_guard<std::mutex> lock(m_mutex); // it may be the last reference, which gives the fence back
                old.reset();
            }

            // PS2X_GFX_STATS=2: what the GPU did, by kind of work.
            void printGpuStats(double seconds)
            {
                if (m_nativeSize != 0u)
                {
                    const NativeGs::Counters now = m_native->counters(), before = std::exchange(m_nativeCounted, now);
                    const double worked = m_gpuSeconds.load(std::memory_order_relaxed), spent = worked - std::exchange(m_nativeWorked, worked);
                    std::fprintf(stderr, "[native] each second: pictures %.0f, triangles %.0f, draws %.0f, passes %.0f, new textures %.0f, read back %.0f; card %.0f ms. Odd: %s\n",
                                 (now.pictures - before.pictures) / seconds, (now.triangles - before.triangles) / seconds, (now.draws - before.draws) / seconds, (now.passes - before.passes) / seconds,
                                 (now.texturesMade - before.texturesMade) / seconds, (now.broughtBack - before.broughtBack) / seconds, spent * 1000.0 / seconds, m_native->oddities().c_str());
                    return;
                }
                static constexpr std::array<const char *, static_cast<size_t>(ParallelGS::TimestampType::Count)> kNames = {
                    "uploads", "vram-copies", "palettes", "textures", "setup", "binning", "shading", "readbacks", "vsync"};
                const ParallelGS::FlushStats done = m_gs.consume_flush_stats();
                std::string times;
                for (size_t i = 0u; i < kNames.size(); ++i)
                {
                    const double total = m_gs.get_accumulated_timestamps(static_cast<ParallelGS::TimestampType>(i));
                    char text[48];
                    std::snprintf(text, sizeof(text), " %s %.0f", kNames[i], (total - m_gpuTime[i]) * 1000.0 / seconds);
                    times += text;
                    m_gpuTime[i] = total;
                }
                std::fprintf(stderr, "[gpu] each second: passes %.0f, primitives %.0f, palettes %.0f, copies %.0f; ms:%s\n",
                             done.num_render_passes / seconds, done.num_primitives / seconds, done.num_palette_updates / seconds,
                             done.num_copies / seconds, times.c_str());
            }

            void sendImage(const uint8_t *data, uint32_t quadwords)
            {
                alignas(16) const uint64_t tag[2] = {quadwords | (1ull << 15u) | (2ull << 58u), 0u};
                m_gs.gif_transfer(0u, tag, sizeof(tag));
                m_gs.gif_transfer(0u, data, static_cast<size_t>(quadwords) * 16u);
            }

            void writeSignalId(uint64_t payload, uint32_t shift)
            {
                const uint32_t id = static_cast<uint32_t>(payload);
                const uint32_t mask = static_cast<uint32_t>(payload >> 32u);
                uint32_t half = static_cast<uint32_t>(m_privileged->siglblid >> shift);
                half = (half & ~mask) | (id & mask);
                m_privileged->siglblid = (m_privileged->siglblid & ~(0xFFFFFFFFull << shift)) |
                                         (static_cast<uint64_t>(half) << shift);
            }

            // Copies `picture` to the image of `slot`, which others can open.
            bool captureShared(Capture &slot, const Vulkan::Image &picture, const VkOffset2D &from)
            {
                if (!slot.image || slot.image->get_width() != slot.width || slot.image->get_height() != slot.height)
                {
                    Vulkan::ImageCreateInfo info = Vulkan::ImageCreateInfo::immutable_2d_image(slot.width, slot.height, VK_FORMAT_R8G8B8A8_UNORM);
                    info.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
                    info.initial_layout = VK_IMAGE_LAYOUT_UNDEFINED;
                    info.misc = Vulkan::IMAGE_MISC_EXTERNAL_MEMORY_BIT;
#ifdef _WIN32
                    info.external.memory_handle_type = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
#endif
                    slot.image = m_device.create_image(info);
#ifdef _WIN32
                    slot.handle = slot.image ? slot.image->export_handle().handle : nullptr;
#endif
                    if (slot.handle == nullptr)
                    {
                        slot.image.reset();
                        m_share = false;
                        return false;
                    }
                }
                auto cmd = m_device.request_command_buffer();
                cmd->image_barrier(picture, VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                   VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, 0, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
                cmd->image_barrier(*slot.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                   VK_PIPELINE_STAGE_2_NONE, 0, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
                constexpr VkImageSubresourceLayers kWhole = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u};
                cmd->copy_image(*slot.image, picture, {}, {from.x, from.y, 0}, {slot.width, slot.height, 1u}, kWhole, kWhole);
                cmd->release_image_barrier(*slot.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                                           VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
                cmd->image_barrier(picture, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL,
                                   VK_PIPELINE_STAGE_2_COPY_BIT, 0, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
                slot.fence.reset();
                m_device.submit(cmd, &slot.fence);
                return true;
            }

            void capture(const Display &display)
            {
                m_capturedTick = display.tick;
                const uint32_t pages = static_cast<uint32_t>(display.dispfb1 & 0x1FFu) | (static_cast<uint32_t>(display.dispfb2 & 0x1FFu) << 16u);
                if (std::exchange(m_shownPages, pages) != pages)
                    m_flips.fetch_add(1u, std::memory_order_relaxed);
                if (const uint64_t size = m_wantedNative.load(std::memory_order_relaxed); size != m_nativeSize)
                    changeWay(size);
                if (!m_dump.prefix.empty())
                    dumpVblank(display);
                if (m_nativeSize != 0u)
                {
                    captureNative(display);
                    return;
                }
                if (const uint32_t samples = m_wantedSamples.load(std::memory_order_relaxed); samples != m_samples)
                {
                    m_gs.flush();
                    m_gs.set_super_sampling_rate(superSamplingFor(samples), true, samples >= 4u);
                    m_highResolution = samples >= 4u;
                    m_samples = samples;
                }

                uint64_t smode1 = m_privileged ? m_privileged->smode1 : 0u;
                if (smode1 == 0u)
                {
                    // Nothing set the video mode registers: analog NTSC, or PAL for a picture too tall for it.
                    const uint64_t shown = (display.pmode & 1u) ? display.display1 : display.display2;
                    const bool pal = ((shown >> 44u) & 0x7FFu) + 1u > 480u;
                    smode1 = (32ull << 3u) | ((pal ? 3ull : 2ull) << 13u);
                }
                // A circuit with nothing set up shows nothing.
                uint64_t pmode = display.pmode;
                if (!isSetUp(display.display1, display.dispfb1))
                    pmode &= ~1ull;
                if (!isSetUp(display.display2, display.dispfb2))
                    pmode &= ~2ull;
                auto &registers = m_gs.get_priv_register_state();
                registers.qwords_lo[kPmode] = pmode;
                registers.qwords_lo[kSmode1] = smode1;
                registers.qwords_lo[kSmode2] = display.smode2;
                registers.qwords_lo[kDispfb1] = display.dispfb1;
                registers.qwords_lo[kDisplay1] = usableDisplay(display.display1);
                registers.qwords_lo[kDispfb2] = display.dispfb2;
                registers.qwords_lo[kDisplay2] = usableDisplay(display.display2);
                registers.qwords_lo[kBgcolor] = display.bgcolor;

                m_gs.flush();
                ParallelGS::VSyncInfo info = {};
                info.phase = static_cast<uint32_t>(display.tick & 1u);
                info.dst_layout = VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL;
                info.dst_stage = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
                info.dst_access = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
                info.force_progressive = true;
                info.anti_blur = true;
                info.adapt_to_internal_horizontal_resolution = true;
                info.high_resolution_scanout = m_highResolution;
                const ParallelGS::ScanoutResult scanout = m_gs.vsync(info);
                double worked = 0.0;
                for (int i = 0; i < static_cast<int>(ParallelGS::TimestampType::Count); ++i)
                    worked += m_gs.get_accumulated_timestamps(static_cast<ParallelGS::TimestampType>(i));
                m_gpuSeconds.store(worked, std::memory_order_relaxed);
                if (scanout.image)
                    keep(display, *scanout.image, {{0, 0}, {scanout.image->get_width(), scanout.image->get_height()}});
            }

            // From one way of drawing to the other, between two pictures: the GS's memory and registers go along. What was in the pictures
            // does not, but games draw them whole each time.
            void changeWay(uint64_t size)
            {
                const bool was = m_nativeSize != 0u;
                if (size == 0u)
                {
                    m_native->flush();
                    void *const memory = m_gs.map_vram_write(0u, NativeMemory::kBytes);
                    std::memcpy(memory, m_native->memory().data(), NativeMemory::kBytes);
                    m_gs.end_vram_write(0u, NativeMemory::kBytes);
                    eachRegister([this](uint8_t address, uint64_t) { m_gs.write_register(static_cast<ParallelGS::RegisterAddr>(address), m_native->registerValue(address)); });
                    m_nativeSize = 0u;
                    m_isNative.store(false, std::memory_order_relaxed);
                    std::fprintf(stderr, "[gs] drawing as the GS does\n");
                    return;
                }
                const uint32_t width = static_cast<uint32_t>(size) & 0xFFFFu, height = static_cast<uint32_t>(size >> 16u) & 0xFFFFu, samples = static_cast<uint32_t>(size >> 32u);
                if (!m_native)
                {
                    m_native = std::make_unique<NativeGs>();
                    if (m_factory.has)
                        m_native->assumeDualSource();
                    if (!m_native->init(m_device, width, height, samples, this))
                    {
                        std::fprintf(stderr, "[gs] this card cannot draw natively\n");
                        m_native.reset();
                        m_wantedNative.store(0u, std::memory_order_relaxed);
                        return;
                    }
                    m_drawsNatively.store(m_native.get(), std::memory_order_release);
                }
                else
                    m_native->setSize(width, height, samples);
                warmUp();
                if (!was)
                {
                    m_gs.flush();
                    std::memcpy(m_native->memory().data(), m_gs.map_vram_read(0u, NativeMemory::kBytes), NativeMemory::kBytes);
                    m_native->memory().touchAll();
                    eachRegister([this](uint8_t address, uint64_t value) { m_native->writeRegister(address, value); });
                }
                m_nativeSize = size;
                m_isNative.store(true, std::memory_order_relaxed);
                std::fprintf(stderr, "[gs] drawing natively at %ux%u, %u samples\n", width, height, samples);
            }

            template <typename Each>
            void eachRegister(const Each &each)
            {
                const ParallelGS::RegisterState state = m_gs.get_register_state();
                each(0x1Au, state.prmodecont.bits);
                each(0x00u, state.prim.bits);
                each(0x1Cu, state.texclut.bits);
                each(0x22u, state.scanmsk.bits);
                each(0x3Bu, state.texa.bits);
                each(0x3Du, state.fogcol.bits);
                each(0x44u, state.dimx.bits);
                each(0x45u, state.dthe.bits);
                each(0x46u, state.colclamp.bits);
                each(0x49u, state.pabe.bits);
                each(0x50u, state.bitbltbuf.bits);
                each(0x51u, state.trxpos.bits);
                each(0x52u, state.trxreg.bits);
                for (uint8_t i = 0u; i < 2u; ++i)
                {
                    const ParallelGS::ContextState &context = state.ctx[i];
                    each(0x06u + i, context.tex0.bits);
                    each(0x08u + i, context.clamp.bits);
                    each(0x14u + i, context.tex1.bits);
                    each(0x18u + i, context.xyoffset.bits);
                    each(0x34u + i, context.miptbl_1_3.bits);
                    each(0x36u + i, context.miptbl_4_6.bits);
                    each(0x40u + i, context.scissor.bits);
                    each(0x42u + i, context.alpha.bits);
                    each(0x47u + i, context.test.bits);
                    each(0x4Au + i, context.fba.bits);
                    each(0x4Cu + i, context.frame.bits);
                    each(0x4Eu + i, context.zbuf.bits);
                }
            }

            void captureNative(const Display &display)
            {
                const bool first = (display.pmode & 1u) != 0u && isSetUp(display.display1, display.dispfb1);
                const bool second = (display.pmode & 2u) != 0u && isSetUp(display.display2, display.dispfb2);
                const uint64_t shown = first || !second ? display.dispfb1 : display.dispfb2, size = usableDisplay(first || !second ? display.display1 : display.display2);
                const uint32_t across = static_cast<uint32_t>(shown >> 9u) & 0x3Fu;
                const Vulkan::ImageHandle picture = m_native->picture(static_cast<uint32_t>(shown) & 0x1FFu, across, static_cast<uint32_t>(shown >> 15u) & 0x1Fu);
                m_native->submit(nullptr);
                if (m_newTexturePictures.load(std::memory_order_relaxed))
                {
                    const std::lock_guard<std::mutex> lock(m_picturesMutex);
                    m_newTexturePictures.store(false, std::memory_order_relaxed);
                    m_native->setTexturePictures(m_texturePictures);
                }
                m_native->setSharp(m_sharpArt.load(std::memory_order_relaxed));
                m_gpuSeconds.store(m_native->secondsOfGpu(), std::memory_order_relaxed);
                if (picture && (first || second))
                {
                    // What part of it goes to the screen. Films have half of the lines, and the console shows them all in each of its two fields.
                    const uint32_t columns = (static_cast<uint32_t>(size >> 32u & 0xFFFu) + 1u) / (static_cast<uint32_t>(size >> 23u & 0xFu) + 1u);
                    const uint32_t lines = (static_cast<uint32_t>(size >> 44u & 0x7FFu) + 1u) / (static_cast<uint32_t>(size >> 27u & 3u) + 1u) / ((display.smode2 & 3u) == 3u ? 2u : 1u);
                    const float wide = static_cast<float>(picture->get_width()) / static_cast<float>(across * 64u), tall = static_cast<float>(picture->get_height()) / NativeGs::kLines;
                    const auto part = [](uint32_t from, uint32_t count, float scale, uint32_t all) -> std::pair<uint32_t, uint32_t>
                    {
                        const uint32_t start = std::min(static_cast<uint32_t>(static_cast<float>(from) * scale + 0.5f), all - 1u);
                        return {start, std::clamp(static_cast<uint32_t>(static_cast<float>(count) * scale + 0.5f), 1u, all - start)};
                    };
                    const auto [left, width] = part(static_cast<uint32_t>(shown >> 32u) & 0x7FFu, columns, wide, picture->get_width());
                    const auto [top, height] = part(static_cast<uint32_t>(shown >> 43u) & 0x7FFu, lines, tall, picture->get_height());
                    keep(display, *picture, {{static_cast<int32_t>(left), static_cast<int32_t>(top)}, {width, height}});
                }
                m_device.next_frame_context();
            }

            void signal(uint8_t address, uint64_t value) override
            {
                if (address == 0x60u)
                    on_signal(value);
                else if (address == 0x61u)
                    on_finish(value);
                else
                    on_label(value);
            }

            // Puts a finished picture where the window can take it.
            void keep(const Display &display, const Vulkan::Image &picture, const VkRect2D &part)
            {
                Capture *slot = nullptr; // the oldest: the others may still be on their way, or in line for the window
                {
                    const std::lock_guard<std::mutex> lock(m_captureMutex);
                    for (Capture &candidate : m_captures)
                    {
                        const bool free = &candidate != m_newest && &candidate != m_complete && !candidate.reading && !candidate.shown;
                        if (free && (slot == nullptr || candidate.tick < slot->tick))
                            slot = &candidate;
                    }
                    ++m_kept;
                    if (!slot || (m_complete != nullptr && slot->shared && slot->tick > m_complete->tick))
                        ++m_noRoom;
                    if (!slot)
                        return;
                    slot->drawing = true;
                }
                const auto finished = [this, slot]()
                {
                    const std::lock_guard<std::mutex> lock(m_captureMutex);
                    slot->drawing = false;
                    m_newest = slot;
                };
                // Only when the GPU falls this far behind: a copy still writing the slot must finish first.
                if (slot->fence)
                    slot->fence->wait();
                slot->tick = display.tick;
                slot->flips = m_flips.load(std::memory_order_relaxed);
                slot->width = part.extent.width;
                slot->height = part.extent.height;
                const bool second = (display.pmode & 1u) == 0u;
                slot->displayFbp = static_cast<uint32_t>((second ? display.dispfb2 : display.dispfb1) & 0x1FFu);
                slot->drawnAt = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
                slot->shared = m_share && captureShared(*slot, picture, part.offset);
                if (slot->shared)
                {
                    finished();
                    return;
                }
                const VkDeviceSize bytes = static_cast<VkDeviceSize>(slot->width) * slot->height * 4u;
                if (!slot->buffer || slot->buffer->get_create_info().size < bytes)
                {
                    Vulkan::BufferCreateInfo buffer = {};
                    buffer.size = bytes;
                    buffer.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
                    buffer.domain = Vulkan::BufferDomain::CachedHost;
                    slot->buffer = m_device.create_buffer(buffer);
                }

                auto cmd = m_device.request_command_buffer();
                cmd->image_barrier(picture, VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL,
                                   VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, 0,
                                   VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
                cmd->copy_image_to_buffer(*slot->buffer, picture, 0u, {part.offset.x, part.offset.y, 0}, {slot->width, slot->height, 1u}, 0u, 0u,
                                          {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u});
                // The renderer keeps some of these images to deinterlace with, in the layout it left them.
                cmd->image_barrier(picture, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                   VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_COPY_BIT, 0,
                                   VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
                cmd->barrier(VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_HOST_BIT,
                             VK_ACCESS_2_HOST_READ_BIT);
                slot->fence.reset();
                m_device.submit(cmd, &slot->fence);
                finished();
            }

            GsShaderCache m_shaders;
            std::thread m_shaderKeeper;
            std::mutex m_keeperMutex;
            std::condition_variable m_keeperWakes;
            bool m_keeperStopping = false;

            // Declared so the GS goes first and the device before its context.
            WithDualSource m_factory;
            Vulkan::Context m_context;
            Vulkan::Device m_device;
            static constexpr size_t kCaptures = 8u; // being drawn, in line, shown, and those that the window has not let go of
            std::array<Capture, kCaptures> m_captures;
            ps2_host::PicturePacer m_pacer; // under m_captureMutex
            std::mutex m_picturesMutex;
            TexturePictures m_texturePictures;
            std::atomic<bool> m_newTexturePictures{false};
            std::atomic<bool> m_sharpArt{false};
            std::atomic<uint32_t> m_kept{0u}, m_noRoom{0u}; // pictures, and those that took the place of one that nobody had seen, or had none
            ParallelGS::GSInterface m_gs;
            std::unique_ptr<NativeGs> m_native;      // the other way of drawing
            std::atomic<const NativeGs *> m_drawsNatively{nullptr}; // the same for whoever keeps what it learns
            std::filesystem::path m_waysPath;
            std::set<uint32_t> m_knownWays; // from the file
            size_t m_savedWays = 0u;
            uint64_t m_nativeSize = 0u;              // width, height and samples when that is the way; see setNative
            std::atomic<bool> m_isNative{false};     // the same for the other threads
            std::atomic<uint64_t> m_wantedNative{0u};
            NativeGs::Counters m_nativeCounted;
            Dump m_dump;
            double m_nativeWorked = 0.0;

            std::mutex m_mutex;
            std::atomic<uint32_t> m_waitingForTurn{0u}; // see lockInTurn
            std::mutex m_captureMutex; // for who has each capture; never held for long, and taken after m_mutex when both are needed
            std::atomic<const Vulkan::FenceHolder *> m_waitedFor{nullptr}; // see waitForOldPicture
            std::atomic<bool> m_async{false};
            bool m_stats = false; // PS2X_GFX_STATS: report what the worker does every few seconds
            bool m_gpuStats = false;
            std::array<double, static_cast<size_t>(ParallelGS::TimestampType::Count)> m_gpuTime{};
            std::atomic<uint64_t> m_producerWaitNs{0u};
            std::atomic<uint64_t> m_gpuWaitNs{0u}; // see secondsWaitingForGpu
            std::atomic<double> m_gpuSeconds{0.0}; // and secondsOfGpu
            uint32_t m_shownPages = ~0u; // of the last capture
            std::atomic<uint64_t> m_flips{0u};
            std::atomic<uint64_t> m_producedTick{0u}; // the newest vblank an item was handed over with
            std::mutex m_queueMutex;
            std::condition_variable m_queueReady;
            std::condition_variable m_queueProgress;
            Batch m_queue;
            std::atomic<size_t> m_waiting{0u}; // the items in m_queue, to look at without the lock
            bool m_workerAsleep = false;
            uint32_t m_queuedFrames = 0u; // items with a vblank that the worker has not reached
            uint64_t m_enqueued = 0u;
            uint64_t m_processed = 0u;
            bool m_stopping = false;
            std::thread m_worker;
            bool m_highResolution = false;
            uint32_t m_samples = 1u; // per pixel, and those asked for from another thread
            std::atomic<uint32_t> m_wantedSamples{1u};
            GSRegisters *m_privileged = nullptr;
            const GSRegisters *m_display = nullptr;
            uint64_t m_capturedTick = 0u;
            std::array<Vulkan::Fence, 2> m_behind; // of the last pictures handed to the GPU, see waitForOldPicture
            size_t m_behindNext = 0u;
            Capture *m_newest = nullptr;
            Capture *m_complete = nullptr; // the last one that present waited for
            bool m_share = false;          // see setShared
        };
    }

    std::unique_ptr<GpuRenderer> CreateParallelGsRenderer(uint32_t superSampling)
    {
        auto renderer = std::make_unique<ParallelGsRenderer>();
        if (!renderer->init(superSampling))
            return nullptr;
        return renderer;
    }
}
