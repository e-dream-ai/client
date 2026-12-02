#ifndef _SAVEFILE_H_
#define _SAVEFILE_H_

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <system_error>

#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#endif

#include "Log.h"

// Replaces the file at path with data, all or nothing: it writes <path>.N.saving, flushes
// it to the disk, and renames it over path. A save that fails partway (a full disk, a
// crash, a power cut) leaves the old file whole, where writing in place left it cut
// short, e.g. settings.json with the sign-in and install ID (#903).
//
// On failure it logs the path and the system's error and returns false, so the log says
// what failed, not only the screen. A failed save removes its temp file. The .saving
// name isn't one the content-folder scans pick up (they look for .json, .mp4 and .tmp);
// only a crash mid-save can leave one, and it's never read.
inline bool SaveFileOrLog(const std::string& path, const std::string& data)
{
    // Numbered, so two threads saving the same file at once can't write into one temp.
    static std::atomic<unsigned> saves{0};
    const std::string temp = path + "." + std::to_string(++saves) + ".saving";
    const auto discard = [&temp] {
        std::error_code ignored;
        std::filesystem::remove(temp, ignored);
    };

    FILE* file = std::fopen(temp.c_str(), "wb");
    if (!file)
    {
        g_Log->Error("Couldn't save %s: can't create %s: %s", path.c_str(),
                     temp.c_str(), std::strerror(errno));
        return false;
    }
    const size_t written = std::fwrite(data.data(), 1, data.size(), file);
    if (written != data.size())
    {
        const int error = errno;
        std::fclose(file);
        discard();
        g_Log->Error("Couldn't save %s (%zu of %zu bytes written): %s", path.c_str(),
                     written, data.size(), std::strerror(error));
        return false;
    }
    // On a full disk the error often shows only when the last buffer is written out.
    // Then sync, so the rename can't reach the disk before the data does.
#ifdef _WIN32
    const bool synced = std::fflush(file) == 0 && _commit(_fileno(file)) == 0;
#else
    const bool synced = std::fflush(file) == 0 && fsync(fileno(file)) == 0;
#endif
    const int syncError = errno;
    if (std::fclose(file) != 0 || !synced)
    {
        const int error = synced ? errno : syncError;
        discard();
        g_Log->Error("Couldn't save %s: %s", path.c_str(), std::strerror(error));
        return false;
    }

    // std::filesystem::rename replaces an existing file on Windows too.
    std::error_code ec;
    std::filesystem::rename(temp, path, ec);
    if (ec)
    {
        discard();
        g_Log->Error("Couldn't save %s: renaming %s over it failed: %s", path.c_str(),
                     temp.c_str(), ec.message().c_str());
        return false;
    }
    return true;
}

#endif
