//
//  DreamDownloader.h
//  ScreenSaver
//
//  Created by Guillaume Louel on 15/07/2024.
//

#ifndef DreamDownloader_h
#define DreamDownloader_h

#include <stdio.h>
#include <cstdint>
#include <vector>
#include <string>
#include <set>
#include <mutex>
#include <future>
#include <boost/thread.hpp>
#include <filesystem>
#include <optional>

namespace fs = std::filesystem;

namespace Network
{
class ProgressiveHttpStream;
}

namespace ContentDownloader
{

class DreamDownloader {
public:
    DreamDownloader() : isRunning(false) {}
    ~DreamDownloader() {
        StopFindingDreams();
    }

    void FindDreamsToDownload(); 
    bool IsRunning() const { return isRunning.load(); }

    void StopFindingDreams()  {
        m_stopping.store(true);
        isRunning.store(false);
        if (thread.joinable()) {
            thread.interrupt();
            thread.join();
        }
    }
    
    // Get the next dream to download from PlaylistManager
    std::optional<std::string> GetNextDreamToDownload();

    // Ends the downloader's idle wait now, e.g. when the playlist changes and there may be
    // new dreams to fetch (client#835).
    void Wake();

    // While the settings are open, no new download starts and nothing is evicted to make
    // room for one; a download under way finishes. Unpausing looks for work at once.
    // Playback's own streaming isn't affected.
    void SetPaused(bool paused);
    bool IsPaused() const { return m_paused.load(); }
    
    // Check if a dream is currently being downloaded, by us or by the player
    bool IsDreamBeingDownloaded(const std::string& uuid) const; 
    
    // Whether downloads can be saved, for the red Disk indicator (#903).
    enum class DiskState { Ok, Full, Unwritable };
    DiskState GetDiskState() const { return static_cast<DiskState>(m_diskState.load()); }
    bool IsDiskSpaceLow() const { return GetDiskState() != DiskState::Ok; }
    // The indicator's label: "Disk full" when out of space, "Disk" when the folder can't be
    // written for another reason; empty when all is well.
    std::string DiskIndicatorText() const;
    // The disk problem in a sentence for the settings, or empty if there's none (#603).
    std::string DiskErrorText() const;
    // Looks at the disk now and sets the state; true if a download can be saved.
    bool CheckDiskSpace();
    
    std::future<bool> DownloadImmediately(const std::string& uuid, std::function<void(bool, const std::string&)> callback = nullptr);

    bool DownloadDreamNow(const std::string& uuid, std::function<void(bool, const std::string&)> callback = nullptr);

    void SetDownloadStatus(const std::string& status);
    std::string GetDownloadStatus() const;

private:
    void FindDreamsThread();

    // Download uuid unless someone already is; shared with the player via
    // Network::DownloadRegistry so Next on it never starts a second copy.
    // playlistPrefetch: cancel if the dream leaves the playlist (e.g. a
    // playlist switch) while no clip is reading it.
    bool ClaimAndDownload(const std::string& uuid, bool playlistPrefetch);
    bool DownloadDream(const std::string& uuid, const std::string& downloadLink,
                       std::shared_ptr<Network::ProgressiveHttpStream>& stream,
                       bool playlistPrefetch);
    std::atomic<bool> m_stopping{false};
    std::atomic<bool> m_paused{false};
    
    boost::thread thread;
    std::atomic<bool> isRunning;
    
    // Track currently downloading dream
    mutable std::mutex m_downloadingMutex;
    std::optional<std::string> m_currentlyDownloading;

    // Download status
    mutable std::mutex m_statusMutex;
    std::string m_downloadStatus;
    
    // why: where and what went wrong, for the log.
    void SetDiskState(DiskState state, const std::string& why = "");
    std::atomic<int> m_diskState{static_cast<int>(DiskState::Ok)};
    std::atomic<std::uintmax_t> m_spaceNeeded{0};  // free space a download that hit a full disk needed
    std::atomic<int64_t> m_writeBlockedUntilMs{0};  // after a failed write with room left: wait

    // Idle wait between searches, which Wake() ends early.
    void WaitForWork();
    boost::mutex m_wakeMutex;
    boost::condition_variable m_wakeCondition;
    bool m_wakeRequested = false;

};

}



#endif /* DreamDownloader_h */
