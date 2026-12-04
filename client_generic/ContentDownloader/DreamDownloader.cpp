//
//  DreamDownloader.cpp
//  ScreenSaver
//
//  Created by Guillaume Louel on 15/07/2024.
//

#include "DreamDownloader.h"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include "CacheManager.h"
#include "PlatformUtils.h"
#include "PathManager.h"
#include "EDreamClient.h"
#include "Networking.h"
#include "Player.h"
#include "Log.h"
#include "NetworkConfig.h"
#include "PlaylistManager.h"
#include "ProgressiveHttpStream.h"
#include "ClientIdentity.h"

namespace ContentDownloader
{

// Free space below which nothing more is downloaded: 5 GB. A test run can lower it with
// INFINIDREAM_MIN_FREE_BYTES, so a small volume can fill up while downloading (#903).
static std::uintmax_t MinDiskSpace() {
    static const std::uintmax_t bytes = [] {
        const char* value = std::getenv("INFINIDREAM_MIN_FREE_BYTES");
        if (value && *value && !PlatformUtils::GetDataDirOverride().empty())
            return static_cast<std::uintmax_t>(std::strtoull(value, nullptr, 10));
        return (std::uintmax_t)1024 * 1024 * 1024 * 5;
    }();
    return bytes;
}

void DreamDownloader::FindDreamsToDownload() {
    
    if (isRunning.exchange(true)) {
        std::cout << "FindDreamsToDownload is already running." << std::endl;
        return;
    }
    m_stopping.store(false);

    thread = boost::thread(&DreamDownloader::FindDreamsThread, this);
    
}

std::optional<std::string> DreamDownloader::GetNextDreamToDownload() {
    // Get the next uncached dream from PlaylistManager
    auto& playlistMgr = g_Player().GetPlaylistManager();
    return playlistMgr.getNextUncachedDream();
}

bool DreamDownloader::IsDreamBeingDownloaded(const std::string& uuid) const {
    {
        std::lock_guard<std::mutex> lock(m_downloadingMutex);
        if (m_currentlyDownloading.has_value() && m_currentlyDownloading.value() == uuid)
            return true;
    }
    return Network::DownloadRegistry::Instance().Contains(uuid);
}
// MARK: Download status
void DreamDownloader::SetDownloadStatus(const std::string& status) {
    std::lock_guard<std::mutex> lock(m_statusMutex);
    m_downloadStatus = status;
}

std::string DreamDownloader::GetDownloadStatus() const {
    std::lock_guard<std::mutex> lock(m_statusMutex);
    return m_downloadStatus;
}

static int64_t SteadyNowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch()).count();
}

void DreamDownloader::SetDiskState(DiskState state, const std::string& why) {
    const auto old = static_cast<DiskState>(m_diskState.exchange(static_cast<int>(state)));
    Cache::CacheManager::getInstance().setStorageWritable(state == DiskState::Ok);
    if (old == state)
        return;
    // The red indicator only says "Disk full" or "Disk"; the log says where and why.
    switch (state) {
    case DiskState::Ok:
        g_Log->Info("Disk state: ok");
        break;
    case DiskState::Full:
        g_Log->Warning("Disk state: full (%s)", why.c_str());
        SetDownloadStatus("Not enough disk space");
        break;
    case DiskState::Unwritable:
        g_Log->Warning("Disk state: can't write to the content folder (%s)", why.c_str());
        SetDownloadStatus("Can't write to the storage location");
        break;
    }
}

std::string DreamDownloader::DiskIndicatorText() const {
    switch (GetDiskState()) {
    case DiskState::Full: return "Disk full";
    case DiskState::Unwritable: return "Disk";
    default: return "";
    }
}

std::string DreamDownloader::DiskErrorText() const {
    switch (GetDiskState()) {
    case DiskState::Full: {
        // What CheckDiskSpace waits for: the floor, or room for a dream that didn't fit.
        const double gb = static_cast<double>(std::max(MinDiskSpace(), m_spaceNeeded.load())) /
                          (1024.0 * 1024.0 * 1024.0);
        char needed[32];
        std::snprintf(needed, sizeof needed, gb >= 10 || gb == static_cast<int>(gb) ? "%.0f GB" : "%.1f GB", gb);
        return std::string("The disk is full. New dreams download only with ") + needed +
               " or more free space.";
    }
    case DiskState::Unwritable:
        return "Can't write to the storage location, so new dreams won't download.";
    default: return "";
    }
}

bool DreamDownloader::CheckDiskSpace() {
    auto& pathManager = Cache::PathManager::getInstance();
    // Without its folders there's no mp4 folder to ask about; the data folder is on the
    // same disk.
    const auto& where = pathManager.storageReady() ? pathManager.mp4Path() : pathManager.rootPath();
    const auto freeSpace = Cache::CacheManager::getInstance().getFreeSpace(where);
    // Past a full disk, also wait for room for the dream that didn't fit. A full disk
    // also keeps the folders from being made, so it comes first.
    const std::uintmax_t needed = std::max(MinDiskSpace(), m_spaceNeeded.load());
    if (freeSpace < needed) {
        SetDiskState(DiskState::Full,
                     where.string() + ": " + std::to_string(freeSpace) + " bytes free, " +
                         std::to_string(needed) + " needed");
        return false;
    }
    if (!pathManager.storageReady()) {
        SetDiskState(DiskState::Unwritable, "folders under " + pathManager.rootPath().string() +
                                                " couldn't be made or written; see the error above");
        return false;
    }
    if (SteadyNowMs() < m_writeBlockedUntilMs.load()) {
        SetDiskState(DiskState::Unwritable, "a download couldn't be written; trying again in a minute");
        return false;
    }
    SetDiskState(DiskState::Ok);
    m_spaceNeeded.store(0);
    return true;
}

void DreamDownloader::Wake() {
    {
        boost::lock_guard<boost::mutex> lock(m_wakeMutex);
        m_wakeRequested = true;
    }
    m_wakeCondition.notify_all();
}

void DreamDownloader::SetPaused(bool paused) {
    if (m_paused.exchange(paused) == paused)
        return;
    g_Log->Info(paused ? "New downloads paused" : "New downloads resumed");
    if (!paused)
        Wake();
}

void DreamDownloader::WaitForWork() {
    // Nothing to download, or no room for it. Look again in a minute, or as soon as Wake()
    // says something changed, such as the playlist. It used to sleep 10 s with no way to wake
    // it, so after a switch to an uncached playlist the client replayed the first dream while
    // the downloader slept (client#835). The wait is a thread interruption point, so
    // StopFindingDreams still ends it at once.
    constexpr int kIdleSeconds = 60;
    boost::unique_lock<boost::mutex> lock(m_wakeMutex);
    m_wakeCondition.timed_wait(lock, boost::posix_time::seconds(kIdleSeconds),
                               [this] { return m_wakeRequested; });
    m_wakeRequested = false;
}

// MARK: Thread function
void DreamDownloader::FindDreamsThread() {
    PlatformUtils::SetThreadName("FindDreamsToDownload");
    
    try {
        // Grab the CacheManager
        Cache::CacheManager& cm = Cache::CacheManager::getInstance();

        // Set a default delay (30 seconds)
        // int delayTime = 30;
        
        // Minimum space in cache/quota to consider downloading (100 MB)
        std::uintmax_t minSpaceForDream = (std::uintmax_t)1024 * 1024 * 100;

        bool quotaWarningLogged  = false;
        bool allCachedWarningLogged = false;

        while (isRunning.load()) {
        //g_Log->Info("Searching for dreams to download...");
        SetDownloadStatus("Searching for dreams to download...");

        // Make sure we have a properly initialized CacheManager
        if (cm.dreamCount() < 1) {
            g_Log->Info("Initializing...");
            SetDownloadStatus("Initializing...");

            boost::this_thread::sleep(boost::get_system_time() +
                                 boost::posix_time::seconds(5));
            continue;
        }
        
        
        
        while (isRunning.load()) {
            // Check for thread interruption
            boost::this_thread::interruption_point();

            // Paused (the settings are open): start nothing, and evict nothing, until
            // SetPaused(false) wakes the wait below.
            if (m_paused.load()) {
                SetDownloadStatus("Downloads paused");
                break;
            }

            // Preflight checklist

            // Check quota status
            bool hasEnoughQuota = cm.hasQuotaToDownload();

            if (!hasEnoughQuota) {
                if (!quotaWarningLogged) {
                    g_Log->Info("Quota too low to grab new videos");
                    quotaWarningLogged = true;
                }
                SetDownloadStatus("Your quota is expired");
                break;
            } else {
                quotaWarningLogged = false;
            }
            
            // First check if there's a dream to download
            auto nextDream = GetNextDreamToDownload();
            if (!nextDream.has_value()) {
                if (!allCachedWarningLogged) {
                    auto& pm = g_Player().GetPlaylistManager();
                    g_Log->Warning(
                        "All %zu dreams in playlist \"%s\" are already cached — "
                        "nothing to download. If unexpected, check your server-side "
                        "playlist assignment (remaining quota: %.2f GB).",
                        pm.getPlaylistSize(),
                        pm.getPlaylistName().c_str(),
                        static_cast<double>(cm.getRemainingQuota()) / (1024.0 * 1024.0 * 1024.0));
                    allCachedWarningLogged = true;
                }
                SetDownloadStatus("All playlist dreams cached");
                break;
            }
            allCachedWarningLogged = false;
            
            // Preflight checks - only clean cache if we have something to download
            
            // Can a download be saved? (Full disk, or a folder that can't be written.)
            if (!CheckDiskSpace())
                break;

            // Is our cache full ? Keep evicting until we have enough space
            bool cacheFull = false;
            while (cm.getRemainingCacheSpace() < minSpaceForDream) {
                // First try to remove the oldest video that's not part of the playlist
                if (!cm.removeOldestVideo(true)) {
                    // If that fails, try removing oldest from playlist too
                    if (!cm.removeOldestVideo(false)) {
                        g_Log->Info("Not enough space in cache remaining : %ju, cannot remove any video", cm.getRemainingCacheSpace());
                        SetDownloadStatus("Your cache is full");
                        cacheFull = true;
                        break;
                    }
                    g_Log->Info("Removed oldest dream from playlist to make space");
                }
            }
            if (cacheFull) break;
            // /Preflight
            
            std::string current_uuid = nextDream.value();
            
            // Mark this dream as being downloaded
            {
                std::lock_guard<std::mutex> lock(m_downloadingMutex);
                m_currentlyDownloading = current_uuid;
            }
            
            g_Log->Info("Processing dream with UUID: %s", current_uuid.c_str());
            if (!cm.hasDiskCachedItem(current_uuid.c_str())) {
                // Check for interruption before making network call
                boost::this_thread::interruption_point();

                const bool downloaded = ClaimAndDownload(current_uuid, /*playlistPrefetch=*/true);

                // Clear the currently downloading flag
                {
                    std::lock_guard<std::mutex> lock(m_downloadingMutex);
                    m_currentlyDownloading.reset();
                }

                if (!downloaded) {
                    // A transient network failure otherwise selects the same
                    // uncached successor again immediately and spins at thousands
                    // of requests per second (especially after shutdown aborts I/O).
                    if (!isRunning.load())
                        break;
                    if (IsDiskSpaceLow())
                        break;  // the disk filled up: wait for the next check
                    boost::this_thread::sleep(boost::get_system_time() +
                                              boost::posix_time::seconds(1));
                }
            }
            
        }

        //SetDownloadStatus("No dream to download");
        WaitForWork();
    }
    
    } catch (boost::thread_interrupted&) {
        g_Log->Info("FindDreamsThread interrupted");
    }
    
    // Clear any currently downloading flag when exiting
    {
        std::lock_guard<std::mutex> lock(m_downloadingMutex);
        m_currentlyDownloading.reset();
    }
    
    g_Log->Info("Exiting FindDreamsThreads()");
}

std::future<bool> DreamDownloader::DownloadImmediately(const std::string& uuid, std::function<void(bool, const std::string&)> callback) {
    return std::async(std::launch::async,
        [this, uuid, callback]() {
            return this->DownloadDreamNow(uuid, callback);
        }
    );
}

bool DreamDownloader::ClaimAndDownload(const std::string& uuid, bool playlistPrefetch) {
    auto& registry = Network::DownloadRegistry::Instance();
    // Claim before fetching the link so a Next landing meanwhile waits to
    // attach instead of starting its own download.
    if (!registry.Claim(uuid)) {
        g_Log->Info("Dream %s is already downloading, skipping", uuid.c_str());
        return false;
    }

    std::shared_ptr<Network::ProgressiveHttpStream> stream;
    // Release the entry on every exit, including thread interruption.
    struct Unclaim {
        const std::string& uuid;
        const std::shared_ptr<Network::ProgressiveHttpStream>& stream;
        ~Unclaim() { Network::DownloadRegistry::Instance().Remove(uuid, stream.get()); }
    } unclaim{uuid, stream};

    SetDownloadStatus("Requesting...");
    auto link = EDreamClient::GetDreamDownloadLink(uuid);
    if (link.empty()) {
        g_Log->Error("Download link denied");
        SetDownloadStatus("Download link denied");
        return false;
    }
    g_Log->Info("Download link received: %s", link.c_str());
    SetDownloadStatus("");

    return DownloadDream(uuid, link, stream, playlistPrefetch);
}

bool DreamDownloader::DownloadDream(const std::string& uuid, const std::string& downloadLink,
                                    std::shared_ptr<Network::ProgressiveHttpStream>& stream,
                                    bool playlistPrefetch) {
    // Grab the CacheManager
    Cache::CacheManager& cm = Cache::CacheManager::getInstance();
    
    fs::path savePath = Cache::PathManager::getInstance().mp4Path();

    if (uuid.empty() || downloadLink.empty() || savePath.empty()) {
        g_Log->Error("Invalid input parameters for DownloadDream");
        return false;
    }
    if (!ClientIdentity::IsSafeId(uuid)) {
        g_Log->Warning("Not downloading dream %.60s: its id isn't a UUID", uuid.c_str());
        return false;
    }

    auto dream = cm.getDream(uuid);
    if (!dream) {
        g_Log->Error("No metadata for dream %s, cannot download", uuid.c_str());
        return false;
    }

    try {
        if (!fs::exists(savePath)) {
            fs::create_directories(savePath);
        }
    } catch (const fs::filesystem_error& e) {
        g_Log->Error("Failed to create mp4 directory: %s", e.what());
        return false;
    }

    // Download into .tmp first; the player may read it while it fills.
    fs::path tmpPath = savePath / (uuid + ".tmp");
    fs::path finalPath = savePath / (uuid + ".mp4");

    stream = std::make_shared<Network::ProgressiveHttpStream>();
    if (!stream->Start(downloadLink, tmpPath.string(),
                       /*downloadAbort=*/[this]() { return m_stopping.load(); })) {
        g_Log->Error("Failed to start download of dream %s", uuid.c_str());
        stream.reset();
        return false;
    }
    Network::DownloadRegistry::Instance().Publish(uuid, stream);

    const std::string progressName = "Downloading dream: " + dream->name;
    bool committed = false;
    // Unless the file reached the cache, stop the transfer (failing any
    // attached reader) and drop the partial file.
    struct Cleanup {
        const std::string& progressName;
        Network::ProgressiveHttpStream& stream;
        const fs::path& tmpPath;
        const bool& committed;
        ~Cleanup() {
            g_NetworkManager->Remove(progressName);
            if (!committed) {
                g_Log->Info("Stopping uncommitted prefetch %s (readers=%d done=%d finished=%d)",
                            stream.Label().c_str(), stream.Readers(),
                            stream.Done() ? 1 : 0, stream.Finished() ? 1 : 0);
                stream.Stop();
                std::error_code ec;
                fs::remove(tmpPath, ec);
            }
        }
    } cleanup{progressName, *stream, tmpPath, committed};

    auto& playlistMgr = g_Player().GetPlaylistManager();
    bool loggedUnpublished = false;
    while (!stream->Done()) {
        if (playlistPrefetch && !playlistMgr.containsDream(uuid)) {
            // Unpublish first so no clip can attach while we decide.
            Network::DownloadRegistry::Instance().Remove(uuid, stream.get());
            if (stream->Readers() == 0) {
                g_Log->Info("Cancelling prefetch of %s: no longer in the playlist", uuid.c_str());
                SetDownloadStatus("");
                return false;
            }
            if (!loggedUnpublished) {
                loggedUnpublished = true;
                g_Log->Info("Prefetch of %s no longer in the playlist; unpublished, "
                            "keeping it for %d reader(s)", uuid.c_str(), stream->Readers());
            }
        }

        const int64_t size = stream->Size();
        const int64_t got = stream->BytesDownloaded();
        g_NetworkManager->UpdateProgress(progressName, "Active",
                                         size > 0 ? 100.0 * got / size : 0.0,
                                         static_cast<double>(got));
        // How often the F2 overlay's download progress moves.
        boost::this_thread::sleep(boost::get_system_time() +
                                  boost::posix_time::milliseconds(100));
    }

    if (!stream->Finished()) {
        // Couldn't write it. Out of room: don't try again until there's room for the
        // whole dream. Otherwise (permissions, a failing disk): wait a minute. Either
        // way, not at once, or the loop downloads and drops a dream every few seconds
        // (#903). Checked before Cleanup drops the partial file.
        if (stream->WriteFailed()) {
            const int64_t size = stream->Size();
            const int64_t missing = size > 0 ? size - stream->BytesDownloaded() : 0;
            const auto freeSpace = cm.getFreeSpace(savePath);
            const std::uintmax_t room = missing > 0 ? static_cast<std::uintmax_t>(missing)
                                                    : 1024 * 1024;  // size unknown
            const std::string error = stream->WriteError();
            const std::string why = tmpPath.string() + ": " + (error.empty() ? "write failed" : error);
            if (freeSpace < room) {
                g_Log->Warning("Ran out of disk space downloading dream %s to %s (%lld bytes, %llu free): %s",
                               uuid.c_str(), tmpPath.string().c_str(), (long long)size,
                               (unsigned long long)freeSpace, error.c_str());
                m_spaceNeeded.store(size > 0 ? static_cast<std::uintmax_t>(size) : 0);
                SetDiskState(DiskState::Full, why);
            } else {
                g_Log->Warning("Couldn't write dream %s to %s with %llu bytes free: %s",
                               uuid.c_str(), tmpPath.string().c_str(),
                               (unsigned long long)freeSpace, error.c_str());
                m_writeBlockedUntilMs.store(SteadyNowMs() + 60 * 1000);
                SetDiskState(DiskState::Unwritable, why);
            }
            return false;
        }
        SetDownloadStatus("Download failed for " + dream->name);
        g_Log->Error("Failed to download dream %s", uuid.c_str());
        return false;
    }

    // If we have an MD5 hash in the metadata, verify it
    if (!dream->md5.empty()) {
        std::string downloadedMd5 = PlatformUtils::CalculateFileMD5(tmpPath.string());
        if (downloadedMd5 != dream->md5) {
            g_Log->Error("md5 mismatch for %s. Expected: %s, Got: %s",
                         uuid.c_str(), dream->md5.c_str(), downloadedMd5.c_str());
            EDreamClient::ReportMD5Failure(uuid, downloadedMd5, false);
            return false;
        }
        // TODO : remove that from log at some point
        g_Log->Info(std::string("md5 match ") + dream->md5);
    } else {
        // TODO : remove that from log at some point
        g_Log->Info("No md5 in metadata");
    }

    // Rename tmp to mp4; attached readers carry on from the new path
    if (!stream->CommitTo(finalPath.string())) {
        g_Log->Error("Failed to rename tmp file to mp4 for %s", uuid.c_str());
        return false;
    }
    committed = true;

    g_Log->Info("Successfully downloaded and saved dream to %s", finalPath.string().c_str());
    SetDownloadStatus("");
    
    Cache::CacheManager::DiskCachedItem newDiskItem;
    newDiskItem.uuid = uuid;
    newDiskItem.version = dream->video_timestamp;
    newDiskItem.downloadDate = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
    newDiskItem.md5 = dream->md5;

    cm.addDiskCachedItem(newDiskItem);
    cm.decreaseRemainingQuota(dream->size);
    
    return true;
}

// This is used in instant download context, it's run asynchronously above
// Multiple actions are required to grab the link and download the file
// Then a callback will start playing the dream immediately on the correct thread
bool DreamDownloader::DownloadDreamNow(const std::string& uuid, std::function<void(bool, const std::string&)> callback) {
    g_Log->Info("Immediately downloading dream with UUID: %s", uuid.c_str());
    Cache::CacheManager& cm = Cache::CacheManager::getInstance();

    if (!cm.hasDiskCachedItem(uuid.c_str())) {
        // Evict old videos if cache is full
        std::uintmax_t minSpaceForDream = (std::uintmax_t)1024 * 1024 * 100;
        while (cm.getRemainingCacheSpace() < minSpaceForDream) {
            if (!cm.removeOldestVideo(true)) {
                if (!cm.removeOldestVideo(false)) {
                    g_Log->Info("DownloadDreamNow: cache full, cannot make space");
                    break;
                }
            }
        }

        bool success = ClaimAndDownload(uuid, /*playlistPrefetch=*/false);

        if (success) {
            g_Log->Info("Successfully immediately downloaded dream with UUID: %s", uuid.c_str());
        } else {
            g_Log->Info("Failed to immediately download dream with UUID: %s", uuid.c_str());
        }

        // Execute the callback if provided
        if (callback) {
            callback(true, uuid);
        }

        return success;
    }
    
    return false;
}


}
