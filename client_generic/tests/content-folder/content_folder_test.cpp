// Tests for changing the content folder (#603, #925): PathManager's checks, moving the
// content (rename on one disk, copy to another, running out of room partway,
// cancelling), and falling back to the default folder when the chosen one is missing.
//
//     content_folder_test <work folder> [<folder on a small, separate volume>]
//
// The cases that need another disk run only when the second folder is given; run.py
// makes one on a RAM disk on macOS.

#include "PathManager.h"
#include "Settings.h"

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <chrono>
#include <functional>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;
using Cache::PathManager;

static int g_failures = 0;
static std::string g_case;

#define CHECK(cond)                                                                     \
    do {                                                                                \
        if (!(cond)) {                                                                  \
            std::fprintf(stderr, "FAIL [%s] %s:%d: %s\n", g_case.c_str(), __FILE__,      \
                         __LINE__, #cond);                                              \
            g_failures++;                                                               \
        }                                                                               \
    } while (0)

static void WriteFile(const fs::path& p, std::size_t bytes, char fill = 'x') {
    fs::create_directories(p.parent_path());
    std::ofstream out(p, std::ios::binary);
    std::string chunk(1024 * 1024, fill);
    while (bytes > 0) {
        const std::size_t n = bytes < chunk.size() ? bytes : chunk.size();
        out.write(chunk.data(), static_cast<std::streamsize>(n));
        bytes -= n;
    }
}

// Makes a folder unwritable, or writable again. On Windows the read-only attribute
// doesn't stop anyone creating files in a folder; denying the user the right to add
// files does, as for a folder in Program Files or a read-only share.
static void SetWritable(const fs::path& folder, bool writable) {
#ifdef _WIN32
    const std::string command =
        "icacls \"" + folder.string() + "\" " +
        (writable ? std::string("/remove:d *S-1-1-0") : std::string("/deny *S-1-1-0:(AD,WD)")) +
        " >nul";
    if (std::system(command.c_str()) != 0)
        std::fprintf(stderr, "icacls failed: %s\n", command.c_str());
#else
    fs::permissions(folder, writable ? fs::perms::owner_all
                                     : fs::perms::owner_read | fs::perms::owner_exec);
#endif
}

static bool Contains(const std::string& haystack, const char* needle) {
    return haystack.find(needle) != std::string::npos;
}

// A content folder: three dreams, metadata, the indexes, and a file of the user's
// that isn't content and must stay put.
static void MakeContent(const fs::path& root, std::size_t dreamBytes) {
    WriteFile(root / "mp4" / "a.mp4", dreamBytes, 'a');
    WriteFile(root / "mp4" / "b.mp4", dreamBytes, 'b');
    WriteFile(root / "mp4" / "c.mp4", dreamBytes, 'c');
    WriteFile(root / "json" / "dream" / "a.json", 100);
    WriteFile(root / "json" / "playlist" / "playlist_0.json", 100);
    WriteFile(root / "diskcached.json", 50);
    WriteFile(root / "history.json", 50);
    WriteFile(root / "evicted_uuids.json", 50);
    WriteFile(root / "notes.txt", 10);
}

static bool HasAllContent(const fs::path& root, std::size_t dreamBytes) {
    for (const char* name : {"a.mp4", "b.mp4", "c.mp4"}) {
        std::error_code ec;
        if (fs::file_size(root / "mp4" / name, ec) != dreamBytes || ec)
            return false;
    }
    return fs::exists(root / "json" / "dream" / "a.json") &&
           fs::exists(root / "json" / "playlist" / "playlist_0.json") &&
           fs::exists(root / "diskcached.json") && fs::exists(root / "history.json") &&
           fs::exists(root / "evicted_uuids.json");
}

static bool HasNoContent(const fs::path& root) {
    for (const char* entry : {"mp4", "json", "diskcached.json", "history.json", "evicted_uuids.json"})
        if (fs::exists(root / entry))
            return false;
    return true;
}

static void Fresh(const fs::path& p) {
    fs::remove_all(p);
    fs::create_directories(p);
}

constexpr std::size_t MB = 1024 * 1024;

static void TestSameDisk(const fs::path& work) {
    g_case = "same disk";
    const fs::path from = work / "from", to = work / "to";
    Fresh(from);
    Fresh(to);
    MakeContent(from, MB);
    // An empty mp4 folder at the destination, as an earlier run there leaves, is no
    // obstacle.
    fs::create_directories(to / "mp4");

    CHECK(PathManager::checkMoveDestination(from, to).empty());
    CHECK(PathManager::contentSize(from) >= 3 * MB);
    const auto result = PathManager::moveContent(from, to);
    CHECK(result.ok);
    CHECK(HasAllContent(to, MB));
    CHECK(HasNoContent(from));
    CHECK(fs::exists(from / "notes.txt"));
    CHECK(!fs::exists(to / "notes.txt"));
}

static void TestRefusals(const fs::path& work) {
    g_case = "refusals";
    const fs::path from = work / "from", to = work / "to";
    Fresh(from);
    Fresh(to);
    MakeContent(from, MB);

    // The same folder, spelled differently.
    CHECK(PathManager::sameFolder(from, work / "to" / ".." / "from"));
    CHECK(Contains(PathManager::checkMoveDestination(from, work / "to" / ".." / "from"), "already"));

    // Inside what moves.
    fs::create_directories(from / "mp4" / "inner");
    CHECK(Contains(PathManager::checkMoveDestination(from, from / "mp4" / "inner"), "outside"));
    CHECK(Contains(PathManager::checkMoveDestination(from, from / "json"), "outside"));
    fs::remove_all(from / "mp4" / "inner");

    // Missing.
    CHECK(Contains(PathManager::checkFolder(work / "missing"), "can't be found"));
    CHECK(!PathManager::moveContent(from, work / "missing").ok);

    // A destination that already has content: nothing moves.
    MakeContent(to, MB);
    CHECK(PathManager::hasContent(to));
    const auto result = PathManager::moveContent(from, to);
    CHECK(!result.ok);
    CHECK(Contains(result.error, "already has"));
    CHECK(HasAllContent(from, MB));

    // A folder that can't be written.
    const fs::path locked = work / "locked";
    Fresh(locked);
    SetWritable(locked, false);
    CHECK(Contains(PathManager::checkFolder(locked), "Can't write"));
    SetWritable(locked, true);
}

// The content loose in a folder (as when the data folder itself was chosen) moves into
// a new folder inside it.
static void TestIntoSubfolder(const fs::path& work) {
    g_case = "into a subfolder";
    const fs::path from = work / "from", to = from / "content";
    Fresh(from);
    MakeContent(from, MB);
    fs::create_directories(to);

    CHECK(PathManager::checkMoveDestination(from, to).empty());
    CHECK(PathManager::moveContent(from, to).ok);
    CHECK(HasAllContent(to, MB));
    CHECK(HasNoContent(from));
}

static void TestOtherDisk(const fs::path& work, const fs::path& volume) {
    g_case = "other disk";
    const fs::path from = work / "from", to = volume / "to";
    Fresh(from);
    Fresh(to);
    MakeContent(from, 4 * MB);

    std::vector<std::uintmax_t> seen;
    const auto result = PathManager::moveContent(
        from, to, [&](std::uintmax_t done, std::uintmax_t total) {
            seen.push_back(done);
            CHECK(done <= total);
            return true;
        });
    CHECK(result.ok);
    CHECK(HasAllContent(to, 4 * MB));
    CHECK(HasNoContent(from));
    CHECK(fs::exists(from / "notes.txt"));
    CHECK(seen.size() >= 3);  // progress is reported as files are copied
    fs::remove_all(to);
}

static void TestNotEnoughRoom(const fs::path& work, const fs::path& volume) {
    g_case = "not enough room";
    const fs::path from = work / "from", to = volume / "to";
    Fresh(from);
    Fresh(to);
    // More than the whole volume: refused before anything is copied.
    const auto free = fs::space(volume).available;
    MakeContent(from, static_cast<std::size_t>(free / 3 + MB));

    bool copied = false;
    const auto result = PathManager::moveContent(from, to, [&](std::uintmax_t, std::uintmax_t) {
        copied = true;
        return true;
    });
    CHECK(!result.ok);
    CHECK(Contains(result.error, "isn't enough room"));
    CHECK(result.noSpace);
    CHECK(result.errorPath == to);
    CHECK(!copied);
    CHECK(HasNoContent(to));
    CHECK(fs::exists(from / "mp4" / "c.mp4"));
    fs::remove_all(to);
    fs::remove_all(from);
}

static void TestRunsOutPartway(const fs::path& work, const fs::path& volume) {
    g_case = "runs out partway";
    const fs::path from = work / "from", to = volume / "to";
    Fresh(from);
    Fresh(to);
    MakeContent(from, 4 * MB);

    // Once the first file is copied, something else fills the disk.
    const fs::path filler = volume / "filler.bin";
    bool filled = false;
    const auto result = PathManager::moveContent(from, to, [&](std::uintmax_t, std::uintmax_t) {
        if (!filled) {
            filled = true;
            const auto free = fs::space(volume).available;
            WriteFile(filler, static_cast<std::size_t>(free > MB ? free - MB : 0));
        }
        return true;
    });
    CHECK(filled);
    CHECK(!result.ok);
    CHECK(!result.cancelled);
    CHECK(Contains(result.error, "ran out of space"));
    CHECK(result.noSpace);
    CHECK(result.errorPath == to);
    CHECK(HasNoContent(to));       // the partial copy is gone
    CHECK(HasAllContent(from, 4 * MB));  // and the originals untouched
    const auto filledFree = fs::space(volume).available;
    fs::remove(filler);
    fs::remove_all(to);
    // On Windows a deleted file's space comes back only once every handle on it is
    // closed, and Defender may still be scanning a file this new and big: wait, so the
    // next case doesn't find the disk still full.
    for (int i = 0; i < 600 && fs::space(volume).available < filledFree + 100 * MB; i++)
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
}

static void TestCancel(const fs::path& work, const fs::path& volume) {
    g_case = "cancel";
    const fs::path from = work / "from", to = volume / "to";
    Fresh(from);
    Fresh(to);
    MakeContent(from, 4 * MB);

    int calls = 0;
    const auto result = PathManager::moveContent(from, to, [&](std::uintmax_t, std::uintmax_t) {
        return ++calls < 2;
    });
    CHECK(!result.ok);
    CHECK(result.cancelled);
    if (!result.cancelled)
        std::fprintf(stderr, "  error: %s\n", result.error.c_str());
    CHECK(HasNoContent(to));
    CHECK(HasAllContent(from, 4 * MB));
    fs::remove_all(to);
}

// Last: PathManager's paths are read once, at its first use.
static void TestMissingFolderAtStartup(const fs::path& work) {
    g_case = "missing at startup";
    const fs::path data = work / "data";
    Fresh(data);
    const fs::path missing = work / "Volumes" / "unplugged";
    content_folder_test::g_settings.root = data.string() + "/";
    content_folder_test::g_settings.values["settings.content.sheepdir"] = missing.string();

    auto& pm = PathManager::getInstance();
    CHECK(PathManager::sameFolder(pm.rootPath(), data / "content"));
    CHECK(pm.storageReady());
    CHECK(Contains(pm.folderError(), "can't be found"));
    CHECK(!fs::exists(missing));  // not made on the boot disk (#925)
    CHECK(fs::is_directory(data / "content" / "mp4"));

    g_case = "data folder";
    CHECK(Contains(PathManager::checkFolder(data), "data folder"));
    CHECK(PathManager::checkFolder(data / "content").empty());
}

// A folder used before and then moved away from: no dreams, but the info about dreams
// and playlists and the lists infinidream wrote there. A move replaces them, rather than
// refusing the folder as one that has content.
static void TestLeftovers(const fs::path& work) {
    g_case = "leftovers without dreams";
    const fs::path from = work / "from", to = work / "to";
    Fresh(from);
    Fresh(to);
    MakeContent(from, MB);
    fs::create_directories(to / "mp4");
    WriteFile(to / "json" / "dream" / "old.json", 100);
    WriteFile(to / "evicted_uuids.json", 50);
    // An index that still lists dreams, without their videos, and a download that
    // never finished: leftovers too.
    WriteFile(to / "diskcached.json", 50);
    WriteFile(to / "mp4" / "half.mp4.tmp", 10);
    WriteFile(to / "notes.txt", 10);

    CHECK(!PathManager::hasContent(to));
    CHECK(PathManager::checkMoveDestination(from, to).empty());
    const auto result = PathManager::moveContent(from, to);
    CHECK(result.ok);
    CHECK(HasAllContent(to, MB));
    CHECK(!fs::exists(to / "json" / "dream" / "old.json"));
    CHECK(fs::exists(to / "notes.txt"));  // not infinidream's: left alone
    CHECK(HasNoContent(from));
}

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: %s <work folder> [<folder on another volume>]\n", argv[0]);
        return 2;
    }
    const fs::path work = fs::absolute(argv[1]);
    Fresh(work);

    TestSameDisk(work);
    TestRefusals(work);
    TestIntoSubfolder(work);
    TestLeftovers(work);
    if (argc > 2) {
        const fs::path volume = fs::absolute(argv[2]);
        TestOtherDisk(work, volume);
        TestNotEnoughRoom(work, volume);
        TestRunsOutPartway(work, volume);
        TestCancel(work, volume);
    } else {
        std::printf("No second volume: skipping the other-disk cases\n");
    }
    TestMissingFolderAtStartup(work);

    if (g_failures) {
        std::printf("%d check(s) failed\n", g_failures);
        return 1;
    }
    std::printf("All content folder checks passed\n");
    return 0;
}
