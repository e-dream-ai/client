//
//  UpdateChecker.h
//  Client
//

#ifndef CLIENT_UPDATE_CHECKER_H
#define CLIENT_UPDATE_CHECKER_H

#include <string>

// Tells Windows and Linux that a newer version is published (#1102). The Mac has Sparkle;
// here nothing is downloaded or installed. The client reads a small file that the release
// script publishes next to the appcast, {"windows": "0.17.6", "linux": "0.17.6"}, and when
// the version for this platform is newer than the running one, the yellow Update indicator
// shows (client.h) and Settings says how to update (UpdateNotice.h).
namespace UpdateChecker
{
    // The promoted release, where the new version can be downloaded on both platforms.
    constexpr const char* kReleasesUrl = "https://github.com/e-dream-ai/client/releases/latest";

    // Called every couple of seconds from the render loop. Starts a check on a worker thread
    // when one is due: shortly after the first call, then once a day. Never blocks.
    void Tick();
    // No more checks; waits for one in flight to finish. Call before the network manager
    // shuts down, since a check uses libcurl.
    void Stop();
    // True once a check found a published version newer than the running one.
    bool IsUpdateAvailable();
    // The version IsUpdateAvailable() is about, or empty.
    std::string LatestVersion();
    // The command that updates this install, for Settings: winget on Windows; empty where
    // the only way is downloading from kReleasesUrl.
    std::string UpdateCommand();
}

#endif // CLIENT_UPDATE_CHECKER_H
