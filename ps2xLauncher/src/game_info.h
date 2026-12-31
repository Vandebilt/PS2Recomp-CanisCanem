#pragma once

#include "disc_image.h"
#include "fixes.h"
#include "sha256.h"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace launcher
{
    // What the launcher has to know of a game, from game/game.txt: the same launcher does for all of them.
    struct GameInfo
    {
        std::string title;
        std::string program;     // of the disc, as SLUS_212.69
        std::string programHash; // of the one that was recompiled: another one does not go with this executable
        std::string region;
        std::string run;         // the executable, from the folder of the launcher
        std::vector<std::pair<std::string, std::string>> variables; // that it is started with
    };

    inline std::string_view trimmed(std::string_view text)
    {
        const size_t first = text.find_first_not_of(" \t\r\n");
        return first == std::string_view::npos ? std::string_view{} : text.substr(first, text.find_last_not_of(" \t\r\n") - first + 1u);
    }

    // The lines "key = value" of a text, with the place of each: what goes before, the line, and how it ends.
    template <typename What>
    void forEachSetting(std::string_view text, What &&what)
    {
        for (size_t at = 0u; at < text.size();)
        {
            const size_t end = std::min(text.find('\n', at), text.size()), next = std::min(end + 1u, text.size());
            const std::string_view line = text.substr(at, end - at);
            const size_t equals = line.find('=');
            if (equals != std::string_view::npos && line[0] != '#')
                what(trimmed(line.substr(0u, equals)), trimmed(line.substr(equals + 1u)), at, next);
            at = next;
        }
    }

    inline std::optional<GameInfo> readGameInfo(std::string_view text)
    {
        GameInfo info;
        forEachSetting(text, [&](std::string_view key, std::string_view value, size_t, size_t)
                       {
                           if (key == "title")
                               info.title = value;
                           else if (key == "program")
                               info.program = value;
                           else if (key == "sha256")
                               std::ranges::transform(value, std::back_inserter(info.programHash), [](char c) { return c >= 'A' && c <= 'F' ? static_cast<char>(c + 32) : c; });
                           else if (key == "region")
                               info.region = value;
                           else if (key == "run")
                               info.run = value;
                           else if (key.starts_with("set "))
                               info.variables.emplace_back(trimmed(key.substr(4u)), value); });
        if (info.title.empty() || info.program.empty() || info.programHash.empty())
            return std::nullopt;
        return info;
    }

    // SLUS_212.69 is SLUS-21269 on the box.
    inline std::string serialOf(std::string program)
    {
        std::erase(program, '.');
        std::ranges::replace(program, '_', '-');
        return program;
    }

    inline std::string settingOf(std::string_view text, std::string_view key)
    {
        std::string found;
        forEachSetting(text, [&](std::string_view name, std::string_view value, size_t, size_t) { if (name == key) found = value; });
        return found;
    }

    // The same text with that setting, and all the others as they were.
    inline std::string withSetting(std::string text, std::string_view key, std::string_view value)
    {
        const std::string line = std::string(key) + " = " + std::string(value);
        std::optional<std::pair<size_t, size_t>> place;
        forEachSetting(text, [&](std::string_view name, std::string_view, size_t first, size_t next) { if (name == key) place = {first, next}; });
        if (place)
        {
            const std::string old = text.substr(place->first, place->second - place->first);
            const std::string ending = old.ends_with("\r\n") ? "\r\n" : "\n";
            return text.replace(place->first, old.size(), line + ending);
        }
        if (!text.empty() && text.back() != '\n')
            text += '\n';
        return text + line + '\n';
    }

    enum class Verdict
    {
        good,
        missing,    // there is no such file, or it cannot be read
        notDisc,
        compressed, // `detail`: with what
        cutShort,   // `missingBytes`
        otherGame,  // `detail`: the number of its disc
        changed     // it says that it is the game, but its files are others
    };

    struct Check
    {
        Verdict verdict = Verdict::missing;
        std::string detail;
        uint64_t missingBytes = 0;
    };

    // Whether an image is the one of the disc that this game was recompiled from.
    inline Check checkImage(const std::filesystem::path &path, const GameInfo &game, const std::vector<FixedFile> &fixes)
    {
        std::error_code error;
        if (!std::filesystem::is_regular_file(path, error))
            return {Verdict::missing};
        DiscImage disc(path);
        if (!disc.isDisc())
        {
            char start[8]{};
            if (disc.read(0u, start, sizeof(start)))
            {
                static constexpr std::pair<std::string_view, const char *> kKinds[] = {{"PK\x03\x04", "ZIP"}, {"7z\xBC\xAF", "7Z"}, {"Rar!", "RAR"}, {"CISO", "CSO"}, {"ZISO", "ZSO"}, {"MComprHD", "CHD"}, {"\x1F\x8B", "GZ"}};
                for (const auto &[magic, name] : kKinds)
                {
                    if (std::string_view(start, magic.size()) == magic)
                        return {Verdict::compressed, name};
                }
            }
            return {Verdict::notDisc};
        }
        if (disc.size() < disc.expectedSize())
            return {Verdict::cutShort, {}, disc.expectedSize() - disc.size()};

        const auto program = disc.readFile(game.program);
        if (!program)
        {
            // Every disc of the PS2 says in SYSTEM.CNF which program is the game: BOOT2 = cdrom0:\SLUS_212.69;1
            const auto config = disc.readFile("SYSTEM.CNF");
            std::string name = config ? settingOf(std::string_view(reinterpret_cast<const char *>(config->data()), config->size()), "BOOT2") : "";
            name.erase(0u, name.find_last_of("\\:/") + 1u);
            name.resize(std::min(name.find(';'), name.size()));
            return {Verdict::otherGame, serialOf(name)};
        }
        if (hexOf(sha256(program->data(), program->size())) != game.programHash)
            return {Verdict::changed};
        std::string last;
        for (const FixedFile &fix : fixes)
        {
            if (fix.source == last) // several are made of the same one
                continue;
            last = fix.source;
            const auto source = disc.readFile(fix.source);
            if (!source || sha256(source->data(), source->size()) != fix.sourceHash)
                return {Verdict::changed, fix.source};
        }
        return {Verdict::good};
    }
}
