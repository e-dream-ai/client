#ifndef _EDREAMCLIENT_H_
#define _EDREAMCLIENT_H_

#include <future>
#include <memory>
#include <optional>
#include <atomic>
#include <mutex>
#include <condition_variable>
#include <tuple>
#include <sstream>
#include <chrono>
#include <utility>
#include <boost/asio.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/json.hpp>
#include "Networking.h"
#include "PlaylistManager.h"

class EDreamClient
{
  public:
    enum class ValidationFailureReason { None, InvalidSession, TransientFailure };
    struct ValidateCodeResult {
        bool success;
        ValidationFailureReason reason;
        int httpCode;
        std::string message;
        std::string errorCode;
        int retryAfterSeconds = -1;
    };

    // SignedOut: the account signed out (or another signed in) while Hello was waiting
    // for its reply, which was dropped. Not a failure of the session: nothing to retry.
    enum class HelloFailureReason { None, InvalidSession, TransientFailure, SignedOut };
    struct HelloResult {
        bool success;
        HelloFailureReason reason;
        int httpCode;
        std::string message;
        std::string playlistUUID;
        // The reply came from the GET, the POST being missing (an older backend, #1083).
        bool legacy = false;
    };
    // Why Hello is sent (POST /client/hello's "reason"): at launch and sign-in, or the hourly
    // refresh, which the server counts apart.
    enum class HelloReason { Start, Refresh };

  public:
    struct SendCodeResult {
        bool success;
        int httpCode;
        std::string message;
        std::string errorCode;
        int retryAfterSeconds = -1;
    };

  private:
    static std::atomic<bool> fIsLoggedIn;
    static std::atomic<uint64_t> fAccountGeneration;
    // Held while forgetting the account and while applying a reply to it (#1076).
    static std::mutex fAccountMutex;
    static std::atomic<bool> fAuthRetryAbort;
    static std::atomic<bool> fAuthRetryPending;
    static std::atomic<bool> fInitialAuthComplete;  // true once first auth refresh attempt has finished
    static std::atomic<int> fCpuUsage;
    static std::mutex fAuthMutex;
    static std::condition_variable fAuthCV;
    static std::mutex fWebSocketMutex;
public:
    static std::atomic<bool> fIsWebSocketConnected;
private:
    static HelloResult HelloDetailed(HelloReason why = HelloReason::Start);
    static std::string Hello();
    static long long remainingQuota;
    static std::chrono::system_clock::time_point quotaExpiresAt;
    
    static std::future<bool> FetchPlaylistAsync(const std::string& uuid);
    static std::future<bool> FetchDefaultPlaylistAsync();
    static std::future<bool> FetchDreamMetadataAsync(const std::string& uuid);
    static std::future<std::string> GetDreamDownloadLinkAsync(const std::string& uuid);
    static std::future<void> SendPlayingDreamAsync(const std::string& uuid);
    
    static void ParseAndSaveCookies(const Network::spCFileDownloader& spDownload);

    // Why PerformAuthenticated gave up.
    enum class RequestFailure {
        None,
        Aborted,          // shutting down
        Failed,           // no answer, or an error that isn't about the session
        SessionRejected,  // still refused after refreshing
        RefreshRejected,  // the refresh itself was refused: the session is dead
        RefreshFailed,    // the refresh couldn't be made (network, server error)
    };
    struct AuthenticatedResponse {
        Network::spCFileDownloader download;  // the last attempt; null if none was made
        RequestFailure failure = RequestFailure::Failed;
        long httpCode = 0;
        bool timedOut = false;  // gave up waiting for the server (see Network::Timeouts)
        explicit operator bool() const { return failure == RequestFailure::None; }
    };
    struct AuthenticatedOptions {
        int attempts = 3;
        bool any4xxIsAuth = false;  // refresh on every 4xx, not only 400 and 401
        // 404 and 405 mean the endpoint isn't there (an older backend), not a rejected
        // session: fail at once, without a refresh or another try.
        bool missingEndpointFails = false;
        // Quick unless the answer can be large or slow to prepare (kLargeTimeouts).
        Network::Timeouts timeouts = Network::kQuickTimeouts;
    };
    // A request to an authenticated endpoint, as a POST of postBody when given. See the
    // definition. Use this for every such endpoint instead of calling Perform directly.
    static AuthenticatedResponse PerformAuthenticated(
        const char* name, const std::string& url, const std::string* postBody,
        const AuthenticatedOptions& options);
    static AuthenticatedResponse PerformAuthenticated(
        const char* name, const std::string& url, const std::string* postBody = nullptr);

  public:
    static void EnsureIOContext();
    static void InitializeClient();
    static void DeinitializeClient();
    static void SendGoodbyeAndDisconnect();
    static std::string GetCurrentServerPlaylist();

    // The user's dislikes, or nullopt if they couldn't be fetched: an empty list is an
    // answer, not a failure (#1076).
    static std::optional<std::vector<std::string>> FetchUserDislikes();
    static bool FetchPlaylist(std::string_view uuid);
    static bool FetchDefaultPlaylist();
    static bool FetchDreamMetadata(std::string uuid);
    static bool FetchDreamsMetadata(const std::vector<std::string>& uuids);
    // Fetches metadata for a single batch (<= server uuid cap). Callers should
    // use FetchDreamsMetadata(), which pages large requests into batches.
    static bool FetchDreamsMetadataBatch(const std::vector<std::string>& uuids);
    static std::string GetDreamDownloadLink(const std::string& uuid);
    
    // May wait on the server for missing dream metadata and the first dream's
    // streaming link, so never call it on the render thread (#913). `offline`
    // says whether to stay off the network; by default, the player's mode now.
    static std::vector<PlaylistEntry> ParsePlaylist(std::string_view uuid,
                                                    std::optional<bool> offline = std::nullopt);


    static PlaylistMetadata ParsePlaylistMetadata(std::string_view uuid);

    // Telemetry reporting
    static void SendTelemetry(const std::string& eventType, const boost::json::object& eventData);
    static void ReportMD5Failure(const std::string& uuid, const std::string& foundMd5, bool isStreaming);
    static void ReportVideoInvalidated(const std::string& uuid, const std::string& oldMd5, const std::string& newMd5);
    
    static std::future<bool> EnqueuePlaylistAsync(const std::string& uuid);
    static bool EnqueuePlaylist(std::string_view uuid);
    static bool GetDreams(int _page = 0, int _count = -1);

    static bool IsLoggedIn();
    static bool IsAuthRetryPending();  // true while transient auth failure retry loop is running; do not show "log in" UI
    static bool HasCompletedInitialAuth();  // true once first auth refresh attempt has completed (success or failure)
    // A session or API key is saved, so startup signs in without the wizard. Usable before
    // auth starts, e.g. to keep the player hidden behind the wizard.
    static bool HasSavedSignIn();
    static bool Authenticate();
    static void SignOut();
    // Clears what belongs to the signed-in account (#1076): dislikes, current playlist,
    // NSFW setting, resume point, quota and any leftover credentials. Videos, cached
    // playlists and dream records stay.
    static void ForgetAccount();
    // ForgetAccount() for a session found dead (rejected at launch or by the auth retry),
    // which signs out without SignOut(); refilters the playlist the player has.
    static void ForgetAccountAfterLostSession(const char* why);
    // Changes at sign-out and whenever the account is forgotten. A reply to a request made
    // under an older value belongs to an account no longer signed in, and is dropped:
    // record it before the request, and check it with AccountMutex() held while applying.
    static uint64_t AccountGeneration() { return fAccountGeneration.load(); }
    static std::mutex& AccountMutex() { return fAccountMutex; }
    static void DidSignIn();
    static void TestSignInAfterSignOut();
    // Auth v2
    static SendCodeResult SendCode();
    static ValidateCodeResult ValidateCodeDetailed(const std::string& code);
    /// Same as SendCode(); public return type for UI code outside this class.
    static std::pair<bool, std::string> SendVerificationCodeOutcome();
    static bool ValidateCode(const std::string& code);
    enum class AuthRefreshResult { Success, InvalidSession, TransientFailure };
    static AuthRefreshResult RefreshSealedSession(const std::string& rejectedSession = std::string());
    static bool SignInWithApiKey(const std::string& apiKey);
    static bool LoginWithMagicLinkCode();

    // Appends the appropriate auth header to a request: wos-session cookie if we
    // have a sealed session, Api-Key header if we have an API key, nothing otherwise.
    // Returns the sealed session it sent, or "".
    static std::string AppendAuthHeader(Network::spCFileDownloader& spDownload);
    
    static constexpr int DREAMS_PER_PAGE = 10;

  public:
    static void ConnectRemoteControlSocket();
    static void SendPlayingDream(std::string uuid);
    // Report that playback of a dream ended (#691): why, how far through it
    // got, and how long it played.
    static void SendFinishedDream(const std::string& uuid, std::string_view reason,
                                  uint32_t frame, uint32_t frameCount,
                                  double seconds);
    static void SendPing();
    static void SendStateUpdate();  // Send state update immediately when values change
    static void UnbindWebSocketCallbacks();
    static bool IsWebSocketConnected();  // Check actual socket connection status

    static void Like(std::string uuid);
    static void Dislike(std::string uuid);
    static void Report(std::string uuid);
    static void SetCPUUsage(int _cpuUsage);
    static void SetQuota(long long quota, std::chrono::system_clock::time_point expiresAt);

  private:
    static boost::asio::io_context* io_context;
    static boost::asio::steady_timer* ping_timer;
    static boost::asio::steady_timer* quota_timer;
    // Asio timers aren't thread-safe, and io_context can be run by more than
    // one thread (each connect starts one) while SendPing is also called
    // directly. Every use of a timer goes through its strand (#873). Separate
    // strands, so a slow quota request doesn't hold up pings.
    using TimerStrand = boost::asio::strand<boost::asio::io_context::executor_type>;
    static TimerStrand* ping_strand;
    static TimerStrand* quota_strand;
    static void ScheduleNextPing();
    // SendStateUpdate pings at most this often (#1047).
    static constexpr std::chrono::seconds kMinStateUpdateInterval{1};
    static void ScheduleNextQuotaUpdate();
    static void UpdateQuota();
    static void UpdateQuotaLegacy();
    // Reads quota and quotaExpiresAt from a Hello or /client/quota reply.
    static void ApplyQuotaReply(const boost::json::object& data, const char* who);
    static void SendGoodbye();

};

#endif /* _EDREAMCLIENT_H_ */
