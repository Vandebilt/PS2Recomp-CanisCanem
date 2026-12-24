#ifndef GS_SHADER_CACHE_H
#define GS_SHADER_CACHE_H

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

// The file with the programs of the GPU as its driver compiled them, so that they do not have to be compiled at every start.
// What it holds is for the driver to understand: a file of another driver only means starting afresh.
class GsShaderCache
{
public:
    // Without a path nothing is kept.
    explicit GsShaderCache(std::filesystem::path path = {}) : m_path(std::move(path)) {}

    // How much the file has, as far as this object knows.
    size_t size() const { return m_size; }

    std::vector<uint8_t> load()
    {
        std::vector<uint8_t> bytes;
        if (std::ifstream file(m_path, std::ios::binary); file)
            bytes.assign(std::istreambuf_iterator<char>(file), {});
        m_size = bytes.size();
        return bytes;
    }

    // Writes `bytes` if they are more than what the file has: the driver only adds to them. Whoever opens the file meanwhile, as
    // another copy of the program may, finds the old one or the new one, never a part.
    bool save(const std::vector<uint8_t> &bytes)
    {
        if (m_path.empty() || bytes.size() <= m_size)
            return false;
        std::filesystem::path unfinished = m_path;
        unfinished += "." + std::to_string(reinterpret_cast<uintptr_t>(this)) + ".new";
        std::error_code error;
        bool written = false;
        {
            std::ofstream file(unfinished, std::ios::binary | std::ios::trunc);
            file.write(reinterpret_cast<const char *>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
            written = file.good();
        }
        if (written)
            std::filesystem::rename(unfinished, m_path, error);
        if (!written || error)
        {
            std::filesystem::remove(unfinished, error);
            return false;
        }
        m_size = bytes.size();
        return true;
    }

private:
    std::filesystem::path m_path;
    size_t m_size = 0u;
};

#endif
