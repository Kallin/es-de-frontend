//  SPDX-License-Identifier: MIT
//
//  ES-DE Frontend
//  FileSystemUtilTests.cpp
//
//  Automated unit tests for lexical and filesystem path utilities.
//

#include "utils/FileSystemUtil.h"
#include "utils/PlatformUtil.h"

#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string>

namespace Utils
{
    namespace Platform
    {
        int runSystemCommand(const std::string& /*cmdUtf8*/, bool /*blocking*/) { return 0; }
        void emergencyShutdown() { std::abort(); }

    } // namespace Platform

} // namespace Utils

namespace
{
    int gFailures {0};

    void expectEqual(const std::string& actual, const std::string& expected, const char* label)
    {
        if (actual != expected) {
            std::cerr << "[FAIL] " << label << ": expected \"" << expected << "\", got \"" << actual
                      << "\"\n";
            ++gFailures;
        }
    }

    void expectBool(bool actual, bool expected, const char* label)
    {
        if (actual != expected) {
            std::cerr << "[FAIL] " << label << ": expected " << (expected ? "true" : "false")
                      << ", got " << (actual ? "true" : "false") << "\n";
            ++gFailures;
        }
    }

    void testStripExtensionAndGetStem()
    {
        using namespace Utils::FileSystem;

        expectEqual(stripExtension("/roms/snes/Chrono Trigger (USA).sfc"), "Chrono Trigger (USA)",
                    "stripExtension standard ROM path");
        expectEqual(stripExtension("/roms/gba/Pokemon Emerald (USA) (Rev 1.1).gba"),
                    "Pokemon Emerald (USA) (Rev 1.1)", "stripExtension multi-dot ROM filename");
        expectEqual(stripExtension("/roms/scummvm/monkey1"), "monkey1",
                    "stripExtension extensionless filename");
        expectEqual(stripExtension("."), ".", "stripExtension dot placeholder");

        // Verify directory-as-file (.m3u) behavior between getStem() and stripExtension().
        const std::filesystem::path tempBase {std::filesystem::temp_directory_path() /
                                              "esde_fs_util_tests"};
        const std::string tempRoot {getGenericPath(tempBase.generic_string())};
        removeDirectory(tempRoot, true);
        createDirectory(tempRoot);

        const std::string m3uDir {tempRoot + "/Final Fantasy VII (USA).m3u"};
        const std::string chdFile {tempRoot + "/Final Fantasy VII (USA).chd"};
        createDirectory(m3uDir);
        createEmptyFile(std::filesystem::path {chdFile});

        expectEqual(getStem(m3uDir), "Final Fantasy VII (USA).m3u",
                    "getStem preserves extension on directory-as-file");
        expectEqual(stripExtension(m3uDir), "Final Fantasy VII (USA)",
                    "stripExtension strips extension lexically without stat");
        expectEqual(getStem(chdFile), "Final Fantasy VII (USA)",
                    "getStem strips extension on regular file");

        removeDirectory(tempRoot, true);
    }

    void testResolveRelativePathKnownDirectory()
    {
        using namespace Utils::FileSystem;

        expectEqual(resolveRelativePathKnownDirectory("./Super Metroid (Japan, USA).sfc",
                                                      "/Volumes/nas/roms/snes", false),
                    "/Volumes/nas/roms/snes/Super Metroid (Japan, USA).sfc",
                    "resolveRelativePathKnownDirectory direct child without existing mount");
        expectEqual(resolveRelativePathKnownDirectory("./Multi/Disc 1.chd",
                                                      "/Volumes/nas/roms/psx/", false),
                    "/Volumes/nas/roms/psx/Multi/Disc 1.chd",
                    "resolveRelativePathKnownDirectory trailing slash normalized");
        expectEqual(resolveRelativePathKnownDirectory("./roms/nes/Contra.nes", "/", false),
                    "/roms/nes/Contra.nes", "resolveRelativePathKnownDirectory root base dir");
        expectEqual(resolveRelativePathKnownDirectory("/Volumes/nas/roms/nes/Contra.nes",
                                                      "/Volumes/nas/roms/nes", false),
                    "/Volumes/nas/roms/nes/Contra.nes",
                    "resolveRelativePathKnownDirectory leaves absolute path unchanged");
        expectEqual(resolveRelativePathKnownDirectory("", "/Volumes/nas/roms/nes", false), "",
                    "resolveRelativePathKnownDirectory empty path");

        const std::string previousHome {getHomePath()};
        setHomePath("/tmp/esde_home_test");
        expectEqual(resolveRelativePathKnownDirectory("~/ROMs/gb/Tetris.gb", "/roms/gb", true),
                    "/tmp/esde_home_test/ROMs/gb/Tetris.gb",
                    "resolveRelativePathKnownDirectory expands home when allowed");
        expectEqual(resolveRelativePathKnownDirectory("~/ROMs/gb/Tetris.gb", "/roms/gb", false),
                    "~/ROMs/gb/Tetris.gb",
                    "resolveRelativePathKnownDirectory preserves tilde when allowHome is false");
        setHomePath(previousHome);
    }

    void testRemoveCommonPathKnownDirectory()
    {
        using namespace Utils::FileSystem;

        bool contains {false};
        expectEqual(removeCommonPathKnownDirectory("/Volumes/nas/roms/snes/EarthBound (USA).sfc",
                                                   "/Volumes/nas/roms/snes", contains),
                    "EarthBound (USA).sfc", "removeCommonPathKnownDirectory direct child");
        expectBool(contains, true, "removeCommonPathKnownDirectory direct child contains");

        expectEqual(removeCommonPathKnownDirectory("/Volumes/nas/roms/psx/RPG/Xenogears (USA).m3u",
                                                   "/Volumes/nas/roms/psx/", contains),
                    "RPG/Xenogears (USA).m3u", "removeCommonPathKnownDirectory nested subfolder");
        expectBool(contains, true, "removeCommonPathKnownDirectory nested subfolder contains");

        expectEqual(removeCommonPathKnownDirectory("/Volumes/nas/roms/gba/Metroid Fusion.gba",
                                                   "/Volumes/nas/roms/gb", contains),
                    "/Volumes/nas/roms/gba/Metroid Fusion.gba",
                    "removeCommonPathKnownDirectory rejects sibling prefix collision");
        expectBool(contains, false, "removeCommonPathKnownDirectory sibling prefix contains=false");

        expectEqual(removeCommonPathKnownDirectory("/Volumes/nas/roms/snes",
                                                   "/Volumes/nas/roms/snes", contains),
                    "", "removeCommonPathKnownDirectory exact root match");
        expectBool(contains, true, "removeCommonPathKnownDirectory exact root contains");
    }

    void testHasDotFileName()
    {
        using namespace Utils::FileSystem;

        expectBool(hasDotFileName("/Volumes/nas/roms/snes/.DS_Store"), true,
                   "hasDotFileName macOS metadata file");
        expectBool(hasDotFileName("/Volumes/nas/roms/snes/._Chrono Trigger.sfc"), true,
                   "hasDotFileName AppleDouble file");
        expectBool(hasDotFileName("/Volumes/nas/roms/.stversions/Chrono Trigger.sfc"), false,
                   "hasDotFileName normal file inside hidden parent");
        expectBool(hasDotFileName(getParent("/Volumes/nas/roms/.stversions/Chrono Trigger.sfc")),
                   true, "hasDotFileName detects hidden parent folder via getParent");
        expectBool(hasDotFileName("/Volumes/nas/roms/snes/Chrono Trigger (USA).sfc"), false,
                   "hasDotFileName regular game file");
    }

} // namespace

int main()
{
    testStripExtensionAndGetStem();
    testResolveRelativePathKnownDirectory();
    testRemoveCommonPathKnownDirectory();
    testHasDotFileName();

    if (gFailures != 0) {
        std::cerr << gFailures << " test assertion(s) failed.\n";
        return EXIT_FAILURE;
    }

    std::cout << "All FileSystemUtilTests assertions passed.\n";
    return EXIT_SUCCESS;
}
