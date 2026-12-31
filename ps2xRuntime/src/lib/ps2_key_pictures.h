#ifndef PS2_KEY_PICTURES_H
#define PS2_KEY_PICTURES_H

#include "runtime/gs/gs_gpu_renderer.h"
#include "runtime/ps2_key_bindings.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <utility>
#include <vector>

// The keys of the keyboard and the buttons of the mouse as pictures, for a game that shows with a picture of its own which button of the
// console to press.
namespace ps2_host
{
    // How much of each point something covers.
    struct Cover
    {
        int width = 0, height = 0;
        std::vector<uint8_t> points;
    };
    using WriteName = std::function<Cover(const std::string &text, int height)>;

    // Draws within a square that goes from 0 to 1, over whatever there was.
    class KeyPainter
    {
    public:
        explicit KeyPainter(int size, WriteName write) : m_size(size), m_write(std::move(write)), m_points(static_cast<size_t>(size) * static_cast<size_t>(size)) {}

        static constexpr const char *kSpaceBar = "\xE2\x90\xA3"; // what is written for it, and drawn here

        // A key with its name, in this part of the square. One with a long name is not as tall.
        void key(float left, float top, float right, float bottom, const std::string &name)
        {
            const bool longName = letters(name) > 3u || name == kSpaceBar;
            if (longName)
            {
                const float less = (bottom - top) * 0.17f;
                top += less;
                bottom -= less;
            }
            const float wide = right - left, tall = bottom - top, round = std::min(wide, tall) * 0.2f, edge = std::min(wide, tall) * 0.07f, depth = tall * 0.1f;
            box(left, top, right, bottom, round, kInk);
            box(left + edge, top + edge, right - edge, bottom - edge, round - edge * 0.6f, kShade);
            box(left + edge, top + edge, right - edge, bottom - edge - depth, round - edge * 0.6f, kFace);
            // The arrows of a font are thin.
            if (name.size() == 3u && name[0] == '\xE2' && name[1] == '\x86' && static_cast<unsigned char>(name[2]) - 0x90u < 4u)
            {
                static constexpr float kTo[4][2] = {{-1.0f, 0.0f}, {0.0f, -1.0f}, {1.0f, 0.0f}, {0.0f, 1.0f}};
                const auto &to = kTo[static_cast<unsigned char>(name[2]) - 0x90u];
                fullArrow((left + right) * 0.5f, (top + bottom - depth) * 0.5f, std::min(wide, tall - depth) * 0.27f, to[0], to[1]);
            }
            else if (name == kSpaceBar)
            {
                const float x = (left + right) * 0.5f, y = (top + bottom - depth) * 0.5f, half = wide * 0.27f, thick = tall * 0.12f;
                for (const float end : {x - half, x + half - thick})
                    box(end, y - tall * 0.16f, end + thick, y + tall * 0.16f, 0.0f, kInk);
                box(x - half, y + tall * 0.16f - thick, x + half, y + tall * 0.16f, 0.0f, kInk);
            }
            else
                text(left + edge, top + edge, right - edge, bottom - edge - depth, name);
        }

        // The mouse, with what to press or to turn in another colour: a button (0 left, 1 right, 2 the wheel) or the wheel up (3) or down (4). With
        // another number, the arrows of moving it.
        void mouse(int what)
        {
            constexpr float kLeft = 0.2f, kRight = 0.8f, kTop = 0.04f, kBottom = 0.96f, kRound = 0.29f, kEdge = 0.055f, kButtons = 0.42f;
            box(kLeft, kTop, kRight, kBottom, kRound, kInk);
            box(kLeft + kEdge, kTop + kEdge, kRight - kEdge, kBottom - kEdge, kRound - kEdge, kFace);
            if (what == 0 || what == 1)
                paint(kMark, [&](float x, float y)
                      { return std::max({rounded(x, y, kLeft + kEdge, kTop + kEdge, kRight - kEdge, kBottom - kEdge, kRound - kEdge), what == 0 ? x - 0.5f : 0.5f - x, y - kButtons}); });
            box(0.5f - kEdge * 0.4f, kTop + kEdge, 0.5f + kEdge * 0.4f, kButtons, 0.0f, kInk);
            box(kLeft + kEdge * 0.5f, kButtons - kEdge * 0.4f, kRight - kEdge * 0.5f, kButtons + kEdge * 0.4f, 0.0f, kInk);
            box(0.415f, 0.14f, 0.585f, 0.4f, 0.085f, kInk);
            box(0.45f, 0.175f, 0.55f, 0.365f, 0.05f, what >= 2 && what <= 4 ? kMark : kFace);
            if (what == 3 || what == 4)
                arrow(0.5f, 0.68f, 0.15f, 0.0f, what == 3 ? -1.0f : 1.0f);
            else if (what > 4)
            {
                arrow(0.09f, 0.5f, 0.09f, -1.0f, 0.0f);
                arrow(0.91f, 0.5f, 0.09f, 1.0f, 0.0f);
            }
        }

        // The whole square within a texture of `columns` by `rows`, of which it takes the part from (`left`, `top`) to (`right`, `bottom`).
        ps2gs::TexturePicture within(float columns, float rows, float left, float top, float right, float bottom) const
        {
            const float scale = static_cast<float>(m_size) / std::max(right - left, bottom - top);
            ps2gs::TexturePicture picture;
            picture.width = static_cast<uint32_t>(std::lround(columns * scale));
            picture.height = static_cast<uint32_t>(std::lround(rows * scale));
            picture.texels.assign(static_cast<size_t>(picture.width) * picture.height, 0u);
            const int across = static_cast<int>(std::lround((left + right) * 0.5f * scale)) - m_size / 2, down = static_cast<int>(std::lround((top + bottom) * 0.5f * scale)) - m_size / 2;
            for (int y = 0; y < m_size; ++y)
            {
                for (int x = 0; x < m_size; ++x)
                {
                    const int toX = x + across, toY = y + down;
                    if (toX < 0 || toY < 0 || toX >= static_cast<int>(picture.width) || toY >= static_cast<int>(picture.height))
                        continue;
                    const Point &from = m_points[static_cast<size_t>(y) * static_cast<size_t>(m_size) + static_cast<size_t>(x)];
                    const auto whole = [](float value) { return static_cast<uint32_t>(std::lround(std::clamp(value, 0.0f, 1.0f) * 255.0f)); };
                    picture.texels[static_cast<size_t>(toY) * picture.width + static_cast<size_t>(toX)] =
                        whole(from.red) | whole(from.green) << 8u | whole(from.blue) << 16u | static_cast<uint32_t>(std::lround(from.cover * 128.0f)) << 24u;
                }
            }
            return picture;
        }

        static size_t letters(const std::string &text)
        {
            return static_cast<size_t>(std::count_if(text.begin(), text.end(), [](char c) { return (static_cast<unsigned char>(c) & 0xC0u) != 0x80u; }));
        }

    private:
        struct Colour
        {
            float red, green, blue;
        };
        struct Point
        {
            float red = 0.0f, green = 0.0f, blue = 0.0f, cover = 0.0f;
        };
        static constexpr Colour kInk{0.07f, 0.07f, 0.08f}, kFace{0.97f, 0.96f, 0.92f}, kShade{0.72f, 0.70f, 0.64f}, kMark{0.95f, 0.55f, 0.10f};

        // How far a point is from the edge of a box with round corners; less than 0 inside.
        static float rounded(float x, float y, float left, float top, float right, float bottom, float round)
        {
            const float fromX = std::abs(x - (left + right) * 0.5f) - (right - left) * 0.5f + round, fromY = std::abs(y - (top + bottom) * 0.5f) - (bottom - top) * 0.5f + round;
            return std::hypot(std::max(fromX, 0.0f), std::max(fromY, 0.0f)) + std::min(std::max(fromX, fromY), 0.0f) - round;
        }

        void over(Point &point, const Colour &colour, float cover)
        {
            const float all = cover + point.cover * (1.0f - cover);
            if (all <= 0.0f)
                return;
            const float part = cover / all;
            point = {point.red + (colour.red - point.red) * part, point.green + (colour.green - point.green) * part, point.blue + (colour.blue - point.blue) * part, all};
        }

        template <class Distance>
        void paint(const Colour &colour, Distance &&distance)
        {
            const float size = static_cast<float>(m_size);
            for (int y = 0; y < m_size; ++y)
            {
                for (int x = 0; x < m_size; ++x)
                {
                    const float cover = std::clamp(0.5f - distance((static_cast<float>(x) + 0.5f) / size, (static_cast<float>(y) + 0.5f) / size) * size, 0.0f, 1.0f);
                    if (cover > 0.0f)
                        over(m_points[static_cast<size_t>(y) * static_cast<size_t>(m_size) + static_cast<size_t>(x)], colour, cover);
                }
            }
        }

        void box(float left, float top, float right, float bottom, float round, const Colour &colour)
        {
            paint(colour, [=](float x, float y) { return rounded(x, y, left, top, right, bottom, std::max(round, 0.0f)); });
        }

        // A triangle that points to (`toX`, `toY`).
        void arrow(float x, float y, float size, float toX, float toY)
        {
            for (const float more : {0.035f, 0.0f})
                paint(more > 0.0f ? kInk : kMark, [=](float atX, float atY)
                      {
                          const float along = (atX - x) * toX + (atY - y) * toY, aside = std::abs((atX - x) * toY - (atY - y) * toX);
                          return std::max(-along - size * 0.5f, along * 0.7071f + aside * 0.7071f - size * 0.3536f) - more;
                      });
        }

        // One with a tail, `size` from its middle to its point.
        void fullArrow(float x, float y, float size, float toX, float toY)
        {
            paint(kInk, [=](float atX, float atY)
                  {
                      const float along = (atX - x) * toX + (atY - y) * toY, aside = std::abs((atX - x) * toY - (atY - y) * toX);
                      const float head = std::max(-along, (along + aside - size) * 0.7071f), tail = std::max({-along - size, along - size * 0.1f, aside - size * 0.27f});
                      return std::min(head, tail);
                  });
        }

        void text(float left, float top, float right, float bottom, const std::string &name)
        {
            const float size = static_cast<float>(m_size), wide = (right - left) * size * 0.86f, tall = (bottom - top) * size;
            int height = static_cast<int>(tall * (letters(name) > 1u ? 0.72f : 0.9f));
            Cover cover = m_write(name, height);
            if (static_cast<float>(cover.width) > wide && cover.width > 0)
            {
                height = std::max(static_cast<int>(static_cast<float>(height) * wide / static_cast<float>(cover.width)), 1);
                cover = m_write(name, height);
            }
            const int atX = static_cast<int>(std::lround((left + right) * 0.5f * size)) - cover.width / 2, atY = static_cast<int>(std::lround((top + bottom) * 0.5f * size)) - cover.height / 2;
            for (int y = 0; y < cover.height; ++y)
            {
                for (int x = 0; x < cover.width; ++x)
                {
                    const int toX = atX + x, toY = atY + y;
                    if (toX >= 0 && toY >= 0 && toX < m_size && toY < m_size)
                        over(m_points[static_cast<size_t>(toY) * static_cast<size_t>(m_size) + static_cast<size_t>(toX)], kInk,
                             static_cast<float>(cover.points[static_cast<size_t>(y) * static_cast<size_t>(cover.width) + static_cast<size_t>(x)]) / 255.0f);
                }
            }
        }

        int m_size;
        WriteName m_write;
        std::vector<Point> m_points;
    };
}

#endif // PS2_KEY_PICTURES_H
