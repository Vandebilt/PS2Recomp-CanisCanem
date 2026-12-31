#pragma once

#include <algorithm>
#include <condition_variable>
#include <cstddef>
#include <cstdio>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>

#if defined(_WIN32)
#include <fcntl.h>
#include <io.h>
#include <sys/stat.h>
#endif

namespace ps2_host
{
    // Text on its way to somewhere slow: whoever adds it goes on at once, and a thread of its own takes it there.
    class LogWriter
    {
    public:
        using Sink = std::function<void(const char *, size_t)>;

        explicit LogWriter(Sink sink) : m_sink(std::move(sink)), m_thread([this] { work(); }) {}
        LogWriter(const LogWriter &) = delete;
        LogWriter &operator=(const LogWriter &) = delete;
        ~LogWriter() { finish(); }

        void add(const char *text, size_t bytes)
        {
            {
                std::lock_guard lock(m_mutex);
                m_waiting.append(text, bytes);
            }
            m_more.notify_one();
        }

        // Comes back when all that was added has got there.
        void finish()
        {
            {
                std::lock_guard lock(m_mutex);
                m_over = true;
            }
            m_more.notify_one();
            if (m_thread.joinable())
                m_thread.join();
        }

    private:
        void work()
        {
            std::string taken;
            std::unique_lock lock(m_mutex);
            for (;;)
            {
                m_more.wait(lock, [this] { return m_over || !m_waiting.empty(); });
                if (m_waiting.empty())
                    return;
                taken.clear();
                taken.swap(m_waiting);
                lock.unlock();
                m_sink(taken.data(), taken.size());
                lock.lock();
            }
        }

        Sink m_sink;
        std::mutex m_mutex;
        std::condition_variable m_more;
        std::string m_waiting;
        bool m_over = false;
        std::thread m_thread; // the last one: it uses all the others
    };

#if defined(_WIN32)
    // stdout or stderr when they are a file, which is how the game runs without a console. All its threads write in them, and while
    // another program writes a lot (something being compiled, downloaded or copied) Windows makes whoever writes to a file wait: for one
    // line the whole game stopped, sometimes for seconds. From here on they write to a pipe, that a thread empties into memory.
    class LogStream
    {
    public:
        explicit LogStream(std::FILE *stream) : m_stream(stream), m_number(_fileno(stream))
        {
            struct _stat64 kind;
            int ends[2];
            if (m_number < 0 || _fstat64(m_number, &kind) != 0 || (kind.st_mode & _S_IFMT) != _S_IFREG ||
                _pipe(ends, 1u << 20u, _O_BINARY | _O_NOINHERIT) != 0)
                return;
            std::fflush(stream);
            m_mode = _setmode(m_number, _O_BINARY); // the ends of the lines are changed on the way into the pipe, and only there
            m_file = _dup(m_number);
            const bool taken = m_file >= 0 && _dup2(ends[1], m_number) == 0;
            _setmode(m_number, m_mode);
            _close(ends[1]); // the stream has another
            if (!taken)
            {
                _close(ends[0]);
                if (m_file >= 0)
                    _close(m_file);
                return;
            }
            m_writer.emplace([file = m_file](const char *text, size_t bytes)
            {
                while (bytes != 0u)
                {
                    const int written = _write(file, text, static_cast<unsigned>(std::min<size_t>(bytes, 1u << 20u)));
                    if (written <= 0)
                        return;
                    text += written;
                    bytes -= static_cast<size_t>(written);
                }
            });
            m_reader = std::thread([this, end = ends[0]]
            {
                std::string text(1u << 16u, '\0');
                for (int bytes; (bytes = _read(end, text.data(), static_cast<unsigned>(text.size()))) > 0;)
                    m_writer->add(text.data(), static_cast<size_t>(bytes));
                _close(end);
            });
        }
        LogStream(const LogStream &) = delete;
        LogStream &operator=(const LogStream &) = delete;
        ~LogStream() { stop(); }

        bool running() const { return m_reader.joinable(); }

        // Leaves the stream as it was, with everything written so far in the file.
        void stop()
        {
            if (!running())
                return;
            std::fflush(m_stream);
            _dup2(m_file, m_number); // closes the last end of the pipe that writes, so the reader gets to the end of it
            _setmode(m_number, m_mode);
            m_reader.join();
            m_writer->finish();
            _close(m_file);
        }

    private:
        std::FILE *m_stream;
        int m_number, m_file = -1, m_mode = 0;
        std::optional<LogWriter> m_writer;
        std::thread m_reader;
    };

    struct LogStreams
    {
        LogStream output{stdout}, errors{stderr};
    };

    inline LogStreams &logStreams()
    {
        static LogStreams s_streams;
        return s_streams;
    }

    // The first thing in main, and the last one before leaving without destructors.
    inline void logThroughMemory() { logStreams(); }
    inline void finishLog()
    {
        logStreams().output.stop();
        logStreams().errors.stop();
    }
#else
    inline void logThroughMemory() {}
    inline void finishLog() {}
#endif
}
