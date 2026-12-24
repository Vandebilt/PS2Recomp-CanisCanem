#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

// Memory that knows which of its pages were written since somebody last asked, so that it can be compared and put back at the
// price of what changed and not of all of it. Windows keeps the account; elsewhere every page counts as written.

#if defined(_WIN32)
extern "C"
{
    __declspec(dllimport) void *__stdcall VirtualAlloc(void *address, size_t bytes, unsigned long type, unsigned long protection);
    __declspec(dllimport) int __stdcall VirtualFree(void *address, size_t bytes, unsigned long type);
    __declspec(dllimport) unsigned int __stdcall GetWriteWatch(unsigned long flags, void *address, size_t bytes, void **pages, size_t *count, unsigned long *pageBytes);
}
#endif

namespace ps2_watched
{
    constexpr size_t kPageBytes = 4096u;

    // Zeroed. It is released with release(), never with delete.
    inline uint8_t *allocate(size_t bytes, bool watched)
    {
#if defined(_WIN32)
        constexpr unsigned long kCommitAndReserve = 0x3000ul, kWriteWatch = 0x200000ul, kReadWrite = 0x04ul;
        return static_cast<uint8_t *>(VirtualAlloc(nullptr, bytes, kCommitAndReserve | (watched ? kWriteWatch : 0ul), kReadWrite));
#else
        static_cast<void>(watched);
        return new uint8_t[bytes]();
#endif
    }

    inline void release(uint8_t *memory)
    {
#if defined(_WIN32)
        if (memory != nullptr)
            VirtualFree(memory, 0u, 0x8000ul);
#else
        delete[] memory;
#endif
    }

    // The offsets of the pages written since the last call, in order. All of them when the memory is not watched.
    inline void takeWritten(uint8_t *memory, size_t bytes, std::vector<uint32_t> &offsets)
    {
        const size_t pages = bytes / kPageBytes;
#if defined(_WIN32)
        static thread_local std::vector<void *> s_written;
        s_written.resize(pages);
        size_t count = pages;
        unsigned long pageBytes = 0ul;
        if (GetWriteWatch(1ul /* and forget them */, memory, bytes, s_written.data(), &count, &pageBytes) == 0u)
        {
            offsets.resize(count);
            for (size_t i = 0u; i < count; ++i)
                offsets[i] = static_cast<uint32_t>(static_cast<uint8_t *>(s_written[i]) - memory);
            return;
        }
#endif
        offsets.resize(pages);
        for (size_t i = 0u; i < pages; ++i)
            offsets[i] = static_cast<uint32_t>(i * kPageBytes);
    }

    // The same thing done twice from the same memory, to see whether both leave the same behind:
    //   begin(); first(); between(); second(); finish()
    // The memory ends as the first one left it.
    class Twice
    {
    public:
        Twice(uint8_t *memory, size_t bytes) : m_memory(memory), m_bytes(bytes), m_copy(bytes)
        {
            takeWritten(m_memory, m_bytes, m_pages);
            std::memcpy(m_copy.data(), m_memory, m_bytes);
        }

        void begin()
        {
            takeWritten(m_memory, m_bytes, m_pages); // since the last time
            for (const uint32_t page : m_pages)
                std::memcpy(m_copy.data() + page, m_memory + page, kPageBytes);
        }

        void between()
        {
            takeWritten(m_memory, m_bytes, m_pages);
            m_left.resize(m_pages.size() * kPageBytes);
            for (size_t i = 0u; i < m_pages.size(); ++i)
            {
                std::memcpy(m_left.data() + i * kPageBytes, m_memory + m_pages[i], kPageBytes);
                std::memcpy(m_memory + m_pages[i], m_copy.data() + m_pages[i], kPageBytes);
            }
            takeWritten(m_memory, m_bytes, m_second); // what was just put back does not count
        }

        // The first place where they differ, or -1.
        int64_t finish()
        {
            // The copy becomes what the first one left; then every page that either of them wrote has to be equal to it.
            for (size_t i = 0u; i < m_pages.size(); ++i)
                std::memcpy(m_copy.data() + m_pages[i], m_left.data() + i * kPageBytes, kPageBytes);
            takeWritten(m_memory, m_bytes, m_second);
            m_pages.insert(m_pages.end(), m_second.begin(), m_second.end());
            int64_t different = -1;
            for (const uint32_t page : m_pages)
            {
                if (std::memcmp(m_memory + page, m_copy.data() + page, kPageBytes) == 0)
                    continue;
                uint32_t at = page;
                while (m_memory[at] == m_copy[at])
                    ++at;
                if (different < 0 || at < different)
                {
                    different = at;
                    std::memcpy(&m_was, m_memory + (at & ~3u), 4u);
                    std::memcpy(&m_shouldBe, m_copy.data() + (at & ~3u), 4u);
                }
                std::memcpy(m_memory + page, m_copy.data() + page, kPageBytes);
            }
            return different;
        }

        uint32_t was() const { return m_was; }           // the word there after the second one
        uint32_t shouldBe() const { return m_shouldBe; } // and after the first one

    private:
        uint8_t *m_memory;
        size_t m_bytes;
        std::vector<uint8_t> m_copy, m_left;
        std::vector<uint32_t> m_pages, m_second;
        uint32_t m_was = 0u, m_shouldBe = 0u;
    };
}
