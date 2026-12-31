#include "MiniTest.h"
#include "ps2_log_writer.h"
#include "ps2_read_ahead.h"

#include <chrono>
#include <cstdio>
#include <fstream>
#include <future>
#include <iterator>
#include <random>
#include <string>
#include <vector>

namespace
{
    // A file of its own that goes away with it.
    struct TemporaryFile
    {
        std::filesystem::path path;

        explicit TemporaryFile(const std::vector<uint8_t> &content)
        {
            static int s_number = 0;
            path = std::filesystem::temp_directory_path() /
                   ("ps2x_read_ahead_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + "_" + std::to_string(++s_number));
            write(content);
        }

        void write(const std::vector<uint8_t> &content) const
        {
            std::ofstream(path, std::ios::binary | std::ios::trunc).write(reinterpret_cast<const char *>(content.data()), static_cast<std::streamsize>(content.size()));
        }

        ~TemporaryFile()
        {
            std::error_code error;
            std::filesystem::remove(path, error);
        }
    };

    std::vector<uint8_t> randomBytes(size_t count, uint32_t seed)
    {
        std::mt19937 random(seed);
        std::vector<uint8_t> bytes(count);
        for (uint8_t &byte : bytes)
            byte = static_cast<uint8_t>(random());
        return bytes;
    }
}

void register_ps2_read_ahead_tests()
{
    MiniTest::Case("PS2ReadAhead", [](TestCase &tc)
    {
        tc.Run("reads from anywhere give what the file has", [](TestCase &t)
        {
            const std::vector<uint8_t> content = randomBytes(5u * ReadAhead::kBlockBytes + 12345u, 1u);
            const TemporaryFile file(content);
            ReadAhead reader;
            uint64_t size = 0u;
            const uint64_t number = reader.open(file.path, size);
            t.IsTrue(number != 0u && size == content.size(), "the file opens, and its size is known");

            std::mt19937_64 random(2u);
            std::vector<uint8_t> read(3u * ReadAhead::kBlockBytes);
            bool same = true;
            for (int i = 0; i < 300; ++i)
            {
                // sectors in a row, as the drive reads, and jumps with every length and across blocks
                const uint64_t offset = i % 3 == 0 ? random() % (content.size() + 5000u) : static_cast<uint64_t>(i) * 2048u;
                const size_t wanted = i % 3 == 0 ? random() % read.size() : 2048u;
                const size_t there = offset >= content.size() ? 0u : std::min<size_t>(wanted, static_cast<size_t>(content.size() - offset));
                std::fill(read.begin(), read.end(), static_cast<uint8_t>(0u));
                const size_t got = reader.read(number, offset, read.data(), wanted);
                same = same && got == there && std::equal(read.begin(), read.begin() + static_cast<std::ptrdiff_t>(got), content.begin() + static_cast<std::ptrdiff_t>(std::min<uint64_t>(offset, content.size())));
            }
            t.IsTrue(same, "every read should give the same bytes as the file, and stop where it ends");
        });

        tc.Run("it goes on giving the right bytes when the blocks are used again", [](TestCase &t)
        {
            const std::vector<uint8_t> one = randomBytes(130u * 4096u, 3u);
            // a file of holes with something in each block, longer than what is kept
            const uint64_t blocks = ReadAhead::kMaxBlocks + 40u;
            const TemporaryFile file({});
            {
                std::ofstream out(file.path, std::ios::binary);
                for (uint64_t i = 0u; i < blocks; ++i)
                {
                    out.seekp(static_cast<std::streamoff>(i * ReadAhead::kBlockBytes));
                    out.write(reinterpret_cast<const char *>(one.data() + i), 1000);
                }
                out.seekp(static_cast<std::streamoff>(blocks * ReadAhead::kBlockBytes - 1u));
                out.put('x');
            }
            ReadAhead reader;
            uint64_t size = 0u;
            const uint64_t number = reader.open(file.path, size);
            bool same = number != 0u;
            uint8_t read[1000];
            for (const uint64_t step : {1u, 7u, 1u})
            {
                for (uint64_t i = 0u; i < blocks && same; i += step)
                    same = reader.read(number, i * ReadAhead::kBlockBytes, read, sizeof(read)) == sizeof(read) && std::equal(read, read + sizeof(read), one.begin() + static_cast<std::ptrdiff_t>(i));
            }
            t.IsTrue(same, "each block should have what the file has there");
        });

        tc.Run("a file that has changed is read again", [](TestCase &t)
        {
            const TemporaryFile file(randomBytes(1000u, 4u));
            ReadAhead reader;
            uint64_t size = 0u;
            const uint64_t before = reader.open(file.path, size);
            uint8_t read[10];
            t.Equals(reader.read(before, 990u, read, sizeof(read)), sizeof(read), "the end of the first");
            t.Equals(reader.open(file.path, size), before, "opened again it is the same");
            const std::vector<uint8_t> longer = randomBytes(2000u, 5u);
            file.write(longer);
            const uint64_t after = reader.open(file.path, size);
            t.IsTrue(after != before && size == 2000u, "with another size it is another file");
            t.IsTrue(reader.read(after, 1500u, read, sizeof(read)) == sizeof(read) && std::equal(read, read + sizeof(read), longer.begin() + 1500), "with what it has now");
            t.Equals(reader.read(99u, 0u, read, sizeof(read)), static_cast<size_t>(0u), "a number that was never given reads nothing");
            t.Equals(reader.open(file.path.string() + "_not_there", size), static_cast<uint64_t>(0u), "a file that is not there does not open");
        });
    });

    MiniTest::Case("PS2LogWriter", [](TestCase &tc)
    {
        tc.Run("whoever writes a line does not wait for the disc", [](TestCase &t)
        {
            std::promise<void> disc;
            const std::shared_future<void> free = disc.get_future().share();
            std::string written, expected;
            ps2_host::LogWriter log([&](const char *text, size_t bytes)
            {
                free.wait();
                written.append(text, bytes);
            });
            const auto start = std::chrono::steady_clock::now();
            for (int i = 0; i < 2000; ++i)
            {
                const std::string line = "line " + std::to_string(i) + "\n";
                expected += line;
                log.add(line.data(), line.size());
            }
            const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
            disc.set_value();
            log.finish();
            t.IsTrue(ms < 500.0, "two thousand lines should go in while the disc takes nothing");
            t.IsTrue(written == expected, "and all of them should get there, in order, once it does");
        });

#if defined(_WIN32)
        tc.Run("a stream that is a file goes through memory and ends up the same", [](TestCase &t)
        {
            const TemporaryFile file({});
            std::FILE *stream = nullptr;
            t.IsTrue(fopen_s(&stream, file.path.string().c_str(), "w") == 0 && stream != nullptr, "the file should open");
            if (stream == nullptr)
                return;
            std::setvbuf(stream, nullptr, _IONBF, 0u); // as stderr
            std::fprintf(stream, "before\n");
            {
                ps2_host::LogStream log(stream);
                t.IsTrue(log.running(), "a file should have a thread of its own");
                for (int i = 0; i < 300; ++i)
                    std::fprintf(stream, "%d\n", i);
                log.stop();
                t.IsTrue(!log.running(), "and no longer once it is over");
                std::fprintf(stream, "after\n");
            }
            std::fclose(stream);
            std::string expected = "before\r\n";
            for (int i = 0; i < 300; ++i)
                expected += std::to_string(i) + "\r\n";
            expected += "after\r\n";
            std::ifstream read(file.path, std::ios::binary);
            t.IsTrue(std::string(std::istreambuf_iterator<char>(read), {}) == expected, "the file should have every line, in order, with its ends as always");
        });

        tc.Run("a stream that is not a file is left as it is", [](TestCase &t)
        {
            std::FILE *stream = nullptr;
            t.IsTrue(fopen_s(&stream, "NUL", "w") == 0 && stream != nullptr, "the device should open");
            if (stream == nullptr)
                return;
            {
                const ps2_host::LogStream log(stream);
                t.IsTrue(!log.running(), "only a file makes whoever writes to it wait for the disc");
            }
            std::fclose(stream);
        });
#endif
    });
}
