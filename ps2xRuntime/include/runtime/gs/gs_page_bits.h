#pragma once

#include <array>
#include <cstdint>

namespace GSMem
{
    // One bit per 8 KB page of local memory (512 of them), kept in whole words. The rasterizer queue tests and marks
    // several page spans of a whole frame for every primitive it queues; shifting a std::bitset<512> to build each
    // span's mask cost the GS thread about a tenth of its time in 3D scenes, where a span is a word or two here.
    class PageBits
    {
    public:
        static constexpr uint32_t kPageCount = 512u;
        static constexpr uint32_t kWordCount = kPageCount / 64u;

        bool test(uint32_t page) const noexcept
        {
            return ((m_words[(page >> 6) & (kWordCount - 1u)] >> (page & 63u)) & 1u) != 0u;
        }

        void reset() noexcept { m_words.fill(0u); }

        // Pages first .. first + count - 1. A span that runs past the last page continues at page 0, and one that
        // covers every page sets them all.
        void markSpan(uint32_t first, uint32_t count) noexcept
        {
            visitSpan(first, count, [this](uint32_t word, uint64_t mask)
                      {
                          m_words[word] |= mask;
                          return false;
                      });
        }

        bool anyInSpan(uint32_t first, uint32_t count) const noexcept
        {
            return visitSpan(first, count, [this](uint32_t word, uint64_t mask)
                             { return (m_words[word] & mask) != 0u; });
        }

        PageBits operator&(const PageBits &other) const noexcept
        {
            PageBits out;
            for (uint32_t i = 0u; i < kWordCount; ++i)
                out.m_words[i] = m_words[i] & other.m_words[i];
            return out;
        }

        const std::array<uint64_t, kWordCount> &words() const noexcept { return m_words; }

    private:
        // Calls visit(word, mask) for each word a span touches, with the span's bits in that word, until it returns
        // true; returns whether it did.
        template <typename Visit>
        static bool visitSpan(uint32_t first, uint32_t count, Visit &&visit) noexcept
        {
            if (count == 0u)
                return false;
            if (count >= kPageCount)
            {
                first = 0u;
                count = kPageCount;
            }
            else
            {
                first &= kPageCount - 1u;
            }
            const uint32_t end = first + count;
            if (end <= kPageCount)
                return visitRun(first, end, visit);
            return visitRun(first, kPageCount, visit) || visitRun(0u, end - kPageCount, visit);
        }

        // Pages begin .. end - 1, all within the memory and at least one.
        template <typename Visit>
        static bool visitRun(uint32_t begin, uint32_t end, Visit &visit) noexcept
        {
            const uint32_t lastPage = end - 1u;
            const uint32_t firstWord = begin >> 6;
            const uint32_t lastWord = lastPage >> 6;
            const uint64_t firstMask = ~uint64_t{0} << (begin & 63u);
            const uint64_t lastMask = ~uint64_t{0} >> (63u - (lastPage & 63u));
            if (firstWord == lastWord)
                return visit(firstWord, firstMask & lastMask);
            if (visit(firstWord, firstMask))
                return true;
            for (uint32_t word = firstWord + 1u; word < lastWord; ++word)
            {
                if (visit(word, ~uint64_t{0}))
                    return true;
            }
            return visit(lastWord, lastMask);
        }

        std::array<uint64_t, kWordCount> m_words{};
    };
} // namespace GSMem
