#ifndef PS2_SHARED_PICTURES_H
#define PS2_SHARED_PICTURES_H

#include "ps2_host_backend.h"
#include "runtime/gs/gs_gpu_renderer.h"

#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <type_traits>
#include <utility>
#include <vector>

#if defined(_WIN32)
extern "C"
{
    // As windows.h declares them; it cannot be included next to raylib.
    __declspec(dllimport) void *__stdcall GetModuleHandleA(const char *);
    __declspec(dllimport) void *__stdcall GetProcAddress(void *, const char *);
    __declspec(dllimport) int __stdcall CloseHandle(void *);
}
#endif

// The pictures of the GPU renderer as textures of the window, both on the same GPU. Without this each one goes down to the
// memory of the CPU and up again: at 2560x1792, more than two gigabytes a second and a good part of the GPU's time.
// PS2X_SHARED_PICTURES=0 leaves it out.
namespace ps2_host
{
    class SharedPictures
    {
    public:
        // Asks `renderer` for shared pictures if the window can use them. The window's OpenGL context has to be current.
        void start(ps2gs::GpuRenderer &renderer)
        {
#if defined(_WIN32)
            const char *setting = std::getenv("PS2X_SHARED_PICTURES");
            if ((setting != nullptr && setting[0] == '0') || !loadFunctions())
                return;
            m_active = renderer.setShared(true);
#else
            static_cast<void>(renderer);
#endif
        }

        // The picture for this refresh, or nullptr when there is none or they do not stay on the GPU. `each`: see GpuRenderer::takeShared.
        const Texture2D *update(ps2gs::GpuRenderer &renderer, int each)
        {
#if defined(_WIN32)
            if (!m_active)
                return nullptr;
            giveBack(renderer);
            ps2gs::SharedPicture picture;
            if (!renderer.takeShared(picture, each) || picture.slot >= m_slots.size())
                return m_shown >= 0 ? &m_slots[static_cast<size_t>(m_shown)].texture : nullptr;
            Slot &slot = m_slots[picture.slot];
            if (picture.memory != nullptr)
            {
                const bool ready = open(slot, picture);
                CloseHandle(picture.memory); // OpenGL keeps a reference of its own
                if (!ready)
                {
                    std::fprintf(stderr, "[shared-pictures] OpenGL cannot use them; going through the CPU\n");
                    m_active = false;
                    renderer.setShared(false);
                    return nullptr;
                }
            }
            const int at = static_cast<int>(picture.slot);
            if (m_shown >= 0 && m_shown != at)
                m_leaving.emplace_back(static_cast<uint32_t>(m_shown), m_gl.fenceSync(kSyncGpuCommandsComplete, 0u));
            m_shown = at;
            if (m_number != picture.tick)
                m_newAt = GetTime();
            m_number = picture.tick;
            m_flips = picture.flips;
            m_drawnAt = picture.drawnAt;
            return &slot.texture;
#else
            static_cast<void>(renderer);
            return nullptr;
#endif
        }

        // It changes when there may be something else in the picture, and flips() when the game has put a new one up.
        uint64_t number() const { return m_number; }
        uint64_t flips() const { return m_flips; }
        // Seconds since the number changed.
        double sinceNew() const { return GetTime() - m_newAt; }

        // After each turn of the window. OpenGL lets it get two or three refreshes ahead of the monitor, all of them delay between the hand
        // and the screen, and none of their pictures can be drawn on again: here it waits until the GPU is done with the turn before this
        // one. Returns how long ago the picture of that turn had been drawn, in seconds, or less than 0 when there is nothing to say.
        double endTurn()
        {
#if defined(_WIN32)
            if (!m_active)
                return -1.0;
            static const size_t s_ahead = []
            {
                const char *text = std::getenv("PS2X_WINDOW_AHEAD"); // turns; 9 leaves it to OpenGL
                return text != nullptr ? static_cast<size_t>(std::atoi(text)) : size_t{1};
            }();
            m_turns.push_back({m_gl.fenceSync(kSyncGpuCommandsComplete, 0u), m_drawnAt});
            double age = -1.0;
            while (!m_turns.empty())
            {
                const Turn turn = m_turns.front();
                constexpr unsigned int kFlush = 1u;
                constexpr uint64_t kLongest = 50000000u; // nanoseconds
                const bool wait = m_turns.size() > s_ahead;
                const bool done = m_gl.clientWaitSync(turn.done, kFlush, wait ? kLongest : 0u) != kTimeoutExpired;
                if (!done && !wait)
                    break;
                m_turns.erase(m_turns.begin());
                if (done && turn.drawnAt != 0)
                    age = static_cast<double>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count() - turn.drawnAt) / 1.0e9;
                m_gl.deleteSync(turn.done);
            }
            return age;
#else
            return -1.0;
#endif
        }

        // Before the window closes, with its context still current.
        void stop()
        {
#if defined(_WIN32)
            for (Slot &slot : m_slots)
                drop(slot);
            m_active = false;
            m_shown = -1;
#endif
        }

    private:
        struct Slot
        {
            Texture2D texture{};
            unsigned int memory = 0u;
        };

#if defined(_WIN32)
        static constexpr unsigned int kTexture2D = 0x0DE1u, kRgba8 = 0x8058u, kOpaqueWin32 = 0x9587u, kDedicatedMemory = 0x9581u,
                                      kNumDevices = 0x9596u, kDeviceUuid = 0x9597u, kSyncGpuCommandsComplete = 0x9117u, kTimeoutExpired = 0x911Bu;

        struct Functions
        {
            void(__stdcall *genTextures)(int, unsigned int *);
            void(__stdcall *deleteTextures)(int, const unsigned int *);
            void(__stdcall *bindTexture)(unsigned int, unsigned int);
            unsigned int(__stdcall *getError)();
            void(__stdcall *getIntegerv)(unsigned int, int *);
            void(__stdcall *createMemoryObjects)(int, unsigned int *);
            void(__stdcall *deleteMemoryObjects)(int, const unsigned int *);
            void(__stdcall *memoryObjectParameteriv)(unsigned int, unsigned int, const int *);
            void(__stdcall *importMemoryWin32Handle)(unsigned int, uint64_t, unsigned int, void *);
            void(__stdcall *texStorageMem2D)(unsigned int, int, unsigned int, int, int, unsigned int, uint64_t);
            void(__stdcall *getUnsignedBytei_v)(unsigned int, unsigned int, unsigned char *);
            void *(__stdcall *fenceSync)(unsigned int, unsigned int);
            unsigned int(__stdcall *clientWaitSync)(void *, unsigned int, uint64_t);
            void(__stdcall *deleteSync)(void *);
        };

        bool loadFunctions()
        {
            void *const library = GetModuleHandleA("opengl32.dll");
            if (library == nullptr)
                return false;
            using Lookup = void *(__stdcall *)(const char *);
            const auto extension = reinterpret_cast<Lookup>(GetProcAddress(library, "wglGetProcAddress"));
            bool all = extension != nullptr;
            const auto load = [&](auto &function, const char *name)
            {
                void *found = all ? GetProcAddress(library, name) : nullptr; // the ones of OpenGL 1.1
                if (found == nullptr && all)
                    found = extension(name);
                all = all && found != nullptr;
                function = reinterpret_cast<std::remove_reference_t<decltype(function)>>(found);
            };
            load(m_gl.genTextures, "glGenTextures");
            load(m_gl.deleteTextures, "glDeleteTextures");
            load(m_gl.bindTexture, "glBindTexture");
            load(m_gl.getError, "glGetError");
            load(m_gl.getIntegerv, "glGetIntegerv");
            load(m_gl.createMemoryObjects, "glCreateMemoryObjectsEXT");
            load(m_gl.deleteMemoryObjects, "glDeleteMemoryObjectsEXT");
            load(m_gl.memoryObjectParameteriv, "glMemoryObjectParameterivEXT");
            load(m_gl.importMemoryWin32Handle, "glImportMemoryWin32HandleEXT");
            load(m_gl.texStorageMem2D, "glTexStorageMem2DEXT");
            load(m_gl.getUnsignedBytei_v, "glGetUnsignedBytei_vEXT");
            load(m_gl.fenceSync, "glFenceSync");
            load(m_gl.clientWaitSync, "glClientWaitSync");
            load(m_gl.deleteSync, "glDeleteSync");
            return all;
        }

        // Whether the window is drawn by the GPU that has the picture: a laptop may have one of each.
        bool sameDevice(const std::array<uint8_t, 16> &device) const
        {
            int count = 0;
            m_gl.getIntegerv(kNumDevices, &count);
            for (int i = 0; i < count; ++i)
            {
                std::array<unsigned char, 16> uuid{};
                m_gl.getUnsignedBytei_v(kDeviceUuid, static_cast<unsigned int>(i), uuid.data());
                if (std::memcmp(uuid.data(), device.data(), uuid.size()) == 0)
                    return true;
            }
            return false;
        }

        bool open(Slot &slot, const ps2gs::SharedPicture &picture)
        {
            drop(slot);
            while (m_gl.getError() != 0u) // whatever was there is not about this
            {
            }
            if (!sameDevice(picture.device))
                return false;
            const int dedicated = 1, width = static_cast<int>(picture.width), height = static_cast<int>(picture.height);
            m_gl.createMemoryObjects(1, &slot.memory);
            m_gl.memoryObjectParameteriv(slot.memory, kDedicatedMemory, &dedicated);
            m_gl.importMemoryWin32Handle(slot.memory, picture.bytes, kOpaqueWin32, picture.memory);
            unsigned int id = 0u;
            m_gl.genTextures(1, &id);
            m_gl.bindTexture(kTexture2D, id);
            m_gl.texStorageMem2D(kTexture2D, 1, kRgba8, width, height, slot.memory, 0u);
            m_gl.bindTexture(kTexture2D, 0u);
            slot.texture = Texture2D{id, width, height, 1, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8};
            if (m_gl.getError() != 0u)
            {
                drop(slot);
                return false;
            }
            SetTextureFilter(slot.texture, TEXTURE_FILTER_BILINEAR);
            SetTextureWrap(slot.texture, TEXTURE_WRAP_CLAMP);
            return true;
        }

        void drop(Slot &slot)
        {
            if (slot.texture.id != 0u)
                m_gl.deleteTextures(1, &slot.texture.id);
            if (slot.memory != 0u)
                m_gl.deleteMemoryObjects(1, &slot.memory);
            slot = {};
        }

        // The pictures that the GPU has finished showing can be drawn again.
        void giveBack(ps2gs::GpuRenderer &renderer)
        {
            for (size_t i = 0u; i < m_leaving.size();)
            {
                if (m_gl.clientWaitSync(m_leaving[i].second, 0u, 0u) == kTimeoutExpired)
                {
                    ++i;
                    continue;
                }
                m_gl.deleteSync(m_leaving[i].second);
                renderer.releaseShared(m_leaving[i].first);
                m_leaving.erase(m_leaving.begin() + static_cast<std::ptrdiff_t>(i));
            }
        }

        Functions m_gl{};
        std::vector<std::pair<uint32_t, void *>> m_leaving; // slots, and when their last use ends
        struct Turn
        {
            void *done;
            int64_t drawnAt; // see SharedPicture
        };
        std::vector<Turn> m_turns; // of the window, that the GPU may not have finished
        int64_t m_drawnAt = 0;
#endif
        std::array<Slot, 8> m_slots{};
        int m_shown = -1;
        uint64_t m_number = 0u, m_flips = 0u;
        double m_newAt = -1.0;
        bool m_active = false;
    };
}

#endif // PS2_SHARED_PICTURES_H
