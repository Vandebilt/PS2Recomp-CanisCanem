#pragma once

#include "gs_native_memory.h"
#include "gs_native_shaders.h"
#include "gs_sharp_art.h"
#include "runtime/gs/gs_gpu_renderer.h"

#include "command_buffer.hpp"
#include "device.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace ps2gs
{
    // Draws what a game sends to the GS with the circuits that a graphics card has for triangles, at the size of the window, where
    // paraLLEl-GS works out what the GS would have done with each point of the picture. It is several times faster and it knows less:
    // the pictures live in the card and not in the GS's memory, so each trick that a game plays with the bytes of a picture has to be
    // known here. The ones that are not are said once, with PS2X_GFX_STATS.
    class NativeGs
    {
    public:
        // What the GS's own registers would tell the rest of the console.
        struct Listener
        {
            virtual ~Listener() = default;
            virtual void signal(uint8_t address, uint64_t value) = 0; // SIGNAL, FINISH and LABEL
        };

        struct Counters
        {
            uint64_t pictures = 0u, draws = 0u, passes = 0u, resolves = 0u, triangles = 0u, texturesMade = 0u, lookups = 0u, broughtBack = 0u;
        };

        ~NativeGs()
        {
            if (m_commands)
                m_device->submit(m_commands);
        }

        bool init(Vulkan::Device &device, uint32_t width, uint32_t height, uint32_t samples, Listener *listener = nullptr)
        {
            if (!device.get_device_features().enabled_features.dualSrcBlend && !m_assumeDualSource)
                return false;
            m_device = &device;
            m_listener = listener;
            Vulkan::ResourceLayout vertex = {}, fragment = {};
            vertex.input_mask = vertex.output_mask = fragment.input_mask = 0xFu;
            vertex.push_constant_size = fragment.push_constant_size = sizeof(Push);
            fragment.output_mask = 1u;
            fragment.spec_constant_mask = 3u;
            fragment.sets[0].sampled_image_mask = fragment.sets[0].fp_mask = 1u;
            fragment.sets[0].meta[0].array_size = 1u;
            m_program = device.request_program(shaders::kNativeVertex, sizeof(shaders::kNativeVertex), shaders::kNativeFragment, sizeof(shaders::kNativeFragment), &vertex, &fragment);
            m_sampleProgram = device.request_program(shaders::kNativeVertex, sizeof(shaders::kNativeVertex), shaders::kNativeSampleFragment, sizeof(shaders::kNativeSampleFragment), &vertex, &fragment);
            fragment.sets[0].sampled_image_mask = fragment.sets[0].fp_mask = 3u;
            fragment.sets[0].meta[1].array_size = 1u;
            m_paletteProgram = device.request_program(shaders::kNativeVertex, sizeof(shaders::kNativeVertex), shaders::kNativePaletteFragment, sizeof(shaders::kNativePaletteFragment), &vertex, &fragment);
            for (uint32_t i = 0u; i < m_samplers.size(); ++i)
            {
                Vulkan::SamplerCreateInfo info = {};
                info.mag_filter = info.min_filter = (i & 4u) != 0u ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
                info.mipmap_mode = (i & 4u) != 0u ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
                info.address_mode_u = (i & 1u) != 0u ? VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE : VK_SAMPLER_ADDRESS_MODE_REPEAT;
                info.address_mode_v = (i & 2u) != 0u ? VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE : VK_SAMPLER_ADDRESS_MODE_REPEAT;
                info.address_mode_w = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
                info.anisotropy_enable = (i & 4u) != 0u ? VK_TRUE : VK_FALSE;
                info.max_anisotropy = 16.0f;
                info.max_lod = (i & 4u) != 0u ? VK_LOD_CLAMP_NONE : 0.0f;
                m_samplers[i] = device.create_sampler(info);
            }
            const uint32_t white = 0xFFFFFFFFu;
            const Vulkan::ImageInitialData initial = {&white, 0u, 0u};
            m_white = device.create_image(Vulkan::ImageCreateInfo::immutable_2d_image(1u, 1u, VK_FORMAT_R8G8B8A8_UNORM), &initial);
            m_reg[kPrmodecont] = 1u;
            setSize(width, height, samples);
            return m_program != nullptr && m_sampleProgram != nullptr && m_paletteProgram != nullptr && m_white;
        }

        void assumeDualSource() { m_assumeDualSource = true; }

        // As the console leaves it when it is turned on; what is in the memory stays.
        void reset()
        {
            encode();
            m_reg.fill(0u);
            m_reg[kPrmodecont] = 1u;
            m_queued = 0u;
            m_dirty = true;
        }

        // The pictures there are get lost: to be called between two of them.
        void setSize(uint32_t width, uint32_t height, uint32_t samples)
        {
            encode();
            m_target = nullptr;
            m_depth = nullptr;
            m_targets.clear();
            m_depths.clear();
            m_lifted = {};
            m_width = width;
            m_height = height;
            m_samples = samples;
            m_dirty = true;
        }

        NativeMemory &memory() { return m_memory; }
        const Counters &counters() const { return m_counters; }

        // The driver compiles a program for each way of drawing (how it blends, what it writes, its tests) when it is first used: up to a
        // tenth of a second with the game waiting, and seconds while the disc is busy. These are the ones used so far, and how to have
        // those of other times ready before the game draws.
        std::vector<uint32_t> ways() const
        {
            const std::lock_guard<std::mutex> lock(m_waysMutex);
            return {m_ways.begin(), m_ways.end()};
        }

        void warmUp(const std::vector<uint32_t> &ways)
        {
            encode();
            std::set<uint32_t> these[2]; // without depth and with it; whatever the number of samples was then, for the one there is now
            for (const uint32_t way : ways)
            {
                if (way >= kWays)
                    continue;
                std::set<uint32_t> &of = these[(way & kWithDepth) != 0u ? 1u : 0u];
                const uint32_t now = (way & (kEachSample - 1u | kTextured | kTested | kWithDepth | kThroughPalette)) | static_cast<uint32_t>(std::countr_zero(m_samples)) << kSamplesShift;
                of.insert(now);
                if (m_samples != 1u && (way & kTextured) != 0u && (way & kTested) != 0u && (way & kThroughPalette) == 0u)
                    of.insert(now | kEachSample);
            }
            if (these[0].empty() && these[1].empty())
                return;
            Vulkan::CommandBuffer &list = commands();
            makeRoom(sizeof(Vertex));
            const Room &room = m_rooms[m_room];
            for (const std::set<uint32_t> &some : these)
            {
                if (some.empty())
                    continue;
                constexpr uint32_t kSide = 16u;
                Vulkan::ImageCreateInfo info = Vulkan::ImageCreateInfo::render_target(kSide, kSide, formatOf(m_samples));
                info.samples = static_cast<VkSampleCountFlagBits>(m_samples);
                info.initial_layout = VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL;
                const Vulkan::ImageHandle colour = m_device->create_image(info);
                Vulkan::ImageHandle depth;
                if (&some == &these[1])
                {
                    info = Vulkan::ImageCreateInfo::render_target(kSide, kSide, VK_FORMAT_D32_SFLOAT);
                    info.samples = static_cast<VkSampleCountFlagBits>(m_samples);
                    depth = m_device->create_image(info);
                }
                beginPass(list, *colour, true, depth ? depth.get() : nullptr, bool(depth), m_samples);
                list.set_vertex_binding(0u, *room.buffer, 0u, sizeof(Vertex));
                list.set_index_buffer(*room.buffer, 0u, VK_INDEX_TYPE_UINT32);
                list.set_scissor({{0, 0}, {kSide, kSide}});
                list.set_texture(0u, 0u, m_white->get_view(), *m_samplers[0]);
                list.set_texture(0u, 1u, m_white->get_view(), *m_samplers[0]);
                const Push nothing = {};
                list.push_constants(&nothing, 0u, sizeof(nothing));
                for (const uint32_t way : some)
                {
                    setWay(list, way);
                    list.draw_indexed(0u, 1u, 0u);
                    use(way);
                }
                list.end_render_pass();
            }
            m_dirty = true;
            submit(nullptr); // paraLLEl-GS may go next, and the device waits for the lists that are open
        }

        // One GIF packet, which starts with a tag.
        void packet(const uint8_t *data, size_t bytes)
        {
            const uint8_t *const end = data + (bytes & ~size_t{15u});
            while (data < end)
            {
                uint64_t tag, registers;
                std::memcpy(&tag, data, 8u);
                std::memcpy(&registers, data + 8u, 8u);
                data += 16u;
                const size_t loops = tag & 0x7FFFu;
                const uint32_t perLoop = (tag >> 60u) != 0u ? static_cast<uint32_t>(tag >> 60u) : 16u;
                switch (tag >> 58u & 3u)
                {
                case 0u:
                    if (loops != 0u && (tag >> 46u & 1u) != 0u)
                        writeRegister(kPrim, tag >> 47u & 0x7FFu);
                    m_tagQ = 1.0f;
                    data = packed(data, end, loops, perLoop, registers);
                    break;
                case 1u:
                    for (size_t i = 0u; i < loops * perLoop && data + i * 8u + 8u <= end; ++i)
                    {
                        const uint8_t which = static_cast<uint8_t>(registers >> (i % perLoop) * 4u & 15u);
                        uint64_t value;
                        std::memcpy(&value, data + i * 8u, 8u);
                        if (which < 14u)
                            writeRegister(which, value);
                    }
                    data += (loops * perLoop + 1u) / 2u * 16u;
                    break;
                default:
                    image(data, std::min(loops * 16u, static_cast<size_t>(end - data)));
                    data += loops * 16u;
                    break;
                }
            }
        }

        void image(const uint8_t *data, size_t bytes)
        {
            m_memory.upload(data, bytes);
            m_dirty = true;
        }

        void writeRegister(uint8_t address, uint64_t value)
        {
            const uint32_t low = static_cast<uint32_t>(value), high = static_cast<uint32_t>(value >> 32u);
            switch (address)
            {
            case kPrim:
                m_queued = 0u;
                if ((m_reg[kPrmodecont] & 1u) == 0u)
                    value = (value & 7u) | (m_reg[kPrim] & 0x7F8u);
                change(kPrim, value & 0x7FFu);
                break;
            case 0x01u:
                m_colour = low;
                m_q = std::bit_cast<float>(high);
                break;
            case 0x02u:
                m_s = std::bit_cast<float>(low);
                m_t = std::bit_cast<float>(high);
                break;
            case 0x03u:
                m_u = static_cast<float>(low & 0x3FFFu) / 16.0f;
                m_v = static_cast<float>(low >> 16u & 0x3FFFu) / 16.0f;
                break;
            case 0x04u: vertex(low & 0xFFFFu, low >> 16u, high & 0xFFFFFFu, high >> 24u, true); break;
            case 0x05u: vertex(low & 0xFFFFu, low >> 16u, high, m_fog, true); break;
            case 0x0Au: m_fog = high >> 24u; break;
            case 0x0Cu: vertex(low & 0xFFFFu, low >> 16u, high & 0xFFFFFFu, high >> 24u, false); break;
            case 0x0Du: vertex(low & 0xFFFFu, low >> 16u, high, m_fog, false); break;
            case kTex0: case kTex0 + 1u:
                m_memory.loadPalette(value, m_reg[kTexclut]);
                m_dirty = true;
                m_reg[address] = value;
                break;
            case 0x16u: case 0x17u: // TEX2: the palette and the format, and leaves the rest of TEX0
            {
                constexpr uint64_t kOfTex2 = 0xFFFFFFE003F00000ull;
                uint64_t &tex0 = m_reg[kTex0 + (address - 0x16u)];
                tex0 = (tex0 & ~kOfTex2) | (value & kOfTex2);
                m_memory.loadPalette(tex0, m_reg[kTexclut]);
                m_dirty = true;
                break;
            }
            case 0x1Bu: // PRMODE
                if ((m_reg[kPrmodecont] & 1u) == 0u)
                    change(kPrim, (m_reg[kPrim] & 7u) | (value & 0x7F8u));
                break;
            case 0x50u: case 0x51u: case 0x52u: m_reg[address] = value; break;
            case 0x53u:
                if ((value & 3u) == 0u)
                    m_memory.beginUpload(m_reg[0x50], m_reg[0x51], m_reg[0x52]);
                else if ((value & 3u) == 2u)
                {
                    m_memory.copy(m_reg[0x50], m_reg[0x51], m_reg[0x52]);
                    m_dirty = true;
                }
                else if ((value & 3u) == 1u)
                {
                    const uint32_t base = static_cast<uint32_t>(m_reg[0x50]) & 0x3FFFu;
                    encode();
                    for (auto &[page, target] : m_targets)
                        if (!target.kept && base >= page * 32u && base < (page + target.columns * 14u) * 32u && m_memory.newest(target.place()) <= target.written)
                            bringBack(target);
                    m_memory.beginDownload(m_reg[0x50], m_reg[0x51], m_reg[0x52]);
                }
                break;
            case 0x54u:
            {
                uint8_t bytes[8];
                std::memcpy(bytes, &value, 8u);
                image(bytes, sizeof(bytes));
                break;
            }
            case 0x60u: case 0x61u: case 0x62u:
                if (m_listener != nullptr)
                    m_listener->signal(address, value);
                break;
            default:
                if (address < 0x50u)
                    change(address, value);
                break;
            }
        }

        uint64_t registerValue(uint8_t address) const { return m_reg[address]; }

        // Finishes what has been drawn to the picture at this page, and gives it, ready to be read by a fragment shader. The commands go to
        // the card with those that whoever asks adds to `commands`.
        Vulkan::ImageHandle picture(uint32_t page, uint32_t columns = 10u, uint32_t format = NativeMemory::kCt32)
        {
            encode();
            ++m_counters.pictures;
            forget();
            if (columns == 0u)
                return {};
            Target &target = targetAt(page, columns, false);
            if (m_memory.newest(target.place()) > target.written)
            {
                m_target = &target;
                m_depth = nullptr;
                paintFromMemory(target, format);
                encode();
            }
            target.used = m_counters.pictures;
            resolve(target);
            m_dirty = true;
            return target.plain;
        }

        // The card's list of work for the current picture. `submit` ends it.
        Vulkan::CommandBuffer &commands()
        {
            if (!m_commands)
            {
                m_commands = m_device->request_command_buffer();
                m_begin = m_commands->write_timestamp(VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT);
            }
            return *m_commands;
        }

        void submit(Vulkan::Fence *fence)
        {
            Vulkan::CommandBuffer &list = commands();
            m_times.push_back({std::exchange(m_begin, {}), list.write_timestamp(VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT)});
            Vulkan::Fence done;
            m_device->submit(m_commands, &done);
            m_commands.reset();
            if (m_rooms[m_room].used != 0u)
            {
                m_rooms[m_room].free = done;
                m_room = (m_room + 1u) % m_rooms.size();
                if (m_rooms[m_room].free)
                    m_rooms[m_room].free->wait();
                m_rooms[m_room].free.reset();
                m_rooms[m_room].used = 0u;
            }
            if (fence != nullptr)
                *fence = done;
        }

        // Hands over what is on its way. Whoever waits for the card to be idle, as paraLLEl-GS does now and then, waits for ever for a list
        // of work that has been begun and not submitted.
        void flush()
        {
            encode();
            if (m_commands)
                submit(nullptr);
        }

        // Seconds of the card's time that the pictures finished so far have taken.
        double secondsOfGpu()
        {
            size_t kept = 0u;
            for (Interval &interval : m_times)
            {
                if (interval.first->is_signalled() && interval.second->is_signalled())
                    m_seconds += m_device->convert_device_timestamp_delta(interval.first->get_timestamp_ticks(), interval.second->get_timestamp_ticks());
                else
                    m_times[kept++] = std::move(interval);
            }
            m_times.resize(kept);
            return m_seconds;
        }

        // Pictures for the textures that hold this. Between two pictures.
        void setTexturePictures(const ps2gs::TexturePictures &pictures)
        {
            const auto drop = [this](const ps2gs::TexturePictures &those)
            {
                for (const auto &entry : those)
                    m_textures.erase(entry.first);
            };
            m_watched = nullptr;
            drop(m_pictures);
            drop(pictures);
            m_seen.clear();
            m_pictures = pictures;
        }

        // Whether what lies flat on the screen is drawn again larger (see SharpArt). Between two pictures.
        void setSharp(bool sharp)
        {
            if (std::exchange(m_sharp, sharp) == sharp)
                return;
            m_watched = nullptr;
            for (auto &entry : m_textures)
            {
                entry.second.large.reset();
                entry.second.looked = false;
            }
            m_dirty = true;
        }

        std::string oddities() const
        {
            std::string text;
            for (const std::string &one : m_odd)
                text += (text.empty() ? "" : "; ") + one;
            return text;
        }

        static constexpr float kLines = 448.0f; // of the console's, in every picture

    private:
        // Granite tells render passes apart by the formats and the shape of what they draw to, but not by its samples, and gives one made
        // for other samples: the card stops there. So each number of samples has a format (these two are the same bytes) and a shape of its own.
        static VkFormat formatOf(uint32_t samples) { return (std::countr_zero(samples) & 1) != 0 ? VK_FORMAT_A8B8G8R8_UNORM_PACK32 : VK_FORMAT_R8G8B8A8_UNORM; }
        static bool saysShape(uint32_t samples) { return samples >= 4u; }

        using Interval = std::pair<Vulkan::QueryPoolHandle, Vulkan::QueryPoolHandle>;

        enum : uint8_t
        {
            kPrim = 0x00u, kTex0 = 0x06u, kClamp = 0x08u, kTex1 = 0x14u, kOffset = 0x18u, kPrmodecont = 0x1Au, kTexclut = 0x1Cu, kTexa = 0x3Bu, kFogcol = 0x3Du,
            kScissor = 0x40u, kAlpha = 0x42u, kTest = 0x47u, kFrame = 0x4Cu, kZbuf = 0x4Eu
        };

        struct Vertex
        {
            uint16_t x, y;
            uint32_t depthFog, colour;
            float s, t, q;
        };

        struct Push // as in shaders/native_push.h
        {
            float scale[2], offset[2], texScale[2], texOffset[2], region[4], fog[4], blend[4], fix, reference;
            uint32_t flags, unused;
        };

        struct Texture
        {
            Vulkan::ImageHandle image;
            uint8_t leastAlpha = 0u, mostAlpha = 255u;
            uint64_t used = 0u; // the last picture that it was in
            uint64_t hash = 0u; // of what it holds
            bool looked = false; // whether it has been asked for larger; see look
            Vulkan::ImageHandle large; // drawn again larger, only for what goes over the picture of the game (see SharpArt)
            uint8_t largeLeastAlpha = 0u, largeMostAlpha = 255u;
        };

        struct Seen // where a texture was found the last time
        {
            uint32_t written = 0u;
            uint64_t palette = 0u;
            Texture *texture = nullptr;
        };

        struct Target
        {
            Vulkan::ImageHandle image; // of so many samples
            Vulkan::ImageHandle plain; // of one, for whoever reads it
            uint32_t page = 0u, columns = 0u, width = 0u, height = 0u, samples = 1u;
            bool shrunk = false; // one that others are shrunk to, at the console's size
            bool changed = true, blank = true;
            bool kept = false; // whether the GS's memory has it as it is now
            uint32_t written = 0u; // the newest thing in the GS's memory when it was last drawn to
            uint64_t used = 0u;    // the last picture that it was in

            // The GS takes its points at whole coordinates and the card in the middle of each point. With several for each of the console's,
            // or several samples, what counts is the area, and what starts at a whole coordinate must start with a point.
            float shift() const { return samples == 1u && width == columns * 64u ? 0.5f : 0.0f; }

            NativeMemory::Place place() const { return {page * 32u, columns, NativeMemory::kCt32, columns * 64u, static_cast<uint32_t>(kLines)}; }
        };

        struct Depth
        {
            Vulkan::ImageHandle image;
            uint32_t columns = 0u; // of the picture that it is for
            bool blank = true;
        };

        // A picture whose red and green went, in another one, to where the blue and the alpha are: who reads the alpha there wants the green.
        struct Lifted
        {
            uint32_t page = ~0u, from = 0u, columns = 0u, channel = 0u, written = 0u;
            uint64_t picture = 0u; // when it was

            NativeMemory::Place place() const { return {page * 32u, columns, NativeMemory::kCt32, columns * 64u, static_cast<uint32_t>(kLines)}; }
        };

        // What two runs of triangles must share to be drawn as one. Compared byte by byte.
        struct State
        {
            Push push;
            const Vulkan::ImageView *view, *palette; // the second, only for what takes one channel of the first for the number of a colour
            VkRect2D scissor;
            uint32_t sampler;
            uint8_t depthTest, depthWrite, colourMask, alphaTest, alphaFails, textured, leastAlpha, mostAlpha;
            uint8_t how, textureAlpha, blended, unused;
        };

        struct Draw
        {
            State state;
            uint32_t first = 0u, count = 0u;
            uint8_t leastAlpha = 255u, mostAlpha = 0u; // of the vertices
        };

        void change(uint8_t address, uint64_t value)
        {
            if (m_reg[address] != value)
            {
                m_reg[address] = value;
                m_dirty = true;
            }
        }

        void note(const char *what)
        {
            if (m_odd.size() < 64u)
                m_odd.insert(what);
        }

        const uint8_t *packed(const uint8_t *data, const uint8_t *end, size_t loops, uint32_t perLoop, uint64_t registers)
        {
            if (perLoop == 3u && (registers & 0xFFFu) == 0x412u) // texture, colour and position with fog: what models are made of
            {
                for (; loops != 0u && data + 48u <= end; --loops, data += 48u)
                {
                    uint32_t words[12];
                    std::memcpy(words, data, 48u);
                    m_s = std::bit_cast<float>(words[0]);
                    m_t = std::bit_cast<float>(words[1]);
                    m_q = m_tagQ = std::bit_cast<float>(words[2]);
                    m_colour = (words[4] & 0xFFu) | (words[5] & 0xFFu) << 8u | (words[6] & 0xFFu) << 16u | words[7] << 24u;
                    vertex(words[8] & 0xFFFFu, words[9] & 0xFFFFu, words[10] >> 4u & 0xFFFFFFu, words[11] >> 4u & 0xFFu, (words[11] & 0x8000u) == 0u);
                }
                return data;
            }
            for (; loops != 0u; --loops)
            {
                for (uint32_t i = 0u; i < perLoop; ++i, data += 16u)
                {
                    if (data + 16u > end)
                        return end;
                    uint32_t words[4];
                    std::memcpy(words, data, 16u);
                    const uint64_t low = words[0] | static_cast<uint64_t>(words[1]) << 32u;
                    switch (const uint8_t which = static_cast<uint8_t>(registers >> i * 4u & 15u); which)
                    {
                    case 0x0u: writeRegister(kPrim, low & 0x7FFu); break;
                    case 0x1u:
                        m_colour = (words[0] & 0xFFu) | (words[1] & 0xFFu) << 8u | (words[2] & 0xFFu) << 16u | words[3] << 24u;
                        m_q = m_tagQ;
                        break;
                    case 0x2u:
                        writeRegister(0x02u, low);
                        m_tagQ = std::bit_cast<float>(words[2]);
                        break;
                    case 0x3u:
                        m_u = static_cast<float>(words[0] & 0x3FFFu) / 16.0f;
                        m_v = static_cast<float>(words[1] & 0x3FFFu) / 16.0f;
                        break;
                    case 0x4u: case 0xCu:
                        vertex(words[0] & 0xFFFFu, words[1] & 0xFFFFu, words[2] >> 4u & 0xFFFFFFu, words[3] >> 4u & 0xFFu, which == 0x4u && (words[3] & 0x8000u) == 0u);
                        break;
                    case 0x5u: case 0xDu:
                        vertex(words[0] & 0xFFFFu, words[1] & 0xFFFFu, words[2], m_fog, which == 0x5u && (words[3] & 0x8000u) == 0u);
                        break;
                    case 0xAu: m_fog = words[3] >> 4u & 0xFFu; break;
                    case 0xEu:
                        if ((words[2] & 0xFFu) < 0x63u)
                            writeRegister(static_cast<uint8_t>(words[2]), low);
                        break;
                    case 0xFu: break;
                    default: writeRegister(which, low); break;
                    }
                }
            }
            return data;
        }

        void vertex(uint32_t x, uint32_t y, uint32_t depth, uint32_t fog, bool draws)
        {
            if (m_dirty && draws)
                refresh();
            const bool byTexel = (m_reg[kPrim] & 0x100u) != 0u;
            const uint32_t index = static_cast<uint32_t>(m_vertices.size());
            m_vertices.push_back({static_cast<uint16_t>(x), static_cast<uint16_t>(y), std::min(depth, 0xFFFFFFu) | fog << 24u, m_colour,
                                  byTexel ? m_u : m_s, byTexel ? m_v : m_t, byTexel ? 1.0f : m_q});
            switch (m_reg[kPrim] & 7u)
            {
            case 0u:
                if (draws)
                    rectangle(m_vertices[index], m_vertices[index], 0, 16);
                break;
            case 1u: case 2u:
                if (m_queued != 0u && draws)
                    line(m_queue[1], index);
                m_queue[1] = index;
                m_queued = m_queued != 0u && (m_reg[kPrim] & 7u) == 1u ? 0u : 1u;
                break;
            case 3u:
                if (m_queued == 2u)
                {
                    if (draws)
                        triangle(m_queue[0], m_queue[1], index);
                    m_queued = 0u;
                    break;
                }
                m_queue[m_queued++] = index;
                break;
            case 4u:
                if (m_queued == 2u)
                {
                    if (draws)
                        triangle(m_queue[0], m_queue[1], index);
                }
                else
                    ++m_queued;
                m_queue[0] = m_queue[1];
                m_queue[1] = index;
                break;
            case 5u:
                if (m_queued == 0u)
                {
                    m_queue[0] = index;
                    m_queued = 1u;
                    break;
                }
                if (m_queued == 2u && draws)
                    triangle(m_queue[0], m_queue[1], index);
                m_queue[1] = index;
                m_queued = 2u;
                break;
            case 6u:
                if (m_queued == 0u)
                {
                    m_queue[1] = index;
                    m_queued = 1u;
                    break;
                }
                if (draws)
                    rectangle(m_vertices[m_queue[1]], m_vertices[index], 0, 0);
                m_queued = 0u;
                break;
            default: break;
            }
        }

        // The last vertex goes first: it is the one whose colour counts when there is only one.
        void triangle(uint32_t a, uint32_t b, uint32_t c)
        {
            if (m_nothing)
                return;
            if (m_watched != nullptr)
                look(a, b, c);
            Draw &draw = m_draws.back();
            m_indices.push_back(c);
            m_indices.push_back(a);
            m_indices.push_back(b);
            draw.count += 3u;
            const uint8_t alphas[3] = {static_cast<uint8_t>(m_vertices[a].colour >> 24u), static_cast<uint8_t>(m_vertices[b].colour >> 24u), static_cast<uint8_t>(m_vertices[c].colour >> 24u)};
            draw.leastAlpha = std::min({draw.leastAlpha, alphas[0], alphas[1], alphas[2]});
            draw.mostAlpha = std::max({draw.mostAlpha, alphas[0], alphas[1], alphas[2]});
        }

        // The first triangle with a texture that says anything tells whether it goes over the picture of the game, as letters, the radar and the
        // icons do. Those are drawn again larger; until that is done they are as the game has them.
        void look(uint32_t a, uint32_t b, uint32_t c)
        {
            const auto corner = [this](uint32_t i) { const Vertex &vertex = m_vertices[i]; return SharpArt::Corner{vertex.x, vertex.y, vertex.q, vertex.depthFog & 0xFFFFFFu}; };
            const SharpArt::Lies lies = SharpArt::liesAt(m_draws.back().state.depthTest != 1u, corner(a), corner(b), corner(c));
            if (lies == SharpArt::Lies::NotSaid)
                return;
            Texture &texture = *std::exchange(m_watched, nullptr);
            if (lies == SharpArt::Lies::InTheWorld)
                return;
            texture.looked = true;
            const NativeMemory::Place &place = m_watchedPlace;
            if (place.columns > SharpArt::kLargest || place.rows > SharpArt::kLargest || place.columns * place.rows < 64u || m_pictures.count(texture.hash) != 0u)
                return;
            SharpArt::Drawing drawing;
            drawing.hash = texture.hash;
            drawing.columns = place.columns;
            drawing.rows = place.rows;
            drawing.seenThrough = (m_watchedTex0 >> 34u & 1u) != 0u;
            m_memory.decode(place, m_watchedTex0, m_reg[kTexa], drawing.texels);
            texture.looked = m_art.ask(std::move(drawing));
        }

        // Between two pictures: the larger drawings that are done go next to the others, a few each time.
        void takeArt()
        {
            m_watched = nullptr;
            SharpArt::Drawing drawing;
            for (int i = 0; i < 3 && m_art.take(drawing); ++i)
            {
                const auto found = m_textures.find(drawing.hash);
                if (found == m_textures.end() || !m_sharp)
                    continue;
                Vulkan::ImageCreateInfo info = Vulkan::ImageCreateInfo::immutable_2d_image(drawing.columns, drawing.rows, VK_FORMAT_R8G8B8A8_UNORM);
                std::array<Vulkan::ImageInitialData, 12> initial = {};
                for (uint32_t level = 0u; level < drawing.levels; ++level)
                    initial[level] = {drawing.texels.data() + drawing.starts[level], 0u, 0u};
                info.levels = drawing.levels;
                found->second.large = m_device->create_image(info, initial.data());
                found->second.largeLeastAlpha = drawing.leastAlpha;
                found->second.largeMostAlpha = drawing.mostAlpha;
                m_dirty = true;
            }
        }

        void rectangle(Vertex from, Vertex to, int before, int after)
        {
            if (m_lifting)
            {
                // Of the 16 points across that two of 32 bits take when they have 16, the first 8 are their low halves. All go alike.
                const long by = static_cast<long>(from.x) - static_cast<long>(m_reg[kOffset + (m_reg[kPrim] >> 9u & 1u)] & 0xFFFFu) - std::lround(from.s * 16.0f) + 8;
                m_lifted.channel = by == 8 * 16 ? 1u : 3u;
                if (by != 0 && by != 8 * 16)
                    m_lifted.page = ~0u, note("moves the channels of the picture in some other way");
                m_lifting = false;
            }
            const auto flat = [](Vertex &vertex)
            {
                if (vertex.q != 0.0f)
                {
                    vertex.s /= vertex.q;
                    vertex.t /= vertex.q;
                }
                vertex.q = 1.0f;
            };
            flat(from);
            flat(to);
            const auto moved = [](uint16_t value, int by) { return static_cast<uint16_t>(std::clamp(static_cast<int>(value) + by, 0, 0xFFFF)); };
            const uint16_t left = moved(from.x, -before), top = moved(from.y, -before), right = moved(to.x, after), bottom = moved(to.y, after);
            const uint32_t first = static_cast<uint32_t>(m_vertices.size());
            m_vertices.push_back({left, top, to.depthFog, to.colour, from.s, from.t, 1.0f});
            m_vertices.push_back({right, top, to.depthFog, to.colour, to.s, from.t, 1.0f});
            m_vertices.push_back({left, bottom, to.depthFog, to.colour, from.s, to.t, 1.0f});
            m_vertices.push_back({right, bottom, to.depthFog, to.colour, to.s, to.t, 1.0f});
            triangle(first, first + 1u, first + 2u);
            triangle(first + 1u, first + 2u, first + 3u);
        }

        // One of the console's points wide.
        void line(uint32_t a, uint32_t b)
        {
            const Vertex from = m_vertices[a], to = m_vertices[b];
            const bool level = std::abs(to.x - from.x) >= std::abs(to.y - from.y);
            const auto beside = [level](Vertex vertex, int by)
            {
                uint16_t &axis = level ? vertex.y : vertex.x;
                axis = static_cast<uint16_t>(std::clamp(static_cast<int>(axis) + by, 0, 0xFFFF));
                return vertex;
            };
            const uint32_t first = static_cast<uint32_t>(m_vertices.size());
            m_vertices.push_back(beside(from, -8));
            m_vertices.push_back(beside(from, 8));
            m_vertices.push_back(beside(to, -8));
            m_vertices.push_back(beside(to, 8));
            triangle(first, first + 1u, first + 2u);
            triangle(first + 1u, first + 2u, first + 3u);
        }

        // Something that the next triangle depends on may have changed.
        void refresh()
        {
            m_dirty = false;
            m_watched = nullptr;
            m_lifting = false;
            const uint64_t prim = m_reg[kPrim];
            const uint32_t context = static_cast<uint32_t>(prim >> 9u & 1u);
            const uint64_t frame = m_reg[kFrame + context], zbuf = m_reg[kZbuf + context], test = m_reg[kTest + context], alpha = m_reg[kAlpha + context];
            const uint64_t tex0 = m_reg[kTex0 + context], offset = m_reg[kOffset + context], scissor = m_reg[kScissor + context];
            const uint32_t page = static_cast<uint32_t>(frame) & 0x1FFu, columns = std::max(static_cast<uint32_t>(frame >> 16u) & 0x3Fu, 1u), format = static_cast<uint32_t>(frame >> 24u) & 0x3Fu;
            const uint32_t mask = static_cast<uint32_t>(frame >> 32u), depthPage = static_cast<uint32_t>(zbuf) & 0x1FFu;

            State state;
            std::memset(static_cast<void *>(&state), 0, sizeof(state));
            // Depth
            const uint32_t depthTest = (test >> 16u & 1u) != 0u ? static_cast<uint32_t>(test >> 17u) & 3u : 1u;
            state.depthTest = static_cast<uint8_t>(depthTest);
            state.depthWrite = (zbuf >> 32u & 1u) == 0u && (test >> 16u & 1u) != 0u ? 1u : 0u;
            // Colour
            for (uint32_t i = 0u; i < 4u; ++i)
            {
                const uint32_t part = mask >> i * 8u & 0xFFu;
                if (part != 0xFFu && !(i == 3u && format == NativeMemory::kCt24))
                    state.colourMask |= static_cast<uint8_t>(1u << i);
                if (part != 0u && part != 0xFFu)
                    note("writes only some bits of a colour");
            }
            // The alpha test, and what is left to do when it fails
            state.alphaTest = (test & 1u) != 0u ? static_cast<uint8_t>(test >> 1u & 7u) : 1u;
            state.alphaFails = static_cast<uint8_t>(test >> 12u & 3u);
            state.push.reference = static_cast<float>(test >> 4u & 0xFFu);
            if ((test >> 14u & 1u) != 0u)
                note("tests the alpha of the picture");

            // The depth of Bully's blur of what is far, which it works out by painting over the depth, and the four times 256 colours of
            // which the GS only has bits: neither means anything here. (Something narrower is not the depth, but what a photograph shows.)
            const auto depths = m_depths.find(page);
            const bool overDepth = depths != m_depths.end() && depths->second.columns == columns && format == NativeMemory::kCt24;
            m_nothing = overDepth || format == NativeMemory::kCt16s || (state.colourMask == 0u && state.depthWrite == 0u) || depthTest == 0u;
            if (overDepth || format == NativeMemory::kCt16s)
                note("paints over the depth, or part of the bits");

            // Blending: the source counts a * k + b, and what was there c * k + d
            const bool blended = (prim >> 6u & 1u) != 0u;
            const uint32_t a = alpha & 3u, b = alpha >> 2u & 3u, c = alpha >> 4u & 3u, d = alpha >> 6u & 3u;
            state.push.blend[0] = blended ? static_cast<float>((a == 0u) - (b == 0u)) : 0.0f;
            state.push.blend[1] = blended ? static_cast<float>(d == 0u) : 1.0f;
            state.push.blend[2] = blended ? static_cast<float>((a == 1u) - (b == 1u)) : 0.0f;
            state.push.blend[3] = blended ? static_cast<float>(d == 1u) : 0.0f;
            state.push.fix = !blended || c >= 2u ? static_cast<float>(alpha >> 32u & 0xFFu) / 128.0f : -1.0f;
            state.blended = blended ? 1u : 0u;
            if (blended && c == 1u)
            {
                note("blends by the alpha of the picture");
                m_nothing = true;
            }
            // The commonest way of not drawing: an effect that is off
            if (blended && c == 2u && state.depthWrite == 0u && (state.colourMask & 8u) == 0u && state.push.blend[0] * state.push.fix + state.push.blend[1] == 0.0f &&
                state.push.blend[2] * state.push.fix + state.push.blend[3] == 1.0f)
                m_nothing = true;
            if (m_nothing)
                return;

            // Where it goes
            const bool textured = (prim >> 4u & 1u) != 0u;
            const uint32_t texturePage = static_cast<uint32_t>(tex0) >> 5u & 0x1FFu, textureFormat = static_cast<uint32_t>(tex0 >> 20u) & 0x3Fu;
            Target *source = nullptr;
            if (textured && (tex0 & 31u) == 0u && textureFormat <= NativeMemory::kCt24)
            {
                const auto found = m_targets.find(texturePage);
                if (found != m_targets.end() && m_memory.newest(found->second.place()) <= found->second.written)
                    source = &found->second;
            }
            // The picture taken for one of twice as many points of 16 bits, painted in halves over another that is only there for what comes
            // next, which reads it through a palette. The camera's photographs are made like that, as they have no colours.
            if (textured && format == NativeMemory::kCt16 && textureFormat == NativeMemory::kCt16 && (tex0 & 31u) == 0u && (prim & 0x107u) == 0x106u && page != texturePage)
                if (const auto found = m_targets.find(texturePage); found != m_targets.end() && found->second.columns == columns && (tex0 >> 14u & 0x3Fu) == columns &&
                                                                    m_memory.newest(found->second.place()) <= found->second.written)
                {
                    encode();
                    resolve(found->second);
                    m_lifted = {page, texturePage, columns, 0u, m_memory.generation(), m_counters.pictures};
                    m_lifting = m_nothing = true;
                    m_dirty = false;
                    return;
                }
            Target &target = targetAt(page, columns, source != nullptr && page != texturePage);
            Depth *const depth = target.shrunk ? nullptr : &depthAt(depthPage, target);
            if (&target != m_target || depth != m_depth)
            {
                encode();
                m_target = &target;
                m_depth = depth;
                if (target.shrunk)
                    target.written = m_memory.generation(); // what is there is not looked at, and whoever reads it next must find this
                else if (m_memory.newest(target.place()) > target.written)
                    paintFromMemory(target, format);
            }
            if (depth == nullptr)
            {
                state.depthTest = 1u;
                state.depthWrite = 0u;
            }

            const float wide = static_cast<float>(target.columns * 64u), scaleX = static_cast<float>(target.width) / wide, scaleY = static_cast<float>(target.height) / kLines;
            state.push.scale[0] = 2.0f / 16.0f / wide;
            state.push.scale[1] = 2.0f / 16.0f / kLines;
            state.push.offset[0] = -1.0f - static_cast<float>(offset & 0xFFFFu) * state.push.scale[0] + 2.0f * target.shift() / static_cast<float>(target.width);
            state.push.offset[1] = -1.0f - static_cast<float>(offset >> 32u & 0xFFFFu) * state.push.scale[1] + 2.0f * target.shift() / static_cast<float>(target.height);
            const auto edge = [](uint64_t value, float scale, uint32_t most) { return static_cast<int32_t>(std::min(std::lround(static_cast<float>(value) * scale), static_cast<long>(most))); };
            const int32_t left = edge(scissor & 0x7FFu, scaleX, target.width), right = edge((scissor >> 16u & 0x7FFu) + 1u, scaleX, target.width);
            const int32_t top = edge(scissor >> 32u & 0x7FFu, scaleY, target.height), bottom = edge((scissor >> 48u & 0x7FFu) + 1u, scaleY, target.height);
            state.scissor = {{left, top}, {static_cast<uint32_t>(std::max(right - left, 0)), static_cast<uint32_t>(std::max(bottom - top, 0))}};

            state.push.fog[3] = 1.0f / 16777216.0f;
            if ((prim >> 5u & 1u) != 0u)
            {
                const uint32_t colour = static_cast<uint32_t>(m_reg[kFogcol]);
                for (uint32_t i = 0u; i < 3u; ++i)
                    state.push.fog[i] = static_cast<float>(colour >> i * 8u & 0xFFu) / 255.0f;
                state.push.flags |= 8u;
            }
            if ((prim >> 3u & 1u) == 0u)
                state.push.flags |= 16u;

            // The texture
            state.view = &m_white->get_view();
            state.leastAlpha = 0u;
            state.mostAlpha = 255u;
            if (textured)
            {
                const uint64_t clamp = m_reg[kClamp + context], tex1 = m_reg[kTex1 + context];
                const NativeMemory::Place place = NativeMemory::placeOf(tex0);
                const float columnsSaid = static_cast<float>(1u << std::min(static_cast<uint32_t>(tex0 >> 26u) & 15u, 10u)), rowsSaid = static_cast<float>(1u << std::min(static_cast<uint32_t>(tex0 >> 30u) & 15u, 10u));
                const float columnsOf = static_cast<float>(place.columns), rowsOf = static_cast<float>(place.rows);
                const bool byTexel = (prim >> 8u & 1u) != 0u;
                state.textured = 1u;
                state.how = static_cast<uint8_t>(tex0 >> 35u & 3u);
                state.textureAlpha = static_cast<uint8_t>(tex0 >> 34u & 1u);
                state.push.flags |= state.how | static_cast<uint32_t>(state.textureAlpha) << 2u;
                state.push.texScale[0] = (byTexel ? 1.0f : columnsSaid) / columnsOf;
                state.push.texScale[1] = (byTexel ? 1.0f : rowsSaid) / rowsOf;
                state.sampler = (tex1 >> 5u & 1u) != 0u ? 4u : 0u;
                const uint32_t wrapS = clamp & 3u, wrapT = clamp >> 2u & 3u;
                state.sampler |= (wrapS == 1u || wrapS == 2u ? 1u : 0u) | (wrapT == 1u || wrapT == 2u ? 2u : 0u);
                if (wrapS == 3u || wrapT == 3u)
                    note("repeats a part of a texture");
                if (wrapS == 2u || wrapT == 2u)
                {
                    state.push.flags |= 32u;
                    state.push.region[0] = wrapS == 2u ? (static_cast<float>(clamp >> 4u & 0x3FFu) + 0.5f) / columnsOf : -1.0e6f;
                    state.push.region[1] = wrapT == 2u ? (static_cast<float>(clamp >> 24u & 0x3FFu) + 0.5f) / rowsOf : -1.0e6f;
                    state.push.region[2] = wrapS == 2u ? (static_cast<float>(clamp >> 14u & 0x3FFu) + 0.5f) / columnsOf : 1.0e6f;
                    state.push.region[3] = wrapT == 2u ? (static_cast<float>(clamp >> 34u & 0x3FFu) + 0.5f) / rowsOf : 1.0e6f;
                }
                const bool lifted = textureFormat == NativeMemory::kT8h && texturePage == m_lifted.page && (tex0 & 31u) == 0u && (tex0 >> 14u & 0x3Fu) == m_lifted.columns &&
                                    m_lifted.picture == m_counters.pictures && m_memory.newest(m_lifted.place()) <= m_lifted.written;
                if (lifted)
                {
                    source = &m_targets.at(m_lifted.from); // as it was then, which is how it was resolved
                    state.palette = &paletteAt(tex0);
                    state.push.flags |= m_lifted.channel << 11u;
                }
                if (source != nullptr)
                {
                    if (source == m_target && !lifted)
                        encode();
                    if (!lifted)
                        resolve(*source);
                    const float from = static_cast<float>(source->columns * 64u), ratioX = static_cast<float>(source->width) / from, ratioY = static_cast<float>(source->height) / kLines;
                    source->used = m_counters.pictures; // a photograph is drawn once and looked at for as long as one wants
                    state.push.texScale[0] = (byTexel ? 1.0f : columnsSaid) / from;
                    state.push.texScale[1] = (byTexel ? 1.0f : rowsSaid) / kLines;
                    state.push.texOffset[0] = (source->shift() - 0.5f * ratioX) / static_cast<float>(source->width);
                    state.push.texOffset[1] = (source->shift() - 0.5f * ratioY) / static_cast<float>(source->height);
                    state.push.flags &= ~32u;
                    state.sampler = (state.sampler & 4u) | 3u;
                    state.view = &source->plain->get_view();
                    if (textureFormat == NativeMemory::kCt24)
                        state.textureAlpha = 0u, state.push.flags &= ~4u;
                }
                else if (Texture *const texture = textureAt(place, tex0))
                {
                    const bool onTop = depthTest == 1u, large = onTop && texture->large; // the world keeps its own, though both had the same
                    m_watched = m_sharp && onTop && !texture->looked ? texture : nullptr;
                    m_watchedPlace = place;
                    m_watchedTex0 = tex0;
                    state.view = &(large ? texture->large : texture->image)->get_view();
                    state.leastAlpha = large ? texture->largeLeastAlpha : texture->leastAlpha;
                    state.mostAlpha = large ? texture->largeMostAlpha : texture->mostAlpha;
                }
            }

            if (!m_draws.empty())
            {
                if (std::memcmp(&m_draws.back().state, &state, sizeof(state)) == 0)
                {
                    m_dirty = false;
                    return;
                }
                if (m_draws.back().count == 0u)
                    m_draws.pop_back();
            }
            Draw draw;
            std::memcpy(static_cast<void *>(&draw.state), &state, sizeof(state));
            draw.first = static_cast<uint32_t>(m_indices.size());
            m_draws.push_back(draw);
            m_dirty = false; // handing over what there was sets it
        }

        Target &targetAt(uint32_t page, uint32_t columns, bool shrunk)
        {
            Target &target = m_targets[page];
            if (target.image && target.columns == columns)
                return target;
            if (m_target == &target)
            {
                encode();
                m_target = nullptr;
            }
            target = {};
            target.page = page;
            target.columns = columns;
            target.shrunk = shrunk;
            target.width = shrunk ? columns * 64u : m_width * columns / 10u;
            target.height = shrunk ? static_cast<uint32_t>(kLines) : m_height;
            target.samples = shrunk ? 1u : m_samples;
            Vulkan::ImageCreateInfo info = Vulkan::ImageCreateInfo::render_target(target.width, target.height, formatOf(target.samples));
            info.samples = static_cast<VkSampleCountFlagBits>(target.samples);
            info.initial_layout = VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL;
            target.image = m_device->create_image(info);
            info.samples = VK_SAMPLE_COUNT_1_BIT;
            info.usage |= VK_IMAGE_USAGE_SAMPLED_BIT;
            info.initial_layout = VK_IMAGE_LAYOUT_UNDEFINED;
            info.levels = shrunk ? 1u : 0u; // the smaller ones are for whoever shrinks it
            target.plain = m_device->create_image(info);
            return target;
        }

        Depth &depthAt(uint32_t page, const Target &target)
        {
            Depth &depth = m_depths[page];
            if (!depth.image || depth.image->get_width() != target.width || depth.image->get_height() != target.height)
            {
                if (m_depth == &depth)
                {
                    encode(); // what waits is for the one there is now
                    m_depth = nullptr;
                }
                Vulkan::ImageCreateInfo info = Vulkan::ImageCreateInfo::render_target(target.width, target.height, VK_FORMAT_D32_SFLOAT);
                info.samples = static_cast<VkSampleCountFlagBits>(m_samples);
                depth.image = m_device->create_image(info);
                depth.columns = target.columns;
                depth.blank = true;
            }
            return depth;
        }

        Texture *textureAt(const NativeMemory::Place &where, uint64_t tex0)
        {
            for (const auto &[page, target] : m_targets)
                if (where.base > page * 32u && where.base < page * 32u + target.columns * 14u * 32u && NativeMemory::entriesOf(where.format) == 0u && m_memory.newest(where) <= target.written)
                    note("reads from the middle of a picture");
            constexpr uint64_t kPlace = 0x3FFFFFFFFull | 15ull << 51u | 31ull << 56u; // not TCC, TFX, CBP nor CLD
            const uint64_t texa = m_reg[kTexa];
            const uint32_t format = static_cast<uint32_t>(tex0 >> 20u) & 0x3Fu;
            const bool palette = NativeMemory::entriesOf(format) != 0u;
            const uint64_t place = (tex0 & (palette ? kPlace : 0x3FFFFFFFFull)) ^ (texa * 0x9E3779B97F4A7C15ull);
            ++m_counters.lookups;
            const uint32_t written = m_memory.newest(where);
            const uint64_t colours = palette ? m_memory.paletteHash(tex0) : 0u;
            Seen &seen = m_seen[place];
            if (seen.texture != nullptr && seen.written == written && seen.palette == colours)
            {
                seen.texture->used = m_counters.pictures;
                return seen.texture;
            }
            const uint64_t hash = m_memory.hash(where, texa) ^ colours * 0xD6E8FEB86659FD93ull;
            Texture &texture = m_textures[hash];
            if (!texture.image)
                make(texture, hash, where, tex0, texa);
            texture.used = m_counters.pictures;
            seen = {written, colours, &texture};
            return &texture;
        }

        // The colours of TEX0's palette, in a row.
        const Vulkan::ImageView &paletteAt(uint64_t tex0)
        {
            const uint64_t texa = m_reg[kTexa];
            Vulkan::ImageHandle &image = m_palettes[m_memory.paletteHash(tex0) ^ (texa * 0x9E3779B97F4A7C15ull)];
            if (!image)
            {
                const std::array<uint32_t, 256> colours = m_memory.paletteOf(tex0, texa);
                const Vulkan::ImageInitialData initial = {colours.data(), 0u, 0u};
                image = m_device->create_image(Vulkan::ImageCreateInfo::immutable_2d_image(256u, 1u, VK_FORMAT_R8G8B8A8_UNORM), &initial);
            }
            return image->get_view();
        }

        // PS2X_GS_TEXTURES=<folder> keeps there each texture of the game, as a TGA that is called as the hash of what it holds.
        void writeDown(uint64_t hash, uint32_t columns, uint32_t rows) const
        {
            static const char *const s_folder = std::getenv("PS2X_GS_TEXTURES");
            if (s_folder == nullptr)
                return;
            char name[64];
            std::snprintf(name, sizeof(name), "/%016llx_%ux%u.tga", static_cast<unsigned long long>(hash), columns, rows);
            std::FILE *const file = std::fopen((s_folder + std::string(name)).c_str(), "wb");
            if (file == nullptr)
                return;
            const uint8_t head[18] = {0u, 0u, 2u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, static_cast<uint8_t>(columns), static_cast<uint8_t>(columns >> 8u),
                                      static_cast<uint8_t>(rows), static_cast<uint8_t>(rows >> 8u), 32u, 0x28u};
            std::fwrite(head, 1u, sizeof(head), file);
            for (const uint32_t texel : m_texels)
            {
                const uint32_t turned = (texel & 0xFF00u) | (texel & 0xFFu) << 16u | (texel >> 16u & 0xFFu) | std::min((texel >> 24u) * 2u, 255u) << 24u;
                std::fwrite(&turned, 4u, 1u, file);
            }
            std::fclose(file);
        }

        void make(Texture &texture, uint64_t hash, const NativeMemory::Place &where, uint64_t tex0, uint64_t texa)
        {
            uint32_t columns = where.columns, rows = where.rows;
            if (const auto other = m_pictures.find(hash); other != m_pictures.end())
            {
                columns = other->second.width;
                rows = other->second.height;
                m_texels = other->second.texels;
            }
            else
            {
                m_memory.decode(where, tex0, texa, m_texels);
                writeDown(hash, columns, rows);
            }
            const size_t whole = m_texels.size();
            texture.hash = hash;
            texture.leastAlpha = 255u;
            texture.mostAlpha = 0u;
            for (const uint32_t texel : m_texels)
            {
                texture.leastAlpha = std::min(texture.leastAlpha, static_cast<uint8_t>(texel >> 24u));
                texture.mostAlpha = std::max(texture.mostAlpha, static_cast<uint8_t>(texel >> 24u));
            }
            // The smaller sizes, for what is far: the game has few or none, and the television hid it.
            Vulkan::ImageCreateInfo info = Vulkan::ImageCreateInfo::immutable_2d_image(columns, rows, VK_FORMAT_R8G8B8A8_UNORM);
            std::array<Vulkan::ImageInitialData, 12> initial = {};
            std::array<size_t, 12> starts = {};
            const bool aPicture = columns >= 512u; // a film: nobody looks at it from afar, and there is another in no time
            const uint32_t levels = aPicture ? 1u : SharpArt::addSmaller(m_texels, columns, rows, starts);
            keepCoverage(whole, starts, levels);
            for (uint32_t i = 0u; i < levels; ++i)
                initial[i] = {m_texels.data() + starts[i], 0u, 0u};
            info.levels = levels;
            texture.image = m_device->create_image(info, initial.data());
            ++m_counters.texturesMade;
        }

        // Leaves and fences are textures of which the alpha test lets a part through. The average of what is there and what is not is less than
        // it asks for, and trees would lose their leaves with the distance: each smaller size gets as much alpha as it needs to cover as
        // much as the first.
        void keepCoverage(size_t texels, const std::array<size_t, 12> &starts, uint32_t levels)
        {
            constexpr uint32_t kEnough = 90u; // between the 64 and the 100 that games ask for
            const auto alphaOf = [this](size_t at) { return m_texels[at] >> 24u; };
            size_t covered = 0u, between = 0u;
            uint32_t most = 128u;
            for (size_t i = 0u; i < texels; ++i)
            {
                covered += alphaOf(i) >= kEnough ? 1u : 0u;
                between += alphaOf(i) > 16u && alphaOf(i) < 112u ? 1u : 0u;
                most = std::max(most, alphaOf(i));
            }
            if (covered == 0u || covered == texels || between * 3u > texels) // all alike, or smoke and glass, which have it by degrees
                return;
            for (uint32_t level = 1u; level < levels; ++level)
            {
                const size_t from = starts[level], to = level + 1u < levels ? starts[level + 1u] : m_texels.size();
                float low = 1.0f, high = 4.0f;
                for (int step = 0; step < 8; ++step)
                {
                    const float middle = (low + high) * 0.5f;
                    size_t now = 0u;
                    for (size_t i = from; i < to; ++i)
                        now += static_cast<float>(alphaOf(i)) * middle >= static_cast<float>(kEnough) ? 1u : 0u;
                    (now * texels < covered * (to - from) ? low : high) = middle;
                }
                for (size_t i = from; i < to; ++i)
                    m_texels[i] = (m_texels[i] & 0xFFFFFFu) | static_cast<uint32_t>(std::min(static_cast<float>(alphaOf(i)) * high, static_cast<float>(most))) << 24u;
            }
        }

        // Between two pictures: what has not been used for a while goes, films first.
        void forget()
        {
            takeArt();
            if (m_palettes.size() > 64u)
                m_palettes.clear();
            const uint64_t now = m_counters.pictures;
            if (now % 64u != 0u)
                return;
            const bool many = m_textures.size() > 4096u;
            const size_t gone = std::erase_if(m_textures, [&](const auto &entry) { return entry.second.used + (entry.second.image->get_width() >= 512u ? 8u : many ? 600u : 36000u) < now; });
            if (gone != 0u)
                m_seen.clear();
            for (auto at = m_targets.begin(); at != m_targets.end();)
                at = &at->second != m_target && at->second.used + 600u < now ? m_targets.erase(at) : std::next(at);
        }

        // The game wants to look at what was drawn: it goes to the GS's memory, at the console's size.
        void bringBack(Target &target)
        {
            encode();
            resolve(target);
            NativeMemory::Place place = target.place();
            Vulkan::ImageCreateInfo info = Vulkan::ImageCreateInfo::immutable_2d_image(place.columns, place.rows, VK_FORMAT_R8G8B8A8_UNORM);
            info.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
            info.initial_layout = VK_IMAGE_LAYOUT_UNDEFINED;
            const Vulkan::ImageHandle image = m_device->create_image(info);
            Vulkan::BufferCreateInfo host = {};
            host.size = static_cast<VkDeviceSize>(place.columns) * place.rows * 4u;
            host.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
            host.domain = Vulkan::BufferDomain::CachedHost;
            const Vulkan::BufferHandle buffer = m_device->create_buffer(host);
            const uint32_t level = target.plain->get_create_info().levels > 1u && target.width >= place.columns * 2u ? 1u : 0u;
            Vulkan::CommandBuffer &list = commands();
            list.image_barrier(*target.plain, VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, 0u,
                               VK_PIPELINE_STAGE_2_BLIT_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
            list.image_barrier(*image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_NONE, 0u, VK_PIPELINE_STAGE_2_BLIT_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
            list.blit_image(*image, *target.plain, {}, {static_cast<int32_t>(place.columns), static_cast<int32_t>(place.rows), 1}, {},
                            {static_cast<int32_t>(target.width >> level), static_cast<int32_t>(target.height >> level), 1}, 0u, level);
            list.image_barrier(*target.plain, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_BLIT_BIT, 0u,
                               VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
            list.image_barrier(*image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_2_BLIT_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                               VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
            list.copy_image_to_buffer(*buffer, *image, 0u, {}, {place.columns, place.rows, 1u}, 0u, 0u, {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u});
            list.barrier(VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_READ_BIT);
            Vulkan::Fence fence;
            submit(&fence);
            fence->wait();
            m_memory.put(place, static_cast<const uint8_t *>(m_device->map_host_buffer(*buffer, Vulkan::MEMORY_ACCESS_READ_BIT)));
            m_device->unmap_host_buffer(*buffer, Vulkan::MEMORY_ACCESS_READ_BIT);
            target.written = m_memory.generation();
            target.kept = true; // a photograph is asked for row by row
            ++m_counters.broughtBack;
        }

        // The game wrote over the picture's memory with a transfer, as films do: that goes under what is drawn next.
        void paintFromMemory(Target &target, uint32_t format)
        {
            NativeMemory::Place place = target.place();
            place.format = format;
            const uint64_t opaque = 0x8000000080ull; // TEXA
            const uint64_t hash = m_memory.hash(place, opaque);
            Texture &texture = m_textures[hash];
            if (!texture.image)
                make(texture, hash, place, 0u, opaque);
            texture.used = m_counters.pictures;
            target.written = m_memory.generation();
            Draw draw;
            std::memset(static_cast<void *>(&draw.state), 0, sizeof(draw.state));
            State &state = draw.state;
            state.push.scale[0] = state.push.scale[1] = 2.0f / 65535.0f;
            state.push.offset[0] = state.push.offset[1] = -1.0f;
            state.push.texScale[0] = state.push.texScale[1] = 1.0f;
            state.push.blend[1] = 1.0f;
            state.push.flags = 1u | 4u; // as the texture is
            state.push.fog[3] = 1.0f / 16777216.0f;
            state.view = &texture.image->get_view();
            state.scissor = {{0, 0}, {target.width, target.height}};
            state.sampler = 7u;
            state.depthTest = state.alphaTest = 1u;
            state.colourMask = 15u;
            state.textured = state.textureAlpha = 1u;
            state.how = 1u;
            state.mostAlpha = 255u;
            draw.first = static_cast<uint32_t>(m_indices.size());
            draw.count = 6u;
            const uint32_t first = static_cast<uint32_t>(m_vertices.size());
            for (uint32_t i = 0u; i < 4u; ++i)
                m_vertices.push_back({static_cast<uint16_t>((i & 1u) * 65535u), static_cast<uint16_t>((i >> 1u) * 65535u), 0u, 0x80808080u, static_cast<float>(i & 1u), static_cast<float>(i >> 1u), 1.0f});
            for (const uint32_t corner : {0u, 1u, 2u, 1u, 2u, 3u})
                m_indices.push_back(first + corner);
            m_draws.push_back(draw);
        }

        // Hands over what has been gathered for the current picture.
        // Where so many bytes can go for the card to read them. Granite has blocks of a few kilobytes for this, and asks the driver for memory
        // whenever something does not fit in one, as nothing here does.
        VkDeviceSize makeRoom(VkDeviceSize bytes)
        {
            Room &room = m_rooms[m_room];
            if (room.used + bytes > room.size)
            {
                Vulkan::BufferCreateInfo info = {};
                info.domain = Vulkan::BufferDomain::LinkedDeviceHost;
                info.size = std::max({VkDeviceSize{4u << 20u}, room.size * 2u, std::bit_ceil(bytes)});
                info.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT;
                room.buffer = m_device->create_buffer(info); // the one before lasts until the card is done with it
                room.at = static_cast<uint8_t *>(m_device->map_host_buffer(*room.buffer, Vulkan::MEMORY_ACCESS_WRITE_BIT));
                room.size = info.size;
                room.used = 0u;
            }
            return std::exchange(room.used, room.used + ((bytes + 63u) & ~VkDeviceSize{63u}));
        }

        // To draw on `colour` and against `depth`, if there is one. Those just made have nothing yet and come from another list of work.
        void beginPass(Vulkan::CommandBuffer &list, const Vulkan::Image &colour, bool colourBlank, const Vulkan::Image *depth, bool depthBlank, uint32_t samples)
        {
            const bool fresh = colourBlank || depthBlank;
            list.barrier(fresh ? VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT : VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
                         fresh ? VK_ACCESS_2_MEMORY_WRITE_BIT : VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                         VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
                         VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
            Vulkan::RenderPassInfo pass = {};
            pass.num_color_attachments = 1u;
            pass.color_attachments[0] = &colour.get_view();
            pass.store_attachments = 1u;
            (colourBlank ? pass.clear_attachments : pass.load_attachments) = 1u;
            if (depth != nullptr)
            {
                pass.depth_stencil = &depth->get_view();
                pass.op_flags = Vulkan::RENDER_PASS_OP_STORE_DEPTH_STENCIL_BIT |
                                (depthBlank ? Vulkan::RENDER_PASS_OP_CLEAR_DEPTH_STENCIL_BIT : Vulkan::RENDER_PASS_OP_LOAD_DEPTH_STENCIL_BIT);
            }
            Vulkan::RenderPassInfo::Subpass whole = {};
            whole.num_color_attachments = 1u;
            whole.depth_stencil_mode = depth != nullptr ? Vulkan::RenderPassInfo::DepthStencil::ReadWrite : Vulkan::RenderPassInfo::DepthStencil::None;
            if (saysShape(samples))
            {
                pass.subpasses = &whole;
                pass.num_subpasses = 1u;
            }
            list.begin_render_pass(pass);
            list.set_opaque_state();
            list.set_primitive_topology(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
            list.set_cull_mode(VK_CULL_MODE_NONE);
            list.set_vertex_attrib(0u, 0u, VK_FORMAT_R16G16_UINT, offsetof(Vertex, x));
            list.set_vertex_attrib(1u, 0u, VK_FORMAT_R32_UINT, offsetof(Vertex, depthFog));
            list.set_vertex_attrib(2u, 0u, VK_FORMAT_R8G8B8A8_UNORM, offsetof(Vertex, colour));
            list.set_vertex_attrib(3u, 0u, VK_FORMAT_R32G32B32_SFLOAT, offsetof(Vertex, s));
            list.set_specialization_constant_mask(3u);
        }

        // A way of drawing in one number: all that the driver compiles a program for, besides what the target is. What makes no difference
        // (how it would blend if it did, how it would compare) is always the same in it.
        static constexpr uint32_t kBlends = 3u; // 0 no, 1 both together, 2 this less what there was, 3 what there was less this
        static constexpr uint32_t kColoursShift = 2u, kDepthWrite = 1u << 6u, kDepthTestShift = 7u, kEachSample = 1u << 9u, kTextured = 1u << 10u, kTested = 1u << 11u, kWithDepth = 1u << 12u, kSamplesShift = 13u, kThroughPalette = 1u << 16u;
        static constexpr uint32_t kWays = 1u << 17u;

        void setWay(Vulkan::CommandBuffer &list, uint32_t way)
        {
            const uint32_t blend = way & kBlends, depthTest = way >> kDepthTestShift & 3u;
            list.set_blend_enable(blend != 0u);
            list.set_blend_factors(VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_SRC1_COLOR, VK_BLEND_FACTOR_ZERO);
            list.set_blend_op(blend == 2u ? VK_BLEND_OP_SUBTRACT : blend == 3u ? VK_BLEND_OP_REVERSE_SUBTRACT : VK_BLEND_OP_ADD, VK_BLEND_OP_ADD);
            list.set_color_write_mask(way >> kColoursShift & 15u);
            list.set_depth_test(depthTest != 0u, (way & kDepthWrite) != 0u);
            list.set_depth_compare(depthTest == 2u ? VK_COMPARE_OP_GREATER_OR_EQUAL : depthTest == 3u ? VK_COMPARE_OP_GREATER : VK_COMPARE_OP_ALWAYS);
            const bool eachSample = (way & kEachSample) != 0u;
            list.set_program((way & kThroughPalette) != 0u ? m_paletteProgram : eachSample ? m_sampleProgram : m_program);
            list.set_multisample_state(false, false, eachSample);
            list.set_specialization_constant(0u, (way & kTextured) != 0u);
            list.set_specialization_constant(1u, (way & kTested) != 0u);
        }

        // True the first time.
        bool use(uint32_t way)
        {
            if (m_used[way])
                return false;
            m_used[way] = true;
            const std::lock_guard<std::mutex> lock(m_waysMutex);
            m_ways.insert(way);
            return true;
        }

        void encode()
        {
            if (!m_draws.empty() && m_draws.back().count == 0u)
                m_draws.pop_back();
            if (m_draws.empty())
            {
                keepQueue();
                m_dirty = true;
                return;
            }
            Vulkan::CommandBuffer &list = commands();
            Target &target = *m_target;
            ++m_counters.passes;

            beginPass(list, *target.image, std::exchange(target.blank, false), m_depth != nullptr ? m_depth->image.get() : nullptr,
                      m_depth != nullptr && std::exchange(m_depth->blank, false), target.samples);

            const size_t vertices = m_vertices.size() * sizeof(Vertex), indices = m_indices.size() * sizeof(uint32_t);
            const VkDeviceSize first = makeRoom(vertices + indices);
            Room &room = m_rooms[m_room];
            std::memcpy(room.at + first, m_vertices.data(), vertices);
            std::memcpy(room.at + first + vertices, m_indices.data(), indices);
            list.set_vertex_binding(0u, *room.buffer, first, sizeof(Vertex));
            list.set_index_buffer(*room.buffer, first + vertices, VK_INDEX_TYPE_UINT32);
            for (const Draw &draw : m_draws)
                execute(list, draw);
            list.end_render_pass();
            target.changed = true;
            target.kept = false;
            target.written = m_memory.generation();
            target.used = m_counters.pictures;
            m_draws.clear();
            m_indices.clear();
            keepQueue();
            m_dirty = true;
        }

        void execute(Vulkan::CommandBuffer &list, const Draw &draw)
        {
            const State &state = draw.state;
            if (draw.count == 0u || state.scissor.extent.width == 0u || state.scissor.extent.height == 0u)
                return;
            m_counters.triangles += draw.count / 3u;
            // Between what values the alpha of what is drawn can be
            float least = draw.leastAlpha, most = draw.mostAlpha;
            if (state.textured != 0u && state.textureAlpha != 0u)
            {
                switch (state.how)
                {
                case 0u: least = std::floor(least * state.leastAlpha / 128.0f), most = std::min(most * state.mostAlpha / 128.0f, 255.0f); break;
                case 2u: least = std::min(least + state.leastAlpha, 255.0f), most = std::min(most + state.mostAlpha, 255.0f); break;
                default: least = state.leastAlpha, most = state.mostAlpha; break;
                }
            }
            // How many of its points can pass the test
            const float reference = state.push.reference;
            bool some = true, all = false;
            switch (state.alphaTest)
            {
            case 0u: some = false; break;
            case 1u: all = true; break;
            case 2u: some = least < reference, all = most < reference; break;
            case 3u: some = least <= reference, all = most <= reference; break;
            case 4u: some = least <= reference && most >= reference, all = least == reference && most == reference; break;
            case 5u: some = most >= reference, all = least >= reference; break;
            case 6u: some = most > reference, all = least > reference; break;
            default: some = !(least == reference && most == reference), all = most < reference || least > reference; break;
            }
            // What fails may only lose its depth. When there is none to write all is drawn alike, and in its order: letters have their shadow
            // in the same draw.
            if (state.depthWrite == 0u && (state.alphaFails == 1u || (state.alphaFails == 3u && (state.colourMask & 8u) == 0u)))
                some = all = true;
            if (some)
                pass(list, draw, all ? 0u : 1u, state.colourMask, state.depthWrite != 0u, least, most);
            if (!all && state.alphaFails != 0u)
            {
                const uint32_t colours = state.alphaFails == 2u ? 0u : state.alphaFails == 3u ? state.colourMask & 7u : state.colourMask;
                const bool depth = state.alphaFails == 2u && state.depthWrite != 0u;
                if (colours != 0u || depth)
                    pass(list, draw, some ? 2u : 0u, colours, depth, least, most);
            }
        }

        // `tested`: 0 without the alpha test, 1 what passes it, 2 what does not.
        void pass(Vulkan::CommandBuffer &list, const Draw &draw, uint32_t tested, uint32_t colours, bool depthWrite, float least, float most)
        {
            const State &state = draw.state;
            Push push = state.push;
            push.flags |= static_cast<uint32_t>(state.alphaTest) << 8u | (tested == 2u ? 64u : 0u);
            // The GS can add or take away either side; which of them depends on k, that goes from one of these to the other.
            const float from = push.fix >= 0.0f ? push.fix : least / 128.0f, to = push.fix >= 0.0f ? push.fix : most / 128.0f, middle = (from + to) * 0.5f;
            const float source = push.blend[0] * middle + push.blend[1], kept = push.blend[2] * middle + push.blend[3];
            const bool replaces = std::max(std::abs(push.blend[2] * from + push.blend[3]), std::abs(push.blend[2] * to + push.blend[3])) < 1.0f / 512.0f && source >= 0.0f;
            uint32_t way = !replaces && state.blended != 0u ? (source >= 0.0f ? (kept >= 0.0f ? 1u : 2u) : 3u) : 0u;
            way |= colours << kColoursShift | static_cast<uint32_t>(std::countr_zero(m_target->samples)) << kSamplesShift;
            if (m_depth != nullptr)
                way |= kWithDepth | (depthWrite ? kDepthWrite : 0u) | (depthWrite || state.depthTest != 1u ? std::max(state.depthTest & 3u, 1u) : 0u) << kDepthTestShift;
            // Only where what fails is not drawn at all: elsewhere it is blended, which is as smooth as it gets, and a turn for each sample costs.
            const bool eachSample = tested != 0u && state.alphaFails == 0u && state.textured != 0u && m_target->samples != 1u && state.palette == nullptr;
            way |= (eachSample ? kEachSample : 0u) | (state.textured != 0u ? kTextured : 0u) | (tested != 0u ? kTested : 0u) | (state.palette != nullptr ? kThroughPalette : 0u);
            setWay(list, way);
            list.set_scissor(state.scissor);
            list.set_texture(0u, 0u, *state.view, *m_samplers[state.sampler]);
            if (state.palette != nullptr)
                list.set_texture(0u, 1u, *state.palette, *m_samplers[3]);
            list.push_constants(&push, 0u, sizeof(push));
            ++m_counters.draws;
            if (!use(way))
            {
                list.draw_indexed(draw.count, 1u, draw.first);
                return;
            }
            const auto start = std::chrono::steady_clock::now();
            list.draw_indexed(draw.count, 1u, draw.first);
            if (const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count(); ms > 2.0)
                std::fprintf(stderr, "[native] a way of drawing that was not ready (%x) took %.1f ms\n", way, ms);
        }

        // The vertices that the next triangle of a strip still needs.
        void keepQueue()
        {
            Vertex kept[2] = {};
            for (uint32_t i = 0u; i < 2u; ++i)
                if (m_queue[i] < m_vertices.size())
                    kept[i] = m_vertices[m_queue[i]];
            m_vertices.assign(kept, kept + 2);
            m_queue[0] = 0u;
            m_queue[1] = 1u;
        }

        // The picture as it is now, with one sample for each point, to be read as a texture.
        void resolve(Target &target)
        {
            if (!target.changed)
                return;
            target.changed = false;
            ++m_counters.resolves;
            Vulkan::CommandBuffer &list = commands();
            if (target.samples == 1u)
            {
                list.image_barrier(*target.image, VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                                   VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
                list.image_barrier(*target.plain, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, 0u,
                                   VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
                list.copy_image(*target.plain, *target.image, {}, {}, {target.width, target.height, 1u}, {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u}, {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u});
                list.image_barrier(*target.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL, VK_PIPELINE_STAGE_2_COPY_BIT, 0u,
                                   VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
                finishPlain(list, target, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
                return;
            }
            list.image_barrier(*target.plain, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COPY_BIT, 0u,
                               VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
            list.barrier(VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                         VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
            Vulkan::RenderPassInfo pass = {};
            pass.num_color_attachments = 2u;
            pass.color_attachments[0] = &target.image->get_view();
            pass.color_attachments[1] = &target.plain->get_view();
            pass.load_attachments = 1u;
            pass.store_attachments = 3u;
            Vulkan::RenderPassInfo::Subpass subpass = {};
            subpass.num_color_attachments = 1u;
            subpass.color_attachments[0] = 0u;
            subpass.num_resolve_attachments = 1u;
            subpass.resolve_attachments[0] = 1u;
            subpass.depth_stencil_mode = saysShape(target.samples) ? Vulkan::RenderPassInfo::DepthStencil::None : Vulkan::RenderPassInfo::DepthStencil::ReadWrite;
            pass.subpasses = &subpass;
            pass.num_subpasses = 1u;
            list.begin_render_pass(pass);
            list.end_render_pass();
            finishPlain(list, target, VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
        }

        void finishPlain(Vulkan::CommandBuffer &list, Target &target, VkImageLayout layout, VkPipelineStageFlags2 stage, VkAccessFlags2 access)
        {
            if (target.plain->get_create_info().levels != 1u && m_shrinks)
            {
                list.barrier_prepare_generate_mipmap(*target.plain, layout, stage, access);
                list.generate_mipmap(*target.plain);
                list.image_barrier(*target.plain, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_BLIT_BIT, 0u,
                                   VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
                return;
            }
            list.image_barrier(*target.plain, layout, VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL, stage, access, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        }

        Vulkan::Device *m_device = nullptr;
        Listener *m_listener = nullptr;
        Vulkan::Program *m_program = nullptr, *m_sampleProgram = nullptr; // once for each point, and once for each of its samples
        Vulkan::Program *m_paletteProgram = nullptr;
        std::array<Vulkan::SamplerHandle, 8> m_samplers; // by their bits: clamp S, clamp T, linear
        Vulkan::ImageHandle m_white;
        Vulkan::CommandBufferHandle m_commands;
        Vulkan::QueryPoolHandle m_begin;
        std::vector<Interval> m_times;
        double m_seconds = 0.0;
        bool m_assumeDualSource = false;
        bool m_shrinks = true;

        NativeMemory m_memory;
        std::array<uint64_t, 0x63> m_reg{};
        float m_s = 0.0f, m_t = 0.0f, m_q = 1.0f, m_tagQ = 1.0f, m_u = 0.0f, m_v = 0.0f;
        uint32_t m_colour = 0u, m_fog = 0u;
        std::array<uint32_t, 2> m_queue{0u, 0u}; // of the vertices that wait for the next
        uint32_t m_queued = 0u;
        bool m_dirty = true;   // a register has changed since the state of the last draw was worked out
        bool m_nothing = true; // the current state draws nothing

        std::vector<Vertex> m_vertices;
        std::vector<uint32_t> m_indices;
        struct Room // for vertices and indices on their way to the card
        {
            Vulkan::BufferHandle buffer;
            uint8_t *at = nullptr;
            VkDeviceSize size = 0u, used = 0u;
            Vulkan::Fence free; // when the card has read it all
        };
        std::array<Room, 4> m_rooms;
        size_t m_room = 0u;
        std::vector<Draw> m_draws;
        Target *m_target = nullptr; // of m_draws
        Depth *m_depth = nullptr;
        std::map<uint32_t, Target> m_targets; // by their page
        std::map<uint32_t, Depth> m_depths;
        Lifted m_lifted;
        bool m_lifting = false; // whether what is being drawn is that, and how far it goes is still to be seen
        std::unordered_map<uint64_t, Vulkan::ImageHandle> m_palettes; // by what they hold
        ps2gs::TexturePictures m_pictures;
        SharpArt m_art;
        bool m_sharp = false;
        Texture *m_watched = nullptr; // the one of what is about to be drawn, while it is not known whether it lies flat
        NativeMemory::Place m_watchedPlace{};
        uint64_t m_watchedTex0 = 0u;
        std::unordered_map<uint64_t, Texture> m_textures; // by what they hold
        std::unordered_map<uint64_t, Seen> m_seen;        // by where they are
        std::vector<uint32_t> m_texels;
        uint32_t m_width = 0u, m_height = 0u, m_samples = 1u;
        Counters m_counters;
        std::set<std::string> m_odd;
        std::vector<bool> m_used = std::vector<bool>(kWays); // of the ways of drawing, in this run
        mutable std::mutex m_waysMutex;
        std::set<uint32_t> m_ways;
    };
}
