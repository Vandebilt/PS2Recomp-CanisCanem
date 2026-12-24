#ifndef PS2_SCENE_CAMERA_H
#define PS2_SCENE_CAMERA_H

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>

// From where the game draws each picture. Turning the camera moves the whole scene, and walking moves the ground, by laws that do not
// have to be guessed by comparing pictures: who wants to know how things move between two of them begins there (see Motion).
namespace ps2_host
{
    using Vector = std::array<float, 3>;
    using Matrix = std::array<float, 9>; // by columns, as OpenGL wants them

    inline float dot(const Vector &a, const Vector &b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }

    // As RenderWare keeps it: `right` points to the left of the picture.
    struct SceneCamera
    {
        Vector right{}, up{}, at{}, position{};
        std::array<float, 2> window{1.0f, 1.0f}; // half of what it sees across and down, one unit ahead
        float floor = 0.0f;                      // the height (z) of the ground around who it follows
        bool known = false;
    };

    // Which camera each picture on the screen was drawn from. The game works on a picture while the one before is shown, so that the
    // camera in its memory is usually not that of what is seen.
    class SceneCameras
    {
    public:
        // The game has finished a picture, which it will put up next; `pages` are those that the display shows meanwhile. This and
        // onVblank are for the thread of the game.
        void drawn(const SceneCamera &camera, uint32_t pages)
        {
            m_drawn[1] = m_drawn[0];
            m_drawn[0] = {camera, pages};
        }

        void onVblank(uint64_t tick, uint32_t pages)
        {
            if (pages != m_pages)
            {
                m_pages = pages;
                // Another picture is up. If those pages were there already when the last picture was finished, it is the one before.
                m_shown = m_drawn[0].pages == pages ? m_drawn[1].camera : m_drawn[0].camera;
            }
            const std::lock_guard<std::mutex> lock(m_mutex);
            m_ofTick[tick % m_ofTick.size()] = {tick, m_shown};
        }

        // The camera of what the screen showed at that vblank; not `known` if it was too long ago. For any thread.
        SceneCamera at(uint64_t tick) const
        {
            const std::lock_guard<std::mutex> lock(m_mutex);
            const OfTick &found = m_ofTick[tick % m_ofTick.size()];
            return found.tick == tick ? found.camera : SceneCamera{};
        }

    private:
        struct Drawn
        {
            SceneCamera camera;
            uint32_t pages = ~0u;
        };
        struct OfTick
        {
            uint64_t tick = 0u;
            SceneCamera camera;
        };

        std::array<Drawn, 2> m_drawn{};
        uint32_t m_pages = ~0u;
        SceneCamera m_shown;
        mutable std::mutex m_mutex;
        std::array<OfTick, 32> m_ofTick{};
    };

    inline SceneCameras &sceneCameras()
    {
        static SceneCameras cameras;
        return cameras;
    }

    // Takes a point (across, down, 1) of the picture seen from `now`, from 0 to 1, to where the same thing was in the one seen from
    // `before`: that is what comes out divided by its third component. For what is so far away that walking does not move it or, with
    // `ground`, for a level ground at the height now.floor (it says nothing of what is above the horizon, see groundward).
    inline Matrix sceneMove(const SceneCamera &now, const SceneCamera &before, bool ground)
    {
        const float below = now.floor - now.position[2];
        Matrix result{};
        for (size_t column = 0u; column < 3u; ++column)
        {
            // What this part of the point adds to its direction from `now`.
            Vector d{};
            for (size_t i = 0u; i < 3u; ++i)
            {
                const float across = now.window[0] * now.right[i], down = now.window[1] * now.up[i];
                d[i] = column == 0u ? -2.0f * across : column == 1u ? -2.0f * down : now.at[i] + across + down;
            }
            if (ground && std::abs(below) > 0.01f)
            {
                const float nearer = d[2] / below;
                for (size_t i = 0u; i < 3u; ++i)
                    d[i] += (now.position[i] - before.position[i]) * nearer;
            }
            const float ahead = dot(d, before.at);
            result[column * 3u] = 0.5f * ahead - 0.5f * dot(d, before.right) / before.window[0];
            result[column * 3u + 1u] = 0.5f * ahead - 0.5f * dot(d, before.up) / before.window[1];
            result[column * 3u + 2u] = ahead;
        }
        return result;
    }

    // Multiplied by a point (across, down, 1) of the picture: more than zero where it looks down, at the ground.
    inline Vector groundward(const SceneCamera &camera)
    {
        return {2.0f * camera.window[0] * camera.right[2], 2.0f * camera.window[1] * camera.up[2],
                -(camera.at[2] + camera.window[0] * camera.right[2] + camera.window[1] * camera.up[2])};
    }

    // Bully keeps a RenderWare camera inside its own (0x686D30), and who the player is at 0x6C8520.
    inline SceneCamera readBullyCamera(const uint8_t *ram)
    {
        constexpr uint32_t kCamera = 0x686DB0u, kPlayer = 0x6C8520u, kEnd = 0x02000000u - 0x100u;
        const auto read = [ram](uint32_t address, auto value) { return std::memcpy(&value, ram + address, sizeof(value)), value; };
        const auto isPlace = [](uint32_t address) { return address >= 0x00100000u && address < kEnd && (address & 3u) == 0u; };
        SceneCamera camera;
        const uint32_t device = read(kCamera, uint32_t{});
        const uint32_t frame = isPlace(device) ? read(device + 4u, uint32_t{}) : 0u;
        if (!isPlace(frame))
            return camera;
        camera.right = read(frame + 0x10u, Vector{});
        camera.up = read(frame + 0x20u, Vector{});
        camera.at = read(frame + 0x30u, Vector{});
        camera.position = read(frame + 0x40u, Vector{});
        camera.window = read(device + 0x68u, std::array<float, 2>{});
        const uint32_t player = read(kPlayer, uint32_t{});
        const uint32_t placed = isPlace(player) ? read(player + 20u, uint32_t{}) : 0u;
        const float height = isPlace(placed) ? read(placed + 56u, float{}) : isPlace(player) ? read(player + 12u, float{}) : camera.position[2] - 1.5f;
        camera.floor = height - 1.0f; // it is the middle of the player
        const auto straight = [](const Vector &a) { return std::abs(dot(a, a) - 1.0f) < 0.02f; };
        camera.known = straight(camera.right) && straight(camera.up) && straight(camera.at) && std::abs(dot(camera.right, camera.at)) < 0.02f && camera.window[0] > 0.05f &&
                       camera.window[0] < 5.0f && camera.window[1] > 0.05f && camera.window[1] < 5.0f;
        return camera;
    }
}

#endif // PS2_SCENE_CAMERA_H
