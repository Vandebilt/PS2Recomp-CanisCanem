#ifndef PS2_READ_AHEAD_H
#define PS2_READ_AHEAD_H

#include <algorithm>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <list>
#include <memory>
#include <mutex>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

// Reads files for the emulated disc drive, which asks for them one 2 KB sector after another and has the whole console waiting
// meanwhile. Each of those was a trip to the system: half a second of world data stopped the game for a tenth. Here a file is
// read a megabyte at a time, and the megabytes after it are on their way before anybody asks.
class ReadAhead
{
public:
    static constexpr size_t kBlockBytes = 1024u * 1024u;
    static constexpr size_t kMaxBlocks = 192u;
    static constexpr uint64_t kBlocksAhead = 2u;

    ReadAhead() = default;
    ReadAhead(const ReadAhead &) = delete;
    ReadAhead &operator=(const ReadAhead &) = delete;

    ~ReadAhead()
    {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_stopping = true;
        }
        m_wanted.notify_all();
        if (m_worker.joinable())
            m_worker.join();
        for (File &file : m_files)
        {
            std::fclose(file.front);
            std::fclose(file.back);
        }
    }

    // A number for the file, the same each time it is opened as long as it does not change, or 0. Files stay open.
    uint64_t open(const std::filesystem::path &path, uint64_t &size)
    {
        std::error_code error;
        size = std::filesystem::file_size(path, error);
        const auto written = error ? std::filesystem::file_time_type{} : std::filesystem::last_write_time(path, error);
        if (error)
            return 0u;
        std::lock_guard<std::mutex> lock(m_mutex);
        for (size_t i = 0u; i < m_files.size(); ++i)
        {
            if (m_files[i].path == path && m_files[i].size == size && m_files[i].written == written)
                return i + 1u;
        }
        std::FILE *const front = openStream(path), *const back = front != nullptr ? openStream(path) : nullptr;
        if (back == nullptr)
        {
            if (front != nullptr)
                std::fclose(front);
            return 0u;
        }
        m_files.push_back({path, written, size, front, back});
        return m_files.size();
    }

    // How many of the bytes at `offset` it has copied; fewer than `bytes` at the end of the file or when it cannot be read.
    size_t read(uint64_t number, uint64_t offset, void *destination, size_t bytes)
    {
        std::unique_lock<std::mutex> lock(m_mutex);
        if (number == 0u || number > m_files.size())
            return 0u;
        File &file = m_files[static_cast<size_t>(number - 1u)];
        size_t done = 0u;
        while (done < bytes && offset < file.size)
        {
            const uint64_t index = offset / kBlockBytes;
            Block *block = find(number, index);
            if (block == nullptr)
            {
                block = claim(number, index);
                load(lock, *block, file.front, m_frontMutex);
            }
            while (block != nullptr && !block->ready)
            {
                m_loaded.wait(lock); // it is on its way
                block = find(number, index);
            }
            if (block == nullptr)
                continue;
            const size_t from = static_cast<size_t>(offset % kBlockBytes);
            if (from >= block->filled)
                break; // the file is shorter than it was, or a read failed
            const size_t part = std::min(bytes - done, block->filled - from);
            std::memcpy(static_cast<uint8_t *>(destination) + done, block->bytes.get() + from, part);
            block->used = ++m_clock;
            done += part;
            offset += part;
            for (uint64_t ahead = 1u; ahead <= kBlocksAhead; ++ahead)
                ask(number, index + ahead);
        }
        return done;
    }

private:
    struct File
    {
        std::filesystem::path path;
        std::filesystem::file_time_type written;
        uint64_t size = 0u;
        std::FILE *front = nullptr, *back = nullptr; // for whoever is waiting, and for what is read ahead
    };

    struct Block
    {
        uint64_t file = 0u, index = 0u, used = 0u;
        std::unique_ptr<uint8_t[]> bytes;
        size_t filled = 0u;
        bool ready = false;
    };

    static std::FILE *openStream(const std::filesystem::path &path)
    {
#if defined(_WIN32)
        std::FILE *const stream = ::_wfopen(path.c_str(), L"rb");
#else
        std::FILE *const stream = std::fopen(path.string().c_str(), "rb");
#endif
        if (stream != nullptr)
            std::setvbuf(stream, nullptr, _IONBF, 0u); // the blocks are the buffer
        return stream;
    }

    Block *find(uint64_t file, uint64_t index)
    {
        for (Block &block : m_blocks)
        {
            if (block.file == file && block.index == index)
                return &block;
        }
        return nullptr;
    }

    // A block for that part of the file, taken from the one that has been idle the longest when there are enough.
    Block *claim(uint64_t file, uint64_t index)
    {
        Block *block = nullptr;
        if (m_blocks.size() >= kMaxBlocks)
        {
            for (Block &candidate : m_blocks)
            {
                if (candidate.ready && (block == nullptr || candidate.used < block->used))
                    block = &candidate;
            }
        }
        if (block == nullptr)
        {
            block = &m_blocks.emplace_back();
            block->bytes = std::make_unique_for_overwrite<uint8_t[]>(kBlockBytes);
        }
        block->file = file;
        block->index = index;
        block->used = ++m_clock;
        block->filled = 0u;
        block->ready = false;
        return block;
    }

    // Fills the block without holding the lock. Nobody takes away a block that is not ready.
    void load(std::unique_lock<std::mutex> &lock, Block &block, std::FILE *stream, std::mutex &streamMutex)
    {
        const uint64_t at = block.index * kBlockBytes;
        lock.unlock();
        size_t filled = 0u;
        {
            std::lock_guard<std::mutex> position(streamMutex);
#if defined(_WIN32)
            const bool there = _fseeki64(stream, static_cast<int64_t>(at), SEEK_SET) == 0;
#else
            const bool there = fseeko(stream, static_cast<off_t>(at), SEEK_SET) == 0;
#endif
            if (there)
                filled = std::fread(block.bytes.get(), 1u, kBlockBytes, stream);
            std::clearerr(stream);
        }
        lock.lock();
        block.filled = filled;
        block.ready = true;
        m_loaded.notify_all();
    }

    void ask(uint64_t file, uint64_t index)
    {
        if (index * kBlockBytes >= m_files[static_cast<size_t>(file - 1u)].size || find(file, index) != nullptr)
            return;
        const std::pair<uint64_t, uint64_t> wanted{file, index};
        if (std::find(m_queue.begin(), m_queue.end(), wanted) != m_queue.end())
            return;
        m_queue.push_back(wanted);
        if (!m_worker.joinable())
            m_worker = std::thread([this]() { work(); });
        m_wanted.notify_one();
    }

    void work()
    {
        std::unique_lock<std::mutex> lock(m_mutex);
        for (;;)
        {
            m_wanted.wait(lock, [this]() { return m_stopping || !m_queue.empty(); });
            if (m_stopping)
                return;
            const auto [file, index] = m_queue.front();
            m_queue.pop_front();
            if (find(file, index) == nullptr)
                load(lock, *claim(file, index), m_files[static_cast<size_t>(file - 1u)].back, m_backMutex);
        }
    }

    std::mutex m_mutex;
    std::mutex m_frontMutex, m_backMutex; // the position of a stream is one for all who read with it
    std::condition_variable m_wanted, m_loaded;
    std::deque<File> m_files; // references stay good when it grows
    std::list<Block> m_blocks;
    std::deque<std::pair<uint64_t, uint64_t>> m_queue;
    uint64_t m_clock = 0u;
    bool m_stopping = false;
    std::thread m_worker;
};

#endif // PS2_READ_AHEAD_H
