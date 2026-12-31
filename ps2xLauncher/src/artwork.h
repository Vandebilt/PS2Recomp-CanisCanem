#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

namespace launcher
{
    // A disc with the light on its tracks, worked out point by point: `side` pixels wide, blue first and with the colours already
    // multiplied by how much of the point it covers. tools/make_icon.py draws the same one for the icon.
    inline std::vector<uint32_t> drawDisc(int side, float radius)
    {
        std::vector<uint32_t> picture(static_cast<size_t>(side) * static_cast<size_t>(side));
        const float centre = static_cast<float>(side) / 2.0f;
        for (int y = 0; y < side; ++y)
        {
            for (int x = 0; x < side; ++x)
            {
                const float dx = static_cast<float>(x) + 0.5f - centre, dy = static_cast<float>(y) + 0.5f - centre;
                const float distance = std::sqrt(dx * dx + dy * dy), part = distance / radius, angle = std::atan2(dy, dx);
                const auto inside = [&](float limit) { return std::clamp((limit - part) * radius + 0.5f, 0.0f, 1.0f); };
                const auto ring = [&](float where, float width) { return std::clamp(1.0f - std::abs(part - where) * radius / width, 0.0f, 1.0f); };
                const float warm = std::pow(std::abs(std::cos(angle + 0.85f)), 14.0f), cool = std::pow(std::abs(std::cos(angle - 0.62f)), 26.0f), faint = std::pow(std::abs(std::cos(angle + 2.05f)), 60.0f);
                const float tracks = 1.0f + 0.05f * std::sin(part * 150.0f), depth = 0.55f + 0.45f * part;
                float colour[3] = {0.150f, 0.128f, 0.112f}; // blue, green, red
                const float lights[3][3] = {{0.20f, 0.56f, 0.86f}, {0.62f, 0.42f, 0.30f}, {0.34f, 0.34f, 0.34f}};
                for (int c = 0; c < 3; ++c)
                    colour[c] = (colour[c] + warm * 0.62f * lights[0][c] + cool * 0.55f * lights[1][c] + faint * 0.5f * lights[2][c]) * tracks * depth;
                const float hub = inside(0.33f), edge = std::max({ring(0.995f, 1.4f), ring(0.33f, 1.2f), ring(0.20f, 1.0f) * 0.6f}) * 0.30f;
                for (float &c : colour)
                    c = c * (1.0f - 0.72f * hub) + 0.030f * hub + edge;
                const float cover = inside(1.0f) * (1.0f - inside(0.105f));
                const float shade = 0.55f * std::exp(-std::pow(std::max(part - 0.97f, 0.0f) / 0.07f, 2.0f)) * (1.0f - inside(1.0f));
                uint32_t pixel = static_cast<uint32_t>(std::lround(255.0f * std::min(cover + shade, 1.0f))) << 24;
                for (int c = 0; c < 3; ++c)
                    pixel |= static_cast<uint32_t>(std::lround(255.0f * std::clamp(colour[c], 0.0f, 1.0f) * cover)) << (8 * c);
                picture[static_cast<size_t>(y) * static_cast<size_t>(side) + static_cast<size_t>(x)] = pixel;
            }
        }
        return picture;
    }
}
