//
//  PathManager.cpp
//  ScreenSaver
//
//  Created by Guillaume Louel on 7/30/24.
//

#include "PathManager.h"
#include "Settings.h"
#include "Log.h"
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <stdexcept>
#include <system_error>
#include <vector>

namespace fs = std::filesystem;

namespace Cache {

namespace {

// What a content folder holds. A move takes these and nothing else, so a folder the
// user also keeps other files in isn't emptied.
const char* const kContentEntries[] = {
    "mp4", "json", "diskcached.json", "history.json", "evicted_uuids.json",
};

// Room left on the destination disk after a copy, so the move doesn't fill it.
constexpr std::uintmax_t kMoveMarginBytes = 200ull * 1024 * 1024;

std::string FormatBytes(std::uintmax_t bytes) {
    char buf[32];
    const double mb = static_cast<double>(bytes) / (1024.0 * 1024.0);
    if (mb < 1024.0)
        std::snprintf(buf, sizeof buf, "%.0f MB", mb);
    else
        std::snprintf(buf, sizeof buf, "%.1f GB", mb / 1024.0);
    return buf;
}

fs::path Normalized(const fs::path& p) {
    std::error_code ec;
    fs::path result = fs::weakly_canonical(p, ec);
    if (ec)
        result = p.lexically_normal();
    // "a/b/" and "a/b" are the same folder.
    if (!result.has_filename() && result.has_parent_path() && result != result.root_path())
        result = result.parent_path();
    return result;
}

bool SameFolder(const fs::path& a, const fs::path& b) {
    std::error_code ec;
    // equivalent() also knows case-insensitive disks and links, but needs both to exist.
    if (fs::exists(a, ec) && fs::exists(b, ec)) {
        const bool same = fs::equivalent(a, b, ec);
        if (!ec)
            return same;
    }
    return Normalized(a) == Normalized(b);
}

// Whether `child` is inside `parent` (and not `parent` itself).
bool IsInside(const fs::path& child, const fs::path& parent) {
    const fs::path rel = Normalized(child).lexically_relative(Normalized(parent));
    return !rel.empty() && rel != "." && *rel.begin() != "..";
}

bool IsEmptyDirectory(const fs::path& p) {
    std::error_code ec;
    return fs::is_directory(p, ec) && fs::is_empty(p, ec) && !ec;
}

std::uintmax_t EntrySize(const fs::path& p) {
    std::error_code ec;
    if (fs::is_regular_file(p, ec)) {
        const auto size = fs::file_size(p, ec);
        return ec ? 0 : size;
    }
    std::uintmax_t total = 0;
    if (!fs::is_directory(p, ec))
        return 0;
    for (fs::recursive_directory_iterator it(p, fs::directory_options::skip_permission_denied, ec), end;
         !ec && it != end; it.increment(ec)) {
        std::error_code sizeEc;
        if (it->is_regular_file(sizeEc)) {
            const auto size = it->file_size(sizeEc);
            if (!sizeEc)
                total += size;
        }
    }
    return total;
}

void RemoveAll(const fs::path& p) {
    std::error_code ec;
    fs::remove_all(p, ec);
    if (ec)
        g_Log->Error("Couldn't remove %s: %s", p.string().c_str(), ec.message().c_str());
}

} // namespace

PathManager& PathManager::getInstance() {
    static PathManager instance;
    return instance;
}

PathManager::PathManager() {
    initializePaths();
}

const std::filesystem::path& PathManager::rootPath() const {
    return m_rootPath;
}

const std::filesystem::path& PathManager::mp4Path() const {
    return m_mp4Path;
}

const std::filesystem::path& PathManager::jsonDreamPath() const {
    return m_jsonDreamPath;
}

const std::filesystem::path& PathManager::jsonPlaylistPath() const {
    return m_jsonPlaylistPath;
}

bool PathManager::storageReady() const {
    return m_storageReady;
}

std::string PathManager::folderError() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_folderError;
}

fs::path PathManager::defaultRootPath() {
    return fs::path(g_Settings()->Root() + "content").make_preferred();
}

void PathManager::initializePaths() {
    std::lock_guard<std::mutex> lock(m_mutex);

    const fs::path defaultRoot = defaultRootPath();
    const std::string configured =
        g_Settings()->Get("settings.content.sheepdir", defaultRoot.string());
    m_rootPath = configured.empty() ? defaultRoot : fs::path(configured).make_preferred();

    // A folder chosen in the settings is never created here. When it's missing, its
    // drive is most likely not connected, and creating it would put the dreams on the
    // boot disk, e.g. in an empty /Volumes/<drive> (#925). Use the default folder until
    // it's back, and keep the setting.
    if (!SameFolder(m_rootPath, defaultRoot)) {
        std::error_code ec;
        const bool exists = fs::exists(m_rootPath, ec);
        if (!fs::is_directory(m_rootPath, ec)) {
            g_Log->Error("Content folder %s %s; using %s for now", m_rootPath.string().c_str(),
                         exists ? "isn't a folder" : "can't be found",
                         defaultRoot.string().c_str());
            // Shown under the settings' content folder field, which names the folder.
            m_folderError = exists
                ? std::string("This storage location isn't a folder. ")
                : std::string("This storage location can't be found. If it's on a drive, "
                              "connect it and restart infinidream. ");
            m_folderError += "Until then, dreams are kept in " + defaultRoot.string() + ".";
            m_rootPath = defaultRoot;
        }
    }

    m_storageReady = prepareFolders();

    // A chosen folder that can't be written and has no dreams to play would leave
    // nothing to play at all: nothing cached, and no streaming without a place to save.
    // Use the default folder instead, as for a missing one. One with dreams (say a full
    // drive) is used read-only, as a full disk is (#903).
    if (!m_storageReady && !SameFolder(m_rootPath, defaultRoot) && !hasContent(m_rootPath)) {
        g_Log->Error("Content folder %s can't be written and has no dreams; using %s for now",
                     m_rootPath.string().c_str(), defaultRoot.string().c_str());
        m_folderError = "Can't write to the storage location " + m_rootPath.string() +
                        ". Until it can be written, dreams are kept in " +
                        defaultRoot.string() + ".";
        m_rootPath = defaultRoot;
        m_storageReady = prepareFolders();
    }

    if (!m_storageReady) {
        g_Log->Error("Storage initialization failed (disk full or unwritable). "
                     "Content downloads will be disabled.");
        if (m_folderError.empty())
            m_folderError = "Can't write to the storage location " + m_rootPath.string() +
                            ", so no new dreams can be downloaded.";
    }
}

// Sets the paths under m_rootPath and makes the folders; false if they can't be made
// or written.
bool PathManager::prepareFolders() {
    m_mp4Path = m_rootPath / "mp4";
    m_jsonDreamPath = m_rootPath / "json" / "dream";
    m_jsonPlaylistPath = m_rootPath / "json" / "playlist";

    // Create directories. Use the non-throwing overload: on a full or
    // unwritable disk create_directories would otherwise throw an uncaught
    // filesystem_error and abort the app at launch (issue #664). Instead we
    // record the failure so callers can disable content I/O and report it.
    const fs::path* dirs[] = {
        &m_rootPath, &m_mp4Path, &m_jsonDreamPath, &m_jsonPlaylistPath
    };

    bool ready = true;
    for (const auto* dir : dirs) {
        std::error_code ec;
        fs::create_directories(*dir, ec);
        // create_directories returns false (no error) when the directory
        // already exists; only a non-empty error_code is an actual failure.
        if (ec) {
            ready = false;
            g_Log->Error("Failed to create directory %s: %s",
                         dir->string().c_str(), ec.message().c_str());
        }
    }

    // Existing directories aren't necessarily writable, e.g. a data folder another
    // macOS user created (#902). Check by creating a file, so a read-only tree
    // disables content I/O rather than failing at the first write.
    if (ready) {
        const fs::path probe = m_rootPath / ".write-test";
        if (FILE* file = std::fopen(probe.string().c_str(), "wb")) {
            std::fclose(file);
            std::error_code ec;
            fs::remove(probe, ec);
        } else {
            ready = false;
            g_Log->Error("Content folder %s isn't writable: %s",
                         m_rootPath.string().c_str(), std::strerror(errno));
        }
    }
    return ready;
}

// MARK: - Changing the content folder (#603)

bool PathManager::sameFolder(const fs::path& a, const fs::path& b) {
    return SameFolder(a, b);
}

// The message as one sentence, and in parts when asked for.
static std::string Message(PathManager::MessageParts* parts, std::string text, std::string lead,
                           const fs::path& path = {}, std::string detail = {}) {
    if (parts)
        *parts = {std::move(lead), path, std::move(detail)};
    return text;
}

std::string PathManager::checkFolder(const fs::path& folder, MessageParts* parts) {
    if (folder.empty())
        return Message(parts, "No folder was chosen.", "No folder was chosen.");
    std::error_code ec;
    if (!fs::is_directory(folder, ec))
        return Message(parts, folder.string() + " can't be found.",
                       "This folder can't be found:", folder);
    // The data folder holds the settings and logs: keep the content apart from them.
    const fs::path dataFolder = g_Settings()->Root();
    if (!dataFolder.empty() && SameFolder(folder, dataFolder))
        return Message(parts,
                       folder.string() + " is infinidream's data folder. Choose a folder "
                                         "inside it, such as content, or somewhere else.",
                       "This is infinidream's data folder:", folder,
                       "Choose a folder inside it, such as content, or somewhere else.");

    const fs::path probe = folder / ".infinidream-write-test";
    {
        std::ofstream out(probe, std::ios::binary);
        if (!out)
            return Message(parts, "Can't write to " + folder.string() + ".",
                           "Can't write to this folder:", folder);
    }
    fs::remove(probe, ec);
    return "";
}

bool PathManager::hasContent(const fs::path& folder) {
    // Dreams, that is videos: an index without them is only what a copy wrote while using
    // the folder before (it may still list dreams that were streamed, or moved away), and
    // a .tmp is a download that never finished. A move replaces such leftovers.
    std::error_code ec;
    for (fs::directory_iterator it(folder / "mp4", ec), end; !ec && it != end; it.increment(ec))
        if (it->path().extension() == ".mp4" && it->is_regular_file(ec))
            return true;
    return false;
}

std::uintmax_t PathManager::contentSize(const fs::path& folder) {
    std::uintmax_t total = 0;
    for (const char* entry : kContentEntries)
        total += EntrySize(folder / entry);
    return total;
}

std::string PathManager::checkMoveDestination(const fs::path& from, const fs::path& to,
                                              MessageParts* parts) {
    if (SameFolder(from, to))
        return Message(parts, "That's already the storage location.",
                       "That's already the storage location.");
    // A new folder inside the current one is fine, but not inside what moves.
    for (const char* entry : kContentEntries)
        if (SameFolder(to, from / entry) || IsInside(to, from / entry)) {
            const std::string text = "Choose a folder outside the current storage location's " +
                                     std::string(entry) + " folder.";
            return Message(parts, text, text);
        }
    if (auto error = checkFolder(to, parts); !error.empty())
        return error;
    // Dreams there can't be merged with these. Without dreams, what's left (info about
    // dreams and playlists, the lists of dislikes and plays) is only what infinidream wrote
    // while using the folder before; the move replaces it.
    if (hasContent(to))
        return Message(parts, to.string() + " already has infinidream content in it.",
                       "This folder already has infinidream content in it:", to);
    return "";
}

PathManager::MoveResult PathManager::moveContent(const fs::path& from, const fs::path& to,
                                                 const MoveProgress& progress) {
    MoveResult result;
    // An error, as one sentence and in parts (see MoveResult).
    auto fail = [&result](std::string error, std::string lead, const fs::path& path,
                          std::string detail, bool noSpace = false) {
        result.error = std::move(error);
        result.errorLead = std::move(lead);
        result.errorPath = path;
        result.errorDetail = std::move(detail);
        result.noSpace = noSpace;
    };
    if (auto error = checkMoveDestination(from, to); !error.empty()) {
        result.error = error;
        return result;
    }
    g_Log->Info("Moving content from %s to %s", from.string().c_str(), to.string().c_str());

    std::error_code ec;
    std::vector<std::string> entries;
    for (const char* entry : kContentEntries) {
        if (fs::exists(from / entry, ec))
            entries.emplace_back(entry);
        // What an earlier run there left, with no dreams (checkMoveDestination): it would
        // stop a rename, and the move brings a current copy of all of it.
        if (fs::exists(to / entry, ec)) {
            g_Log->Info("Replacing %s left in %s", entry, to.string().c_str());
            RemoveAll(to / entry);
        }
    }

    // On the same disk, rename. Only the first rename tells whether the disks differ;
    // a later failure undoes the renames done so far.
    std::vector<std::string> renamed;
    bool copy = false;
    for (const auto& entry : entries) {
        fs::rename(from / entry, to / entry, ec);
        if (!ec) {
            renamed.push_back(entry);
            continue;
        }
        if (renamed.empty()) {
            g_Log->Info("Can't rename %s to %s (%s); copying instead", (from / entry).string().c_str(),
                        (to / entry).string().c_str(), ec.message().c_str());
            copy = true;
            break;
        }
        g_Log->Error("Moving %s failed: %s; putting it back", (from / entry).string().c_str(),
                     ec.message().c_str());
        fail("Couldn't move " + (from / entry).string() + ": " + ec.message() + ".",
             "Couldn't move:", from / entry, ec.message() + ".");
        for (const auto& done : renamed) {
            std::error_code backEc;
            fs::rename(to / done, from / done, backEc);
            if (backEc)
                g_Log->Error("Couldn't put %s back: %s", done.c_str(), backEc.message().c_str());
        }
        return result;
    }
    if (!copy) {
        g_Log->Info("Content moved by renaming");
        result.ok = true;
        return result;
    }

    // Another disk: check for room, copy, then delete the originals.
    const std::uintmax_t total = contentSize(from);
    const fs::space_info space = fs::space(to, ec);
    if (!ec && space.available < total + kMoveMarginBytes) {
        // What's needed includes a little to spare (kMoveMarginBytes).
        const std::string detail = "Moving the dreams needs " +
                                   FormatBytes(total + kMoveMarginBytes) + " but only " +
                                   FormatBytes(space.available) + " is available.";
        fail("There isn't enough room in " + to.string() + ". " + detail,
             "There isn't enough room in:", to, detail, /*noSpace=*/true);
        g_Log->Error("Move: %s", result.error.c_str());
        return result;
    }

    // Undo: the destination had none of these (checkMoveDestination), so remove them.
    auto undo = [&]() {
        for (const auto& entry : entries)
            RemoveAll(to / entry);
    };

    std::uintmax_t done = 0;
    auto copyFile = [&](const fs::path& src, const fs::path& dst) -> bool {
        std::error_code copyEc;
        fs::copy_file(src, dst, fs::copy_options::none, copyEc);
        if (copyEc) {
            if (copyEc == std::errc::no_space_on_device)
                fail(to.string() + " ran out of space while copying. Nothing was moved.",
                     "This folder ran out of space while copying:", to,
                     "Nothing was moved.", /*noSpace=*/true);
            else
                fail("Couldn't copy " + src.string() + " to " + to.string() + ": " +
                         copyEc.message() + ". Nothing was moved.",
                     "Couldn't copy:", src, copyEc.message() + ". Nothing was moved.");
            g_Log->Error("Move: copying %s failed: %s", src.string().c_str(),
                         copyEc.message().c_str());
            return false;
        }
        done += EntrySize(dst);
        if (progress && !progress(done, total)) {
            result.cancelled = true;
            result.error = "The move was cancelled. Nothing was moved.";
            g_Log->Info("Move cancelled");
            return false;
        }
        return true;
    };

    for (const auto& entry : entries) {
        const fs::path src = from / entry;
        const fs::path dst = to / entry;
        bool ok = true;
        if (fs::is_directory(src, ec)) {
            fs::create_directories(dst, ec);
            if (ec) {
                fail("Couldn't create " + dst.string() + ": " + ec.message() + ".",
                     "Couldn't create:", dst, ec.message() + ".");
                ok = false;
            }
            for (fs::recursive_directory_iterator it(src, ec), end; ok && !ec && it != end;
                 it.increment(ec)) {
                const fs::path target = dst / it->path().lexically_relative(src);
                std::error_code entryEc;
                if (it->is_directory(entryEc)) {
                    fs::create_directories(target, entryEc);
                    if (entryEc) {
                        fail("Couldn't create " + target.string() + ": " + entryEc.message() +
                                 ".",
                             "Couldn't create:", target, entryEc.message() + ".");
                        ok = false;
                    }
                } else if (it->is_regular_file(entryEc)) {
                    ok = copyFile(it->path(), target);
                }
            }
            if (ok && ec) {
                fail("Couldn't read " + src.string() + ": " + ec.message() + ".",
                     "Couldn't read:", src, ec.message() + ".");
                ok = false;
            }
        } else {
            ok = copyFile(src, dst);
        }
        if (!ok) {
            undo();
            return result;
        }
    }

    // Everything is at the destination: a failure to delete an original now leaves a
    // copy behind, but loses nothing.
    for (const auto& entry : entries)
        RemoveAll(from / entry);

    g_Log->Info("Content copied (%s) and originals removed", FormatBytes(total).c_str());
    result.ok = true;
    return result;
}

} // namespace Cache
