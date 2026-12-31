#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace launcher
{
    // The files of a disc, read out of its image without asking Windows to mount it. ISO 9660, which every DVD of the PS2 has.
    class DiscImage
    {
    public:
        static constexpr uint64_t kSector = 2048u;

        struct Entry
        {
            uint32_t sector = 0, size = 0;
            bool folder = false;
        };

        explicit DiscImage(const std::filesystem::path &path) : m_file(path, std::ios::binary)
        {
            std::error_code none;
            m_size = std::filesystem::file_size(path, none);
            if (none)
                m_size = 0u;
            uint8_t volume[256];
            m_isDisc = read(16u * kSector, volume, sizeof(volume)) && volume[0] == 1u && std::memcmp(volume + 1, "CD001", 5u) == 0;
            if (!m_isDisc)
                return;
            m_expectedSize = number(volume + 80) * kSector;
            m_root = {number(volume + 156 + 2), number(volume + 156 + 10), true};
        }

        bool isDisc() const { return m_isDisc; }
        uint64_t size() const { return m_size; }
        uint64_t expectedSize() const { return m_expectedSize; } // that the disc says it has

        bool read(uint64_t at, void *to, size_t count)
        {
            m_file.clear();
            m_file.seekg(static_cast<std::streamoff>(at));
            m_file.read(static_cast<char *>(to), static_cast<std::streamsize>(count));
            return m_file.good();
        }

        std::optional<Entry> find(std::string_view path)
        {
            Entry at = m_root;
            while (!path.empty())
            {
                const size_t end = std::min(path.find_first_of("/\\"), path.size());
                const std::string_view name = path.substr(0u, end);
                path.remove_prefix(std::min(end + 1u, path.size()));
                std::optional<Entry> next;
                if (at.folder)
                    forEach(at, [&](const std::string &other, const Entry &entry) { if (!next && sameName(name, other)) next = entry; });
                if (!next)
                    return std::nullopt;
                at = *next;
            }
            return at;
        }

        std::optional<std::vector<uint8_t>> readFile(std::string_view path)
        {
            const std::optional<Entry> entry = find(path);
            if (!entry || entry->folder || entry->sector * kSector + entry->size > m_size)
                return std::nullopt;
            std::vector<uint8_t> content(entry->size);
            if (!read(entry->sector * kSector, content.data(), content.size()))
                return std::nullopt;
            return content;
        }

        void forEachFile(const std::function<void(const std::string &path, const Entry &entry)> &what) { walk(m_root, {}, what, 0); }

    private:
        static uint32_t number(const uint8_t *at) { return at[0] | (at[1] << 8) | (at[2] << 16) | (static_cast<uint32_t>(at[3]) << 24); }

        static bool sameName(std::string_view one, std::string_view other)
        {
            const auto upper = [](char letter) { return letter >= 'a' && letter <= 'z' ? static_cast<char>(letter - 32) : letter; };
            return std::ranges::equal(one, other, {}, upper, upper);
        }

        // The records of a folder. None goes over the end of a sector: a length of 0 says that the next one is in the next sector.
        void forEach(const Entry &folder, const std::function<void(const std::string &name, const Entry &entry)> &what)
        {
            if (folder.size > 16u * 1024u * 1024u)
                return;
            std::vector<uint8_t> records(folder.size);
            if (!read(folder.sector * kSector, records.data(), records.size()))
                return;
            for (size_t at = 0u; at + 33u < records.size();)
            {
                const uint8_t *record = &records[at];
                if (record[0] == 0u)
                {
                    at = (at / kSector + 1u) * kSector;
                    continue;
                }
                const size_t length = record[32];
                if (at + 33u + length > records.size())
                    return;
                std::string name(reinterpret_cast<const char *>(record + 33), length);
                at += record[0];
                if (name.size() == 1u && name[0] <= '\1') // the folder itself, and the one that it is in
                    continue;
                name.resize(std::min(name.find(';'), name.size()));
                what(name, {number(record + 2), number(record + 10), (record[25] & 2u) != 0u});
            }
        }

        void walk(const Entry &folder, const std::string &before, const std::function<void(const std::string &path, const Entry &entry)> &what, int depth)
        {
            if (depth > 16)
                return;
            forEach(folder, [&](const std::string &name, const Entry &entry)
                    {
                        if (entry.folder)
                            walk(entry, before + name + "/", what, depth + 1);
                        else
                            what(before + name, entry); });
        }

        std::ifstream m_file;
        uint64_t m_size = 0, m_expectedSize = 0;
        Entry m_root;
        bool m_isDisc = false;
    };

    // How much of a long job is done, from 0 to 1. False asks to leave it.
    using Progress = std::function<bool(double part)>;

    // The files of the disc in a folder, for when Windows cannot mount the image. What an earlier try had finished stays as it is.
    inline bool copyDisc(DiscImage &disc, const std::filesystem::path &folder, const Progress &progress)
    {
        uint64_t whole = 0u, done = 0u;
        disc.forEachFile([&](const std::string &, const DiscImage::Entry &entry) { whole += entry.size; });
        bool well = whole != 0u;
        std::vector<char> block(4u * 1024u * 1024u);
        disc.forEachFile([&](const std::string &path, const DiscImage::Entry &entry)
                         {
                             if (!well)
                                 return;
                             std::error_code error;
                             const std::filesystem::path result = folder / path, partial = folder / (path + ".partial");
                             if (std::filesystem::file_size(result, error) == entry.size && !error)
                             {
                                 done += entry.size;
                                 return;
                             }
                             std::filesystem::create_directories(result.parent_path(), error);
                             {
                                 std::ofstream out(partial, std::ios::binary);
                                 for (uint64_t at = 0u; at < entry.size && well; at += block.size())
                                 {
                                     const size_t count = static_cast<size_t>(std::min<uint64_t>(block.size(), entry.size - at));
                                     well = disc.read(entry.sector * DiscImage::kSector + at, block.data(), count) && out.write(block.data(), static_cast<std::streamsize>(count)) && progress(static_cast<double>(done += count) / static_cast<double>(whole));
                                 }
                                 out.close();
                                 well = well && out.good();
                             }
                             if (well)
                                 std::filesystem::rename(partial, result, error);
                             else
                                 std::filesystem::remove(partial, error);
                             well = well && !error; });
        return well;
    }
}
