#ifndef CONTENT_FOLDER_CHANGE_H
#define CONTENT_FOLDER_CHANGE_H

// Changing the content folder, and lowering the storage limit, from Settings (#603, #925):
// everything except the dialogs, shared by the Mac, Windows and Linux settings.
//
// What OK does, on every platform:
//   1. AskAboutStorageLimit: a lower limit that deletes dreams asks first
//      (Delete Dreams / Cancel).
//   2. AskAboutFolder: a new content folder asks Move / Use As Is / Cancel, or Switch and
//      Restart / Cancel for a folder that already has dreams, or says why it can't be used.
//      Ask::None means there's nothing to ask: save and close, no restart.
//   3. Move: StartMove copies or renames the dreams on a thread, while the dialog shows
//      progress and offers Cancel; FinishMove then says whether to save and restart, or
//      gives the error to show.
//   4. Save the settings (SettingToSave for the folder) and Relaunch.
// The folder checks and the move itself are PathManager's.
//
// Header only, so the Xcode and MSVC projects need no new file.

#include "CacheManager.h"
#include "ContentDownloader.h"
#include "Log.h"
#include "PathManager.h"
#include "Settings.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#include <shlwapi.h>
#elif !defined(__APPLE__)
#include <spawn.h>
#include <unistd.h>
#include <fstream>
#include <iterator>
#include <cstdlib>
extern char** environ;
#endif

namespace ContentFolderChange {

inline std::string FormatBytes(std::uintmax_t bytes)
{
    char text[32];
    const double gb = static_cast<double>(bytes) / 1e9;
    if (gb >= 1.0)
        std::snprintf(text, sizeof text, "%.1f GB", gb);
    else
        std::snprintf(text, sizeof text, "%.0f MB", static_cast<double>(bytes) / 1e6);
    return text;
}

// The storage limit a form will save, in bytes; 0 for unlimited (a limit of 0 means none).
inline std::uintmax_t StorageLimitBytes(bool unlimited, int gb)
{
    if (unlimited || gb <= 0)
        return 0;
    return static_cast<std::uintmax_t>(gb) * 1024ull * 1024ull * 1024ull;
}

// MARK: Questions

enum class Ask
{
    None,          // nothing to ask
    StorageLimit,  // Delete Dreams / Cancel
    FolderError,   // OK
    Switch,        // Switch and Restart / Cancel
    Move,          // Move / Use As Is / Cancel
    MoveError,     // OK
};

// A paragraph of a question, and the folder it's about, if any, which the dialog puts on
// its own line below it: a path is never part of a sentence, where it would wrap at an
// arbitrary character.
struct Paragraph
{
    std::string text;
    std::filesystem::path path;
};

struct Question
{
    Ask ask = Ask::None;
    std::string title;
    std::vector<Paragraph> paragraphs;
};

inline std::vector<Paragraph> ParagraphsOf(const Cache::PathManager::MessageParts& parts)
{
    std::vector<Paragraph> paragraphs{{parts.lead, parts.path}};
    if (!parts.detail.empty())
        paragraphs.push_back({parts.detail, {}});
    return paragraphs;
}

// Before saving a storage limit: a lower one that deletes dreams asks first. Compares with
// the limit saved now.
inline Question AskAboutStorageLimit(bool unlimited, int newGb)
{
    const int oldGb = g_Settings()->Get("settings.content.cache_size", 10);
    const bool wasUnlimited =
        g_Settings()->Get("settings.content.unlimited_cache", false) || oldGb <= 0;
    // A limit of 0 means unlimited, and only a lower limit deletes anything.
    if (unlimited || newGb <= 0 || (!wasUnlimited && newGb >= oldGb))
        return {};
    const auto estimate =
        Cache::CacheManager::getInstance().estimateEviction(StorageLimitBytes(false, newGb));
    if (estimate.dreams == 0)
        return {};
    char message[256];
    std::snprintf(message, sizeof message,
                  "A storage limit of %d GB deletes about %zu %s (%s), oldest first. "
                  "They download again when they next play.",
                  newGb, estimate.dreams, estimate.dreams == 1 ? "dream" : "dreams",
                  FormatBytes(estimate.bytes).c_str());
    return {Ask::StorageLimit, "Delete downloaded dreams?", {{message, {}}}};
}

// What the move will take: the content, less what a lower storage limit deletes first.
inline std::uintmax_t SizeToMove(const std::filesystem::path& from, std::uintmax_t limitBytes)
{
    const std::uintmax_t size = Cache::PathManager::contentSize(from);
    const std::uintmax_t evicted =
        limitBytes ? Cache::CacheManager::getInstance().estimateEviction(limitBytes).bytes : 0;
    return size > evicted ? size - evicted : 0;
}

// Before saving a new content folder `to`, with the storage limit the form will save.
// Ask::None when it's the folder in use (e.g. the default one, when the chosen one went
// missing): nothing to move and no restart.
inline Question AskAboutFolder(const std::filesystem::path& to, std::uintmax_t limitBytes)
{
    const std::filesystem::path from = Cache::PathManager::getInstance().rootPath();
    if (to.empty() || Cache::PathManager::sameFolder(from, to))
        return {};
    Cache::PathManager::MessageParts parts;
    if (!Cache::PathManager::checkFolder(to, &parts).empty())
        return {Ask::FolderError, "Can't use that storage location", ParagraphsOf(parts)};
    if (Cache::PathManager::hasContent(to))
        // Dreams can't be merged into another collection, so it's that folder as it is.
        return {Ask::Switch,
                "Switch to a folder that already has dreams?",
                {{"This folder already has infinidream dreams in it:", to},
                 {"infinidream will restart and use them. Your current dreams stay in:", from}}};
    if (!Cache::PathManager::checkMoveDestination(from, to, &parts).empty())
        return {Ask::FolderError, "Can't use that storage location", ParagraphsOf(parts)};
    return {Ask::Move,
            "Move your dreams?",
            {{"\"Move\" takes your downloaded dreams (" +
                  FormatBytes(SizeToMove(from, limitBytes)) + ") to:",
              to},
             {"\"Use As Is\" starts fresh there and leaves your current dreams in:", from},
             {"Either way, infinidream restarts to use the new folder.", {}}}};
}

// The value of settings.content.sheepdir for the folder `chosen`: the default folder is
// saved as none chosen, so it keeps following the default.
inline std::string SettingToSave(const std::filesystem::path& chosen, const std::string& asTyped)
{
    return Cache::PathManager::sameFolder(chosen, Cache::PathManager::defaultRootPath())
               ? std::string()
               : asTyped;
}

// MARK: The red lines on the Disk tab

struct DiskErrors
{
    std::string disk;    // the downloader's: full, or can't write
    std::string folder;  // the content folder in use, or the one just chosen
};

// `chosen` is the folder in the field; `edited` whether the user changed it since the
// dialog opened.
inline DiskErrors CurrentDiskErrors(const std::filesystem::path& chosen, bool edited)
{
    DiskErrors errors;
    // PathManager reads its folder once: not before the settings storage is up.
    if (g_Settings()->Root() == "?")
        return errors;
    auto& downloader = g_ContentDownloader().m_gDownloader;
    errors.disk = downloader.DiskErrorText();
    auto& paths = Cache::PathManager::getInstance();
    if (edited && !chosen.empty())
    {
        if (!Cache::PathManager::sameFolder(chosen, paths.rootPath()))
            errors.folder = Cache::PathManager::checkFolder(chosen);
    }
    else if (!Cache::PathManager::sameFolder(chosen, paths.rootPath()))
        // The problem found at startup, while the setting still names that folder. Once it
        // names the folder in use (e.g. after Use Default), there's nothing wrong. A folder
        // in use that can't be written still shows, as the downloader's line.
        errors.folder = paths.folderError();
    // A folder that can't be written is the reason the downloader gives up too: say it once.
    if (!errors.folder.empty() &&
        downloader.GetDiskState() == ContentDownloader::DreamDownloader::DiskState::Unwritable)
        errors.disk.clear();
    return errors;
}

// MARK: Moving the content

// How the player lets go of the content while it moves, and plays again if it doesn't.
// Only Windows needs it: it can't move a file that's open. Elsewhere, leave it empty: the
// player keeps playing from the old folder until the restart.
struct PlaybackHooks
{
    std::function<std::pair<std::string, int64_t>()> release;  // returns dream and frame
    std::function<void(const std::string&, int64_t)> playAgain;
};

class Move
{
public:
    ~Move()
    {
        if (m_thread.joinable())
        {
            m_cancel = true;
            m_thread.join();
        }
    }

    // Moves the content of `from` to `to` on a thread. A lower storage limit
    // (`limitBytes`, which OK already asked about) deletes dreams first, so the move takes
    // only what's kept: otherwise it may not fit when the dreams to keep would.
    void Start(std::filesystem::path from, std::filesystem::path to, std::uintmax_t limitBytes,
               PlaybackHooks hooks = {})
    {
        if (m_thread.joinable())
            m_thread.join();
        m_cancel = false;
        m_finished = false;
        m_done = 0;
        m_total = 0;
        m_result = {};
        m_playing = {};
        m_hooks = std::move(hooks);
        // Nothing may write to the folder, or hold a file open in it, while it moves.
        auto& downloader = g_ContentDownloader().m_gDownloader;
        m_wasDownloading = downloader.IsRunning();
        downloader.StopFindingDreams();
        Cache::PathManager::getInstance().setContentMoving(true);
        g_Log->Info("Moving the content from %s to %s", from.string().c_str(), to.string().c_str());
        m_thread = std::thread([this, from = std::move(from), to = std::move(to), limitBytes] {
            if (m_hooks.release)
                m_playing = m_hooks.release();
            if (limitBytes)
                Cache::CacheManager::getInstance().resizeCache(limitBytes);
            m_result = Cache::PathManager::moveContent(
                from, to, [this](std::uintmax_t done, std::uintmax_t total) {
                    m_done = done;
                    m_total = total;
                    return !m_cancel.load();
                });
            m_finished = true;
        });
    }

    void Cancel() { m_cancel = true; }
    bool Cancelling() const { return m_cancel.load(); }
    bool Finished() const { return m_finished.load(); }
    std::uintmax_t Done() const { return m_done.load(); }
    std::uintmax_t Total() const { return m_total.load(); }

    // "Moving dreams... 1.2 GB of 3.4 GB", or "Cancelling...".
    std::string ProgressText() const
    {
        if (Cancelling())
            return "Cancelling...";
        if (const std::uintmax_t total = Total())
            return "Moving dreams... " + FormatBytes(Done()) + " of " + FormatBytes(total);
        return "Moving dreams...";
    }
    float Fraction() const
    {
        const std::uintmax_t total = Total();
        return total ? static_cast<float>(Done()) / static_cast<float>(total) : 0.f;
    }

    // Once Finished(). True if the content moved: save the settings and restart. The
    // dream that was playing is saved as the one to resume, since the clips are closed
    // and quitting won't record it. Otherwise everything is as it was, and playing and
    // downloading carry on; `error` is what to show, or Ask::None if the user cancelled.
    bool Finish(Question& error)
    {
        m_thread.join();
        error = {};
        if (m_result.ok)
        {
            if (!m_playing.first.empty())
            {
                g_Settings()->Set("settings.content.last_played_uuid", m_playing.first);
                g_Settings()->Set("settings.content.last_played_frame",
                                  static_cast<uint64_t>(std::max<int64_t>(0, m_playing.second)));
            }
            g_Log->Info("Moved the content");
            return true;
        }
        Cache::PathManager::getInstance().setContentMoving(false);
        if (!m_playing.first.empty() && m_hooks.playAgain)
            m_hooks.playAgain(m_playing.first, m_playing.second);
        if (m_wasDownloading)
            g_ContentDownloader().m_gDownloader.FindDreamsToDownload();
        if (m_result.cancelled)
        {
            g_Log->Info("Moving the content: cancelled");
            return false;
        }
        g_Log->Warning("Moving the content failed: %s", m_result.error.c_str());
        error.ask = Ask::MoveError;
        error.title = m_result.noSpace ? "Not Enough Disk Space" : "Couldn't move the dreams";
        if (m_result.errorLead.empty())
            error.paragraphs = {{m_result.error, {}}};
        else
        {
            error.paragraphs = {{m_result.errorLead, m_result.errorPath}};
            if (!m_result.errorDetail.empty())
                error.paragraphs.push_back({m_result.errorDetail, {}});
        }
        return false;
    }

private:
    std::thread m_thread;
    std::atomic<bool> m_cancel{false};
    std::atomic<bool> m_finished{false};
    std::atomic<std::uintmax_t> m_done{0};
    std::atomic<std::uintmax_t> m_total{0};
    Cache::PathManager::MoveResult m_result;  // once finished
    std::pair<std::string, int64_t> m_playing;
    PlaybackHooks m_hooks;
    bool m_wasDownloading = false;
};

// MARK: Restarting

#if defined(_WIN32)

inline std::wstring Base64(const std::string& bytes)
{
    static const char* digits = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::wstring out;
    for (size_t i = 0; i < bytes.size(); i += 3)
    {
        const uint32_t n = (static_cast<uint8_t>(bytes[i]) << 16) |
                           (i + 1 < bytes.size() ? static_cast<uint8_t>(bytes[i + 1]) << 8 : 0) |
                           (i + 2 < bytes.size() ? static_cast<uint8_t>(bytes[i + 2]) : 0);
        out += digits[(n >> 18) & 63];
        out += digits[(n >> 12) & 63];
        out += i + 1 < bytes.size() ? digits[(n >> 6) & 63] : '=';
        out += i + 2 < bytes.size() ? digits[n & 63] : '=';
    }
    return out;
}

// Starts this program again, with the same arguments, once this copy has exited and let
// go of the instance mutex; otherwise the new copy would find this one still running.
inline bool ScheduleRelaunch()
{
    wchar_t exe[MAX_PATH];
    if (!GetModuleFileNameW(nullptr, exe, MAX_PATH))
        return false;
    const auto quoted = [](std::wstring text) {
        for (size_t at = 0; (at = text.find(L'\'', at)) != std::wstring::npos; at += 2)
            text.insert(at, 1, L'\'');
        return L"'" + text + L"'";
    };
    std::wstring script = L"Wait-Process -Id " + std::to_wstring(GetCurrentProcessId()) +
                          L" -ErrorAction SilentlyContinue; Start-Process -FilePath " +
                          quoted(exe);
    const std::wstring args = PathGetArgsW(GetCommandLineW());
    if (!args.empty())
        script += L" -ArgumentList " + quoted(args);
    // -EncodedCommand takes UTF-16LE in base64, which saves quoting the paths for cmd.
    const std::string utf16(reinterpret_cast<const char*>(script.data()),
                            script.size() * sizeof(wchar_t));
    std::wstring command = L"powershell.exe -NoProfile -NonInteractive -WindowStyle Hidden "
                           L"-EncodedCommand " + Base64(utf16);

    STARTUPINFOW startup = {sizeof startup};
    PROCESS_INFORMATION process = {};
    if (!CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                        nullptr, nullptr, &startup, &process))
    {
        g_Log->Error("Couldn't arrange the restart: error %lu", GetLastError());
        return false;
    }
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    return true;
}

#elif !defined(__APPLE__)

// Starts this program again, with the same arguments, once this copy has exited. An
// AppImage is started from the AppImage file: /proc/self/exe is inside its mount, which
// goes away when this copy exits.
inline bool ScheduleRelaunch()
{
    std::vector<std::string> args;
    {
        std::ifstream cmdline("/proc/self/cmdline", std::ios::binary);
        const std::string all((std::istreambuf_iterator<char>(cmdline)),
                              std::istreambuf_iterator<char>());
        for (size_t at = 0; at < all.size();)
        {
            const size_t end = all.find('\0', at);
            args.push_back(all.substr(at, end == std::string::npos ? std::string::npos : end - at));
            at = end == std::string::npos ? all.size() : end + 1;
        }
    }
    std::string exe;
    if (const char* appImage = std::getenv("APPIMAGE"); appImage && *appImage)
        exe = appImage;
    else
    {
        std::error_code ec;
        exe = std::filesystem::read_symlink("/proc/self/exe", ec).string();
        if (ec)
            return false;
    }
    const std::string pid = std::to_string(getpid());
    std::vector<std::string> shell = {
        "/bin/sh", "-c",
        "while kill -0 \"$1\" 2>/dev/null; do sleep 0.2; done; shift; exec \"$@\"",
        "sh", pid, exe};
    for (size_t i = 1; i < args.size(); i++)
        shell.push_back(args[i]);
    std::vector<char*> argv;
    for (auto& arg : shell)
        argv.push_back(arg.data());
    argv.push_back(nullptr);

    posix_spawnattr_t attr;
    posix_spawnattr_init(&attr);
    // Its own session, so closing the terminal this copy ran from doesn't stop it.
    posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSID);
    pid_t child = 0;
    const int error = posix_spawn(&child, "/bin/sh", nullptr, &attr, argv.data(), environ);
    posix_spawnattr_destroy(&attr);
    if (error)
    {
        g_Log->Error("Couldn't arrange the restart: error %d", error);
        return false;
    }
    return true;
}

#endif

}  // namespace ContentFolderChange

#endif  // CONTENT_FOLDER_CHANGE_H
