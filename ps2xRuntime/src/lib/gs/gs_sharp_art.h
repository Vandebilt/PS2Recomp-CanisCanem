#pragma once

#include <emmintrin.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

// The letters, the radar, the clock and the icons of a game of the PS2 were made for 448 lines, and at three or four times that size one
// sees how small they are. Here they are drawn again four times as large: the colours go smoothly from each point to the next, as when a
// photograph is enlarged, and wherever there is an edge the step from one side to the other is made as narrow as it was.
namespace ps2gs
{
    class SharpArt
    {
    public:
        static constexpr uint32_t kTimes = 4u, kLargest = 256u; // of the side of a drawing

        // Only what a game puts over its picture is drawn again: letters, the radar, the clock, icons, menus. The walls, the clothes and the
        // shadows of its world stay as they were made. What goes over the picture lies flat on the screen, with a depth of zero, and is seen
        // whatever there is behind it. `depthMatters`: whether something nearer would hide it.
        struct Corner
        {
            uint16_t x, y;
            float q;
            uint32_t depth;
        };
        enum class Lies
        {
            NotSaid,
            OnTop,
            InTheWorld
        };
        static Lies liesAt(bool depthMatters, const Corner &a, const Corner &b, const Corner &c)
        {
            if (depthMatters || (a.depth | b.depth | c.depth) != 0u || a.q != b.q || a.q != c.q)
                return Lies::InTheWorld;
            // Where a strip of triangles goes on somewhere else there are some with nothing inside.
            const int64_t area = int64_t{b.x - a.x} * (c.y - a.y) - int64_t{c.x - a.x} * (b.y - a.y);
            return area == 0 ? Lies::NotSaid : Lies::OnTop;
        }

        // `texels`: red, green, blue and alpha, with 128 for opaque, as the GS has them. `seenThrough`: whether its alpha means that.
        static std::vector<uint32_t> enlarged(const std::vector<uint32_t> &texels, uint32_t columns, uint32_t rows, bool seenThrough)
        {
            const size_t count = static_cast<size_t>(columns) * rows;
            std::vector<__m128> points(count), least(count), most(count);
            std::vector<uint32_t> near(count); // the colour of what is around, for what cannot be seen
            const auto at = [columns, rows](int x, int y) { return static_cast<size_t>(std::clamp(y, 0, static_cast<int>(rows) - 1)) * columns + static_cast<size_t>(std::clamp(x, 0, static_cast<int>(columns) - 1)); };
            for (size_t i = 0u; i < count; ++i)
            {
                const uint32_t texel = texels[i];
                const float alpha = static_cast<float>(texel >> 24u) / 128.0f, weight = (seenThrough ? alpha : 1.0f) / 255.0f;
                points[i] = _mm_setr_ps(static_cast<float>(texel & 0xFFu) * weight, static_cast<float>(texel >> 8u & 0xFFu) * weight, static_cast<float>(texel >> 16u & 0xFFu) * weight, alpha);
            }
            for (int y = 0; y < static_cast<int>(rows); ++y)
            {
                for (int x = 0; x < static_cast<int>(columns); ++x)
                {
                    const size_t i = at(x, y);
                    __m128 low = points[i], high = points[i], sum = _mm_setzero_ps();
                    for (int k = 0; k < 9; ++k)
                    {
                        const __m128 one = points[at(x + k % 3 - 1, y + k / 3 - 1)];
                        low = _mm_min_ps(low, one);
                        high = _mm_max_ps(high, one);
                        sum = _mm_add_ps(sum, one);
                    }
                    least[i] = low;
                    most[i] = high;
                    alignas(16) float all[4];
                    _mm_store_ps(all, sum);
                    near[i] = !seenThrough || all[3] < 0.001f ? texels[i] & 0xFFFFFFu : packed(all[0] / all[3], all[1] / all[3], all[2] / all[3]);
                }
            }

            const uint32_t wide = columns * kTimes, tall = rows * kTimes;
            std::vector<uint32_t> large(static_cast<size_t>(wide) * tall);
            std::vector<__m128> line(columns), lineLeast(columns), lineMost(columns);
            for (uint32_t row = 0u; row < tall; ++row)
            {
                const Place place = placeOf(row);
                for (uint32_t x = 0u; x < columns; ++x)
                {
                    const auto from = [&](const std::vector<__m128> &those, int by) { return those[at(static_cast<int>(x), place.first + by)]; };
                    line[x] = smooth(place, from(points, 0), from(points, 1), from(points, 2), from(points, 3));
                    lineLeast[x] = straight(place, from(least, 1), from(least, 2));
                    lineMost[x] = straight(place, from(most, 1), from(most, 2));
                }
                for (uint32_t column = 0u; column < wide; ++column)
                {
                    const Place across = placeOf(column);
                    const auto from = [&](const std::vector<__m128> &those, int by) { return those[static_cast<size_t>(std::clamp(across.first + by, 0, static_cast<int>(columns) - 1))]; };
                    const __m128 value = smooth(across, from(line, 0), from(line, 1), from(line, 2), from(line, 3));
                    const __m128 low = straight(across, from(lineLeast, 1), from(lineLeast, 2)), high = straight(across, from(lineMost, 1), from(lineMost, 2));
                    alignas(16) float now[4];
                    _mm_store_ps(now, narrowed(value, low, high));
                    const uint32_t nearest = near[at(static_cast<int>(column / kTimes), static_cast<int>(row / kTimes))];
                    const float alpha = std::max(now[3], 0.0f), weight = seenThrough ? alpha : 1.0f;
                    const uint32_t colour = weight < 0.02f ? nearest : packed(now[0] / weight, now[1] / weight, now[2] / weight);
                    large[static_cast<size_t>(row) * wide + column] = colour | std::min(static_cast<uint32_t>(alpha * 128.0f + 0.5f), 255u) << 24u;
                }
            }
            return large;
        }

        // The smaller sizes of a drawing after it, each with half the side of the one before; `starts`: where each one begins. How many there are.
        static uint32_t addSmaller(std::vector<uint32_t> &texels, uint32_t columns, uint32_t rows, std::array<size_t, 12> &starts)
        {
            uint32_t levels = 1u;
            size_t from = 0u;
            while (columns > 1u || rows > 1u)
            {
                const uint32_t halfColumns = std::max(columns >> 1u, 1u), halfRows = std::max(rows >> 1u, 1u);
                const size_t to = texels.size();
                texels.resize(to + static_cast<size_t>(halfColumns) * halfRows);
                for (uint32_t y = 0u; y < halfRows; ++y)
                    for (uint32_t x = 0u; x < halfColumns; ++x)
                    {
                        const uint32_t right = columns > 1u ? 1u : 0u, below = rows > 1u ? columns : 0u;
                        const uint32_t *const corner = &texels[from + static_cast<size_t>(y) * (rows > 1u ? 2u : 1u) * columns + static_cast<size_t>(x) * (columns > 1u ? 2u : 1u)];
                        const uint32_t four[4] = {corner[0], corner[right], corner[below], corner[right + below]};
                        // What can be seen through counts less, so that its colour does not show around what cannot.
                        uint32_t weight = 0u, sums[3] = {}, plain[3] = {};
                        for (const uint32_t texel : four)
                        {
                            const uint32_t opacity = texel >> 24u;
                            weight += opacity;
                            for (uint32_t i = 0u; i < 3u; ++i)
                            {
                                sums[i] += (texel >> i * 8u & 0xFFu) * opacity;
                                plain[i] += texel >> i * 8u & 0xFFu;
                            }
                        }
                        uint32_t texel = (weight + 2u) / 4u << 24u;
                        for (uint32_t i = 0u; i < 3u; ++i)
                            texel |= (weight != 0u ? (sums[i] + weight / 2u) / weight : (plain[i] + 2u) / 4u) << i * 8u;
                        texels[to + static_cast<size_t>(y) * halfColumns + x] = texel;
                    }
                starts[levels++] = to;
                from = to;
                columns = halfColumns;
                rows = halfRows;
            }
            return levels;
        }

        struct Drawing
        {
            uint64_t hash = 0u;
            uint32_t columns = 0u, rows = 0u;
            bool seenThrough = true;
            std::vector<uint32_t> texels; // when it is done, those of all its sizes
            std::array<size_t, 12> starts = {};
            uint32_t levels = 1u;
            uint8_t leastAlpha = 0u, mostAlpha = 255u;
        };

        ~SharpArt()
        {
            {
                const std::lock_guard<std::mutex> lock(m_mutex);
                m_ends = true;
                m_waiting.clear();
            }
            m_wake.notify_all();
            if (m_worker.joinable())
                m_worker.join();
        }

        // Asks for one, which is worked out apart. False when there are too many already.
        bool ask(Drawing drawing)
        {
            {
                const std::lock_guard<std::mutex> lock(m_mutex);
                if (m_waiting.size() >= 64u)
                    return false;
                m_waiting.push_back(std::move(drawing));
                if (!m_worker.joinable())
                    m_worker = std::thread([this] { work(); });
            }
            m_wake.notify_one();
            return true;
        }

        // One that is done, or false.
        bool take(Drawing &drawing)
        {
            const std::lock_guard<std::mutex> lock(m_mutex);
            if (m_done.empty())
                return false;
            drawing = std::move(m_done.front());
            m_done.pop_front();
            return true;
        }

    private:
        struct Place // between which points something is, and how much each one counts
        {
            int first = 0;
            float smooth[4] = {}, past = 0.0f;
        };

        static Place placeOf(uint32_t position)
        {
            const float where = (static_cast<float>(position) + 0.5f) / static_cast<float>(kTimes) - 0.5f, whole = std::floor(where);
            Place place;
            place.first = static_cast<int>(whole) - 1;
            place.past = where - whole;
            for (int i = 0; i < 4; ++i)
            {
                constexpr float b = 0.6f, c = 0.2f; // Mitchell and Netravali's, which has neither blocks nor rings
                const float t = std::abs(place.past + 1.0f - static_cast<float>(i));
                place.smooth[i] = (t < 1.0f   ? ((12.0f - 9.0f * b - 6.0f * c) * t + (-18.0f + 12.0f * b + 6.0f * c)) * t * t + (6.0f - 2.0f * b)
                                   : t < 2.0f ? (((-b - 6.0f * c) * t + (6.0f * b + 30.0f * c)) * t + (-12.0f * b - 48.0f * c)) * t + (8.0f * b + 24.0f * c)
                                              : 0.0f) / 6.0f;
            }
            return place;
        }

        static __m128 smooth(const Place &place, __m128 a, __m128 b, __m128 c, __m128 d)
        {
            return _mm_add_ps(_mm_add_ps(_mm_mul_ps(a, _mm_set1_ps(place.smooth[0])), _mm_mul_ps(b, _mm_set1_ps(place.smooth[1]))),
                              _mm_add_ps(_mm_mul_ps(c, _mm_set1_ps(place.smooth[2])), _mm_mul_ps(d, _mm_set1_ps(place.smooth[3]))));
        }

        static __m128 straight(const Place &place, __m128 a, __m128 b) { return _mm_add_ps(a, _mm_mul_ps(_mm_sub_ps(b, a), _mm_set1_ps(place.past))); }

        // Between the least and the most that there is around: nearer to one of them, the more so the further apart they are.
        static __m128 narrowed(__m128 value, __m128 low, __m128 high)
        {
            const __m128 zero = _mm_setzero_ps(), one = _mm_set1_ps(1.0f), half = _mm_set1_ps(0.5f);
            const __m128 apart = _mm_max_ps(_mm_sub_ps(high, low), _mm_set1_ps(1e-6f));
            const __m128 edge = _mm_min_ps(_mm_max_ps(_mm_mul_ps(_mm_sub_ps(apart, _mm_set1_ps(0.06f)), _mm_set1_ps(5.0f)), zero), one);
            const __m128 times = _mm_add_ps(one, _mm_mul_ps(_mm_set1_ps(2.0f), _mm_mul_ps(_mm_mul_ps(edge, edge), _mm_sub_ps(_mm_set1_ps(3.0f), _mm_add_ps(edge, edge)))));
            const __m128 share = _mm_add_ps(_mm_mul_ps(_mm_sub_ps(_mm_div_ps(_mm_sub_ps(value, low), apart), half), times), half);
            return _mm_add_ps(low, _mm_mul_ps(_mm_min_ps(_mm_max_ps(share, zero), one), _mm_sub_ps(high, low)));
        }

        static uint32_t packed(float red, float green, float blue)
        {
            const auto byte = [](float value) { return static_cast<uint32_t>(std::clamp(value, 0.0f, 1.0f) * 255.0f + 0.5f); };
            return byte(red) | byte(green) << 8u | byte(blue) << 16u;
        }

        void work()
        {
            for (;;)
            {
                Drawing drawing;
                {
                    std::unique_lock<std::mutex> lock(m_mutex);
                    m_wake.wait(lock, [this] { return m_ends || !m_waiting.empty(); });
                    if (m_ends)
                        return;
                    drawing = std::move(m_waiting.front());
                    m_waiting.pop_front();
                }
                drawing.texels = enlarged(drawing.texels, drawing.columns, drawing.rows, drawing.seenThrough);
                drawing.leastAlpha = 255u;
                drawing.mostAlpha = 0u;
                for (const uint32_t texel : drawing.texels)
                {
                    drawing.leastAlpha = std::min(drawing.leastAlpha, static_cast<uint8_t>(texel >> 24u));
                    drawing.mostAlpha = std::max(drawing.mostAlpha, static_cast<uint8_t>(texel >> 24u));
                }
                drawing.columns *= kTimes;
                drawing.rows *= kTimes;
                drawing.levels = addSmaller(drawing.texels, drawing.columns, drawing.rows, drawing.starts);
                const std::lock_guard<std::mutex> lock(m_mutex);
                m_done.push_back(std::move(drawing));
            }
        }

        std::mutex m_mutex;
        std::condition_variable m_wake;
        std::deque<Drawing> m_waiting, m_done;
        std::thread m_worker;
        bool m_ends = false;
    };
}
