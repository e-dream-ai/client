//
//  PathManager.hpp
//  ScreenSaver
//
//  Created by Guillaume Louel on 7/30/24.
//

#ifndef PATH_MANAGER_H
#define PATH_MANAGER_H

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <mutex>
#include <string>

namespace Cache {

class PathManager {
public:
    static PathManager& getInstance();

    const std::filesystem::path& rootPath() const;
    const std::filesystem::path& mp4Path() const;
    const std::filesystem::path& jsonDreamPath() const;
    const std::filesystem::path& jsonPlaylistPath() const;

    // False if the storage directories could not be created (e.g. the disk is
    // full or the location is unwritable). Callers should avoid content I/O.
    bool storageReady() const;

    // Why the content folder in the settings isn't in use, or can't be written;
    // empty when it's fine. The settings show it in red (#603, #925).
    std::string folderError() const;

    // The content folder inside the data folder, used when none is set.
    static std::filesystem::path defaultRootPath();

    // MARK: Changing the content folder (#603). Shared by every platform's settings.

    // Whether a and b are the same folder, even spelled differently.
    static bool sameFolder(const std::filesystem::path& a, const std::filesystem::path& b);

    // A message in parts, for a dialog that puts the folder on its own line: `lead`, then
    // `path` (may be empty), then `detail` (may be empty).
    struct MessageParts {
        std::string lead;
        std::filesystem::path path;
        std::string detail;
    };

    // Why `folder` can't be the content folder (not a folder, can't be written);
    // empty if it can. `parts`, if given, gets the same message in parts.
    static std::string checkFolder(const std::filesystem::path& folder,
                                   MessageParts* parts = nullptr);

    // Whether `folder` already holds dreams: a video in its mp4 folder. An index or
    // other files without videos are leftovers, which a move replaces.
    static bool hasContent(const std::filesystem::path& folder);

    // Bytes of content in `folder` (what a move would copy).
    static std::uintmax_t contentSize(const std::filesystem::path& folder);

    // Why the content of `from` can't be moved to `to`; empty if it can. `parts`, if
    // given, gets the same message in parts.
    static std::string checkMoveDestination(const std::filesystem::path& from,
                                            const std::filesystem::path& to,
                                            MessageParts* parts = nullptr);

    struct MoveResult {
        bool ok = false;
        bool cancelled = false;
        std::string error;  // for the user, when !ok
        // The same error in parts, for a dialog that shows the path on a line of its
        // own: `errorLead` (ending in a colon), then `errorPath`, then `errorDetail`.
        std::string errorLead;
        std::filesystem::path errorPath;
        std::string errorDetail;
        bool noSpace = false;  // the destination is too small, or filled up
    };
    // Called after each file is copied: bytes done and in all. Return false to
    // cancel, which puts everything back.
    using MoveProgress = std::function<bool(std::uintmax_t done, std::uintmax_t total)>;

    // Moves the content (videos, metadata, indexes) from `from` to `to`. On the
    // same disk it renames; otherwise it checks there's room, copies, and then
    // deletes the originals. Any failure, such as the disk filling up partway,
    // undoes what was done and leaves `from` as it was. Stop downloads first.
    static MoveResult moveContent(const std::filesystem::path& from,
                                  const std::filesystem::path& to,
                                  const MoveProgress& progress = {});

    // Set while this folder's content moves away, and after, until the restart that
    // uses the new folder. The cache indexes aren't saved meanwhile: a save during the
    // move would leave a stale index in the old folder or miss the copy. Clear it if
    // the move fails.
    void setContentMoving(bool moving) { m_contentMoving.store(moving); }
    bool contentMoving() const { return m_contentMoving.load(); }

private:
    PathManager();
    PathManager(const PathManager&) = delete;
    PathManager& operator=(const PathManager&) = delete;

    void initializePaths();
    bool prepareFolders();

    mutable std::mutex m_mutex;
    std::filesystem::path m_rootPath;
    std::filesystem::path m_mp4Path;
    std::filesystem::path m_jsonDreamPath;
    std::filesystem::path m_jsonPlaylistPath;
    bool m_storageReady = false;
    std::string m_folderError;
    std::atomic<bool> m_contentMoving{false};
};

} // namespace Cache

#endif // PATH_MANAGER_H
