#include "MiniTest.h"
#include "runtime/gs/gs_shader_cache.h"

namespace
{
    // A folder of its own for each test, empty at the start and gone at the end.
    struct Folder
    {
        std::filesystem::path path = std::filesystem::temp_directory_path() / "ps2x_shader_cache_tests";
        Folder() { std::filesystem::remove_all(path); std::filesystem::create_directories(path); }
        ~Folder() { std::error_code ignored; std::filesystem::remove_all(path, ignored); }
        size_t files() const { return static_cast<size_t>(std::distance(std::filesystem::directory_iterator(path), {})); }
    };
}

void register_ps2_shader_cache_tests()
{
    MiniTest::Case("GsShaderCache", [](TestCase &tc)
    {
        tc.Run("the first time there is nothing", [](TestCase &t)
        {
            const Folder folder;
            GsShaderCache cache(folder.path / "shaders.bin");
            t.IsTrue(cache.load().empty(), "no file, no bytes");
            t.Equals(cache.size(), size_t{0}, "and it knows of none");
        });

        tc.Run("what was kept comes back at the next start, whatever its bytes", [](TestCase &t)
        {
            const Folder folder;
            const std::vector<uint8_t> bytes{0u, 13u, 10u, 26u, 255u, 0u, 32u};
            GsShaderCache first(folder.path / "shaders.bin");
            first.load();
            t.IsTrue(first.save(bytes), "written");
            GsShaderCache next(folder.path / "shaders.bin");
            t.IsTrue(next.load() == bytes, "the same bytes");
            t.Equals(folder.files(), size_t{1}, "and nothing else is left in the folder");
        });

        tc.Run("it is only written when the driver has added to it", [](TestCase &t)
        {
            const Folder folder;
            GsShaderCache cache(folder.path / "shaders.bin");
            cache.load();
            t.IsTrue(cache.save({1u, 2u, 3u}), "the first ones");
            t.IsFalse(cache.save({4u, 5u, 6u}), "no more than before");
            t.IsTrue(cache.save({1u, 2u, 3u, 4u}), "one more");
            GsShaderCache next(folder.path / "shaders.bin");
            t.IsTrue(next.load() == std::vector<uint8_t>{1u, 2u, 3u, 4u}, "the last ones stay");
        });

        tc.Run("without a path, or a folder for it, nothing is kept and nothing breaks", [](TestCase &t)
        {
            const Folder folder;
            GsShaderCache none;
            t.IsTrue(none.load().empty(), "nothing to read");
            t.IsFalse(none.save({1u}), "nowhere to write");
            GsShaderCache lost(folder.path / "no" / "such" / "folder" / "shaders.bin");
            t.IsFalse(lost.save({1u}), "no folder");
            t.Equals(folder.files(), size_t{0}, "nothing left behind");
        });
    });
}
