#pragma once

#include <filesystem>
#include <system_error>
#include <vector>

// Files of the host that take the place of those of the disc, for instance the texts of a game in another language: whatever has
// the same path in a folder of replacements as on the disc is read from there. Both the EE side and the drive of the IOP ask
// here, because they number the sectors of the disc together.
namespace ps2x::iop
{
    // The folders; the first one that has a file wins. They are set before the game starts and not touched while it runs.
    inline std::vector<std::filesystem::path> &discReplacements()
    {
        static std::vector<std::filesystem::path> folders;
        return folders;
    }

    // The file to read for `file`, which is one of the disc whose files begin at `root`.
    inline std::filesystem::path replacedDiscFile(const std::filesystem::path &file, const std::filesystem::path &root)
    {
        if (discReplacements().empty())
            return file;
        const std::filesystem::path relative = file.lexically_normal().lexically_relative(root.lexically_normal());
        if (relative.empty() || *relative.begin() == "..")
            return file;
        for (const std::filesystem::path &folder : discReplacements())
        {
            std::error_code error;
            if (const std::filesystem::path other = folder / relative; std::filesystem::is_regular_file(other, error))
                return other;
        }
        return file;
    }
}
