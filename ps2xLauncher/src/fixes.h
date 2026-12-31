#pragma once

#include "disc_image.h"
#include "sha256.h"

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <vector>

namespace launcher
{
    // Some files of the game have to be a little different here: scripts that count pictures, modules that wait for the screen, texts in
    // another language. They are made on the computer of whoever plays, out of pieces of the file on their disc and of what is new, so
    // that nothing of the disc has to be handed out. tools/make_fixes.py writes them.
    struct FixPiece
    {
        static constexpr uint32_t kNew = 0xFFFFFFFFu;

        uint32_t length = 0;
        uint32_t from = kNew; // where in the file of the disc, or kNew: the next of what is added
    };

    struct FixedFile
    {
        std::string source, result; // in the disc, and in the folder of whoever plays
        uint32_t sourceSize = 0, size = 0;
        Digest sourceHash{}, hash{};
        std::vector<FixPiece> pieces;
        std::vector<uint8_t> added;
    };

    // "PS2XFIX1", how many files, and for each: its two paths, the sizes and digests of both, its pieces and what is added.
    inline std::optional<std::vector<FixedFile>> readFixes(const std::vector<uint8_t> &content)
    {
        size_t at = 0u;
        bool well = true;
        const auto take = [&](void *to, size_t count)
        {
            well = well && count <= content.size() - at;
            if (well && count != 0u)
                std::memcpy(to, content.data() + at, count);
            at += well ? count : 0u;
        };
        const auto number = [&]()
        {
            uint32_t value = 0u;
            take(&value, 4u);
            return value;
        };
        const auto sized = [&](auto &list)
        {
            const uint32_t count = number();
            well = well && count <= (content.size() - at) / sizeof(list[0]);
            list.resize(well ? count : 0u);
            take(list.data(), list.size() * sizeof(list[0]));
        };

        char magic[8]{};
        take(magic, sizeof(magic));
        if (!well || std::memcmp(magic, "PS2XFIX1", sizeof(magic)) != 0)
            return std::nullopt;
        std::vector<FixedFile> files;
        for (uint32_t left = number(); left != 0u && well; --left)
        {
            FixedFile &file = files.emplace_back();
            sized(file.source);
            sized(file.result);
            file.sourceSize = number();
            take(file.sourceHash.data(), file.sourceHash.size());
            file.size = number();
            take(file.hash.data(), file.hash.size());
            sized(file.pieces);
            sized(file.added);
            // Nobody writes outside of the folder.
            well = well && !file.result.empty() && file.result.find("..") == std::string::npos && file.result.find(':') == std::string::npos && file.result[0] != '/' && file.result[0] != '\\';
        }
        if (!well || at != content.size())
            return std::nullopt;
        return files;
    }

    // The file as it has to be, or nothing when `source` is not the one of the disc.
    inline std::optional<std::vector<uint8_t>> buildFixed(const FixedFile &fix, const std::vector<uint8_t> &source)
    {
        if (source.size() != fix.sourceSize || sha256(source.data(), source.size()) != fix.sourceHash)
            return std::nullopt;
        std::vector<uint8_t> result;
        result.reserve(fix.size);
        size_t added = 0u;
        for (const FixPiece &piece : fix.pieces)
        {
            const std::vector<uint8_t> &from = piece.from == FixPiece::kNew ? fix.added : source;
            const size_t first = piece.from == FixPiece::kNew ? std::exchange(added, added + piece.length) : piece.from;
            if (first > from.size() || piece.length > from.size() - first || piece.length > fix.size - result.size())
                return std::nullopt;
            result.insert(result.end(), from.begin() + static_cast<std::ptrdiff_t>(first), from.begin() + static_cast<std::ptrdiff_t>(first + piece.length));
        }
        if (result.size() != fix.size || sha256(result.data(), result.size()) != fix.hash)
            return std::nullopt;
        return result;
    }

    // All of them in `folder`, the first time and whenever they are others: `version` says which ones they are.
    inline bool prepareFixes(DiscImage &disc, const std::vector<FixedFile> &fixes, const std::string &version, const std::filesystem::path &folder, const Progress &progress)
    {
        std::error_code error;
        const std::filesystem::path mark = folder / "fixes.txt";
        std::string done;
        std::getline(std::ifstream(mark), done);
        bool ready = done == version;
        for (const FixedFile &fix : fixes)
            ready = ready && std::filesystem::file_size(folder / fix.result, error) == fix.size && !error;
        if (ready)
            return true;

        std::filesystem::remove(mark, error);
        for (size_t i = 0u; i < fixes.size(); ++i)
        {
            if (!progress(static_cast<double>(i) / static_cast<double>(fixes.size())))
                return false;
            const auto source = disc.readFile(fixes[i].source);
            const auto result = source ? buildFixed(fixes[i], *source) : std::nullopt;
            if (!result)
                return false;
            const std::filesystem::path path = folder / fixes[i].result;
            std::filesystem::create_directories(path.parent_path(), error);
            std::ofstream out(path, std::ios::binary);
            out.write(reinterpret_cast<const char *>(result->data()), static_cast<std::streamsize>(result->size()));
            out.close();
            if (!out.good())
                return false;
        }
        std::filesystem::create_directories(folder, error);
        std::ofstream out(mark, std::ios::binary);
        out << version << '\n';
        out.close();
        return out.good();
    }
}
