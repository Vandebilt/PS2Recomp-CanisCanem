#include "disc_image.h"
#include "fixes.h"
#include "game_info.h"
#include "sha256.h"

#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace
{
    using namespace launcher;

    int g_wrong = 0;

    void expect(bool condition, std::string_view message)
    {
        if (condition)
            return;
        std::cerr << "FAIL: " << message << '\n';
        ++g_wrong;
    }

    std::vector<uint8_t> bytesOf(std::string_view text) { return {text.begin(), text.end()}; }

    // A disc as the burning programs of the time made them: a folder is a list of records, each file ends in ";1" and starts in a sector.
    class DiscMaker
    {
    public:
        static constexpr size_t kSector = 2048u;

        DiscMaker() : m_bytes(kFirstFree * kSector, 0u) {}

        // A folder of the root with its files, or the files of the root itself when it has no name.
        void add(const std::string &folder, std::vector<std::pair<std::string, std::vector<uint8_t>>> files)
        {
            std::vector<std::pair<uint32_t, uint32_t>> places;
            for (const auto &file : files)
                places.emplace_back(place(file.second), static_cast<uint32_t>(file.second.size()));
            std::vector<uint8_t> records;
            // Every folder begins with itself and the one that it is in.
            const uint32_t here = static_cast<uint32_t>(m_bytes.size() / kSector);
            for (const char *name : {"\0", "\1"})
                put(records, std::string(name, 1u), here, static_cast<uint32_t>(kSector), true);
            for (size_t i = 0u; i < files.size(); ++i)
                put(records, files[i].first + ";1", places[i].first, places[i].second, false);
            if (folder.empty())
            {
                m_root.insert(m_root.end(), records.begin(), records.end());
                return;
            }
            // Its records are in sectors of their own, and none goes over the end of one.
            const uint32_t at = place(records);
            put(m_root, folder, at, static_cast<uint32_t>((records.size() + kSector - 1u) / kSector * kSector), true);
        }

        std::vector<uint8_t> finish()
        {
            const uint32_t root = place(m_root);
            uint8_t *volume = m_bytes.data() + 16u * kSector;
            volume[0] = 1u;
            std::memcpy(volume + 1, "CD001", 5u);
            const uint32_t sectors = static_cast<uint32_t>(m_bytes.size() / kSector), size = static_cast<uint32_t>(kSector);
            std::memcpy(volume + 80, &sectors, 4u);
            volume[156] = 34u;
            std::memcpy(volume + 156 + 2, &root, 4u);
            std::memcpy(volume + 156 + 10, &size, 4u);
            volume[156 + 25] = 2u;
            volume[156 + 32] = 1u;
            return m_bytes;
        }

    private:
        static constexpr size_t kFirstFree = 20u;

        uint32_t place(const std::vector<uint8_t> &content)
        {
            const uint32_t sector = static_cast<uint32_t>(m_bytes.size() / kSector);
            m_bytes.insert(m_bytes.end(), content.begin(), content.end());
            m_bytes.resize((m_bytes.size() + kSector - 1u) / kSector * kSector, 0u);
            return sector;
        }

        static void put(std::vector<uint8_t> &records, const std::string &name, uint32_t sector, uint32_t size, bool folder)
        {
            const size_t length = (33u + name.size() + 1u) & ~size_t{1u};
            if (records.size() / kSector != (records.size() + length - 1u) / kSector)
                records.resize((records.size() / kSector + 1u) * kSector, 0u);
            const size_t at = records.size();
            records.resize(at + length, 0u);
            records[at] = static_cast<uint8_t>(length);
            std::memcpy(&records[at + 2u], &sector, 4u);
            std::memcpy(&records[at + 10u], &size, 4u);
            records[at + 25u] = folder ? 2u : 0u;
            records[at + 32u] = static_cast<uint8_t>(name.size());
            std::memcpy(&records[at + 33u], name.data(), name.size());
        }

        std::vector<uint8_t> m_bytes, m_root;
    };

    class Place
    {
    public:
        Place() : m_path(std::filesystem::temp_directory_path() / "ps2x launcher tests")
        {
            std::filesystem::remove_all(m_path);
            std::filesystem::create_directories(m_path);
        }
        ~Place()
        {
            std::error_code ignored;
            std::filesystem::remove_all(m_path, ignored);
        }
        std::filesystem::path write(const char *name, const std::vector<uint8_t> &content) const
        {
            std::ofstream(m_path / name, std::ios::binary).write(reinterpret_cast<const char *>(content.data()), static_cast<std::streamsize>(content.size()));
            return m_path / name;
        }
        const std::filesystem::path &path() const { return m_path; }

    private:
        std::filesystem::path m_path;
    };

    const std::vector<uint8_t> kProgram = bytesOf("the program of the game");
    const std::vector<uint8_t> kScripts = bytesOf("wait(33) this part is the same in both, and long enough to be worth it. wait(33) the end");

    std::vector<uint8_t> goodDisc(const std::vector<uint8_t> &program = kProgram, const std::string &name = "SLUS_999.99")
    {
        DiscMaker maker;
        // More files than the records of one sector, for the folder to go on in the next.
        std::vector<std::pair<std::string, std::vector<uint8_t>>> many;
        for (int i = 0; i < 80; ++i)
            many.emplace_back("FILE" + std::to_string(i) + ".DAT", std::vector<uint8_t>(static_cast<size_t>(i) + 1u, static_cast<uint8_t>(i)));
        maker.add("MODELS", many);
        maker.add("SCRIPTS", {{"SCRIPTS.IMG", kScripts}});
        maker.add("", {{"SYSTEM.CNF", bytesOf("BOOT2 = cdrom0:\\" + name + ";1\r\nVER = 1.01\r\nVMODE = NTSC\r\n")}, {name, program}});
        return maker.finish();
    }

    // As tools/make_fixes.py writes them.
    std::vector<uint8_t> writeFixes(const std::vector<FixedFile> &files)
    {
        std::vector<uint8_t> content = bytesOf("PS2XFIX1");
        const auto put = [&](const void *from, size_t count)
        { content.insert(content.end(), static_cast<const uint8_t *>(from), static_cast<const uint8_t *>(from) + count); };
        const auto number = [&](size_t value)
        { const uint32_t four = static_cast<uint32_t>(value); put(&four, 4u); };
        number(files.size());
        for (const FixedFile &file : files)
        {
            for (const std::string *path : {&file.source, &file.result})
            {
                number(path->size());
                put(path->data(), path->size());
            }
            number(file.sourceSize);
            put(file.sourceHash.data(), file.sourceHash.size());
            number(file.size);
            put(file.hash.data(), file.hash.size());
            number(file.pieces.size());
            put(file.pieces.data(), file.pieces.size() * sizeof(FixPiece));
            number(file.added.size());
            put(file.added.data(), file.added.size());
        }
        return content;
    }

    GameInfo game()
    {
        GameInfo info;
        info.title = "A Game";
        info.program = "SLUS_999.99";
        info.programHash = hexOf(sha256(kProgram.data(), kProgram.size()));
        return info;
    }

    FixedFile scriptsFix()
    {
        // "wait(33)" becomes "wait(6)" the first time, and all the rest comes from the disc.
        FixedFile fix;
        fix.source = "SCRIPTS/SCRIPTS.IMG";
        fix.result = "fixes/144/SCRIPTS/SCRIPTS.IMG";
        fix.sourceSize = static_cast<uint32_t>(kScripts.size());
        fix.sourceHash = sha256(kScripts.data(), kScripts.size());
        fix.pieces = {{5u, 0u}, {1u, FixPiece::kNew}, {fix.sourceSize - 7u, 7u}};
        fix.added = bytesOf("6");
        const std::vector<uint8_t> result = bytesOf("wait(6) this part is the same in both, and long enough to be worth it. wait(33) the end");
        fix.size = static_cast<uint32_t>(result.size());
        fix.hash = sha256(result.data(), result.size());
        return fix;
    }

    void theDigestIsTheOneOfTheStandard()
    {
        const auto of = [](const std::string &text) { return hexOf(sha256(text.data(), text.size())); };
        expect(of("") == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855", "the digest of nothing");
        expect(of("abc") == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad", "the digest of abc");
        expect(of("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq") == "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1", "the digest of two blocks");
        expect(of(std::string(1000000u, 'a')) == "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0", "the digest of a million letters");
    }

    void filesAreReadOutOfTheImage()
    {
        const Place place;
        DiscImage disc(place.write("disc.iso", goodDisc()));
        expect(disc.isDisc(), "the image of a disc is one");
        expect(disc.readFile("SLUS_999.99") == kProgram, "a file of the root");
        expect(disc.readFile("scripts\\scripts.img") == kScripts, "a file of a folder, however its name is written");
        expect(disc.readFile("MODELS/FILE79.DAT") == std::vector<uint8_t>(80u, 79u), "a file whose record is in the second sector of its folder");
        expect(!disc.readFile("MODELS/FILE80.DAT").has_value() && !disc.readFile("MODELS").has_value() && !disc.readFile("NONE/FILE1.DAT").has_value(), "what is not there is not found");

        size_t files = 0u, size = 0u;
        disc.forEachFile([&](const std::string &path, const DiscImage::Entry &entry)
                         { ++files; size += entry.size; expect(disc.find(path).has_value(), "every file that is listed can be found"); });
        size_t expected = kProgram.size() + kScripts.size() + disc.readFile("SYSTEM.CNF")->size();
        for (size_t i = 0u; i < 80u; ++i)
            expected += i + 1u;
        expect(files == 83u && size == expected, "all the files of the disc are listed, once each");
    }

    void whatIsNotTheRightDiscIsToldApart()
    {
        const Place place;
        const auto verdict = [&](const std::vector<uint8_t> &content, const std::vector<FixedFile> &fixes = {})
        { return checkImage(place.write("chosen.iso", content), game(), fixes); };
        const auto starting = [](std::string_view magic)
        { std::vector<uint8_t> file(40000u, 0u); std::memcpy(file.data(), magic.data(), magic.size()); return file; };

        expect(verdict(goodDisc(), {scriptsFix()}).verdict == Verdict::good, "the right disc is good");
        expect(checkImage(place.path() / "none.iso", game(), {}).verdict == Verdict::missing, "a file that is not there");
        expect(verdict({}).verdict == Verdict::notDisc && verdict(bytesOf("hello")).verdict == Verdict::notDisc && verdict(starting("")).verdict == Verdict::notDisc, "other files are not discs");

        const Check zip = verdict(starting("PK\x03\x04"));
        expect(zip.verdict == Verdict::compressed && zip.detail == "ZIP", "a compressed file says which kind it is");
        expect(verdict(starting("7z\xBC\xAF\x27\x1C")).detail == "7Z" && verdict(starting("Rar!")).detail == "RAR" && verdict(starting("CISO")).detail == "CSO" && verdict(starting("MComprHD")).detail == "CHD", "and so do the others");

        std::vector<uint8_t> half = goodDisc();
        half.resize(half.size() - 3u * 2048u);
        const Check cut = verdict(half);
        expect(cut.verdict == Verdict::cutShort && cut.missingBytes == 3u * 2048u, "an image that was cut short says how much of it is missing");

        const Check other = verdict(goodDisc(kProgram, "SLES_123.45"));
        expect(other.verdict == Verdict::otherGame && other.detail == "SLES-12345", "the disc of another game says which one it is");
        expect(verdict(goodDisc(bytesOf("the program, changed   "))).verdict == Verdict::changed, "a program that was changed is not the one that was recompiled");

        FixedFile fix = scriptsFix();
        fix.sourceHash[0] ^= 1u;
        expect(verdict(goodDisc(), {fix}).verdict == Verdict::changed, "nor is a disc whose files the fixes do not know");
    }

    void aFixedFileIsMadeOfTheDiscAndOfWhatIsNew()
    {
        const FixedFile fix = scriptsFix();
        const auto built = buildFixed(fix, kScripts);
        expect(built.has_value() && std::string(built->begin(), built->end()) == "wait(6) this part is the same in both, and long enough to be worth it. wait(33) the end", "the pieces of the disc and what is new make the file");
        expect(!buildFixed(fix, bytesOf("something else")).has_value(), "with another file of the disc there is none");

        const auto read = readFixes(writeFixes({fix, fix}));
        expect(read.has_value() && read->size() == 2u && (*read)[1].result == fix.result && buildFixed((*read)[1], kScripts) == built, "the fixes come out of their file as they went in");

        FixedFile wrong = fix;
        wrong.hash[5] ^= 1u;
        expect(!buildFixed(wrong, kScripts).has_value(), "a result that is not the expected one is not given");
        wrong = fix;
        wrong.pieces[2].from = 0xFFFFFFF0u;
        expect(!buildFixed(wrong, kScripts).has_value(), "nor one with pieces from outside of the file");
        wrong = fix;
        wrong.pieces[1].length = 2u;
        expect(!buildFixed(wrong, kScripts).has_value(), "nor one that needs more than there is");

        const std::vector<uint8_t> whole = writeFixes({fix});
        for (size_t length = 0u; length < whole.size(); ++length)
        {
            if (readFixes({whole.begin(), whole.begin() + static_cast<std::ptrdiff_t>(length)}).has_value())
                expect(false, "fixes that were cut short are not read");
        }
        wrong = fix;
        wrong.result = "../outside.img";
        expect(!readFixes(writeFixes({wrong})).has_value(), "no fix is written outside of its folder");
        wrong.result = "C:/outside.img";
        expect(!readFixes(writeFixes({wrong})).has_value(), "nor in another drive");
    }

    void theFixedFilesAreMadeOnce()
    {
        const Place place;
        DiscImage disc(place.write("disc.iso", goodDisc()));
        const std::filesystem::path folder = place.path() / "player", result = folder / "fixes/144/SCRIPTS/SCRIPTS.IMG";
        const std::vector<FixedFile> fixes = {scriptsFix()};
        int steps = 0;
        const Progress progress = [&](double) { ++steps; return true; };
        const auto content = [&]() { std::ifstream in(result, std::ios::binary); return std::string(std::istreambuf_iterator<char>(in), {}); };

        expect(prepareFixes(disc, fixes, "one", folder, progress) && steps == 1 && content().starts_with("wait(6)"), "the first time they are made");
        expect(prepareFixes(disc, fixes, "one", folder, progress) && steps == 1, "the second time there is nothing to do");
        std::filesystem::remove(result);
        expect(prepareFixes(disc, fixes, "one", folder, progress) && steps == 2 && content().starts_with("wait(6)"), "one that is gone is made again");
        expect(prepareFixes(disc, fixes, "two", folder, progress) && steps == 3, "and all of them when they are others");
        FixedFile wrong = scriptsFix();
        wrong.sourceHash[0] ^= 1u;
        expect(!prepareFixes(disc, {wrong}, "three", folder, progress) && !prepareFixes(disc, {wrong}, "three", folder, progress), "what could not be made is not taken for ready the next time");
    }

    void theDiscCanBeCopiedToAFolder()
    {
        const Place place;
        DiscImage disc(place.write("disc.iso", goodDisc()));
        const std::filesystem::path folder = place.path() / "disc";
        double last = 0.0;
        int steps = 0;
        const Progress progress = [&](double part) { expect(part >= last, "what is done only grows"); last = part; ++steps; return true; };
        expect(!copyDisc(disc, folder, [&](double part) { return part < 0.5; }), "whoever plays can leave it halfway");
        expect(copyDisc(disc, folder, progress) && last == 1.0 && steps < 83, "and go on from there");
        size_t same = 0u;
        disc.forEachFile([&](const std::string &path, const DiscImage::Entry &)
                         {
                             std::ifstream in(folder / path, std::ios::binary);
                             const std::string copied(std::istreambuf_iterator<char>(in), {});
                             same += disc.readFile(path) == std::vector<uint8_t>(copied.begin(), copied.end()) ? 1u : 0u; });
        expect(same == 83u, "every file is as in the disc");
        size_t files = 0u;
        for (const auto &entry : std::filesystem::recursive_directory_iterator(folder))
            files += entry.is_regular_file() ? 1u : 0u;
        expect(files == 83u, "and nothing else is left there");
    }

    void theGameSaysWhatItNeeds()
    {
        const auto info = readGameInfo("# a comment\r\ntitle = Bully\r\nprogram=SLUS_212.69\nsha256 = AB12\nregion = US\nrun = game/ps2EntryRunner.exe\nset PS2X_CAMERA_CURVE = 71,2.69\nset PS2X_PERF_LOG = 1\nunknown = 3\n");
        expect(info.has_value() && info->title == "Bully" && info->program == "SLUS_212.69" && info->programHash == "ab12" && info->region == "US" && info->run == "game/ps2EntryRunner.exe", "what is said of the game");
        expect(info.has_value() && info->variables.size() == 2u && info->variables[0].first == "PS2X_CAMERA_CURVE" && info->variables[0].second == "71,2.69", "and what it is started with");
        expect(info.has_value() && serialOf(info->program) == "SLUS-21269", "the number of the disc as its box has it");
        expect(!readGameInfo("title = Bully\n").has_value(), "a game without a program is none");
    }

    void onlyTheSettingThatIsChosenChanges()
    {
        const std::string before = "language = 2\r\nvolume = 80\r\nkey_cross = 32 340\r\n";
        expect(settingOf(before, "volume") == "80" && settingOf(before, "key_cross") == "32 340" && settingOf(before, "vol").empty() && settingOf("", "volume").empty(), "a setting is read");
        expect(withSetting(before, "language", "1") == "language = 1\r\nvolume = 80\r\nkey_cross = 32 340\r\n", "the one that is chosen changes, and the rest stays as it was");
        expect(withSetting("volume = 80", "language", "1") == "volume = 80\nlanguage = 1\n", "one that was not there is added at the end");
        expect(withSetting("", "language", "1") == "language = 1\n", "and so it is in an empty file");
    }
}

int main()
{
    theDigestIsTheOneOfTheStandard();
    filesAreReadOutOfTheImage();
    whatIsNotTheRightDiscIsToldApart();
    aFixedFileIsMadeOfTheDiscAndOfWhatIsNew();
    theFixedFilesAreMadeOnce();
    theDiscCanBeCopiedToAFolder();
    theGameSaysWhatItNeeds();
    onlyTheSettingThatIsChosenChanges();
    std::cout << (g_wrong == 0 ? "launcher: all as expected\n" : "launcher: " + std::to_string(g_wrong) + " wrong\n");
    return g_wrong == 0 ? 0 : 1;
}
