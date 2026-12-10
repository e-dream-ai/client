#include <sio_client.h>
#include <boost/asio.hpp>
#include <boost/asio/ssl.hpp>
#include <cstdio>
#include <cstdlib>
#include <future>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <chrono>
#include <utility>
#include <algorithm>
#include <cctype>
#include <cmath>
#include <unordered_set>
#ifndef WIN32
#include <unistd.h>
#endif
#include <ctime>

#include "ContentDownloader.h"
#include "Log.h"
#include "Player.h"
#include "Settings.h"
#include "ServerConfig.h"
#include "NetworkConfig.h"
#include "PathManager.h"
#include "SaveFile.h"
#include "client.h"
#include "Hud.h"
#include "clientversion.h"
#include "EDreamClient.h"
#include "JSONUtil.h"
#include "ClientIdentity.h"
#include "CacheManager.h"

#include "client.h"

// The time of the server's dislike list at the last sync: dislikesUpdatedAt, "none" when the
// server said null (never voted), or "" for never synced, so the first Hello always syncs.
static constexpr const char* kDislikesUpdatedAtKey = "settings.content.dislikes_updated_at";
static constexpr const char* kNsfwAllowedKey = "settings.content.nsfw_allowed";

static sio::client s_SIOClient;
// Set by SignOut(), cleared by the next ConnectRemoteControlSocket() (called after a
// sign-in). While set, the socket must not come back: the sio client's own reconnect is
// stopped, and a connection that opens anyway is closed and logged as a warning.
static std::atomic<bool> s_SocketBlockedBySignOut(false);

namespace json = boost::json;
using namespace ContentDownloader;

class ParserHelper {
public:
    static std::vector<std::string> ParseSubPlaylist(boost::json::object item);
};

static void OnWebSocketMessage(sio::event& event);

// TODO: this is imperfect, temporary until we clean up the connection callback thing
static bool shownSettingsOnce = false;

static ShowPreferencesCallback_t gShowPreferencesCallback = nullptr;
void ESSetShowPreferencesCallback(ShowPreferencesCallback_t _callback)
{
    gShowPreferencesCallback = _callback;
}
void ESShowPreferences()
{
    if (gShowPreferencesCallback != nullptr)
    {
        gShowPreferencesCallback();
    }
}

static ShowFirstTimeSetupCallback_t gShowFirstTimeSetupCallback = nullptr;
void ESSetShowFirstTimeSetupCallback(ShowFirstTimeSetupCallback_t _callback)
{
    gShowFirstTimeSetupCallback = _callback;
}
void ESShowFirstTimeSetup()
{
    if (gShowFirstTimeSetupCallback != nullptr)
    {
        gShowFirstTimeSetupCallback();
    }
}

bool ESHasFirstTimeSetupCallback()
{
    return gShowFirstTimeSetupCallback != nullptr;
}

static QuitCallback_t gQuitCallback = nullptr;
void ESSetQuitCallback(QuitCallback_t _callback)
{
    gQuitCallback = _callback;
}
bool ESRequestQuit()
{
    if (gQuitCallback == nullptr)
        return false;
    gQuitCallback();
    return true;
}

long long EDreamClient::remainingQuota = 0;
std::chrono::system_clock::time_point EDreamClient::quotaExpiresAt = std::chrono::system_clock::now();

std::atomic<bool> EDreamClient::fIsLoggedIn(false);
std::atomic<uint64_t> EDreamClient::fAccountGeneration(0);
std::mutex EDreamClient::fAccountMutex;
std::atomic<bool> EDreamClient::fAuthRetryAbort(false);
std::atomic<bool> EDreamClient::fAuthRetryPending(false);
std::atomic<bool> EDreamClient::fInitialAuthComplete(false);
std::atomic<int> EDreamClient::fCpuUsage(0);
std::mutex EDreamClient::fAuthMutex;
std::condition_variable EDreamClient::fAuthCV;
std::mutex EDreamClient::fWebSocketMutex;
std::atomic<bool> EDreamClient::fIsWebSocketConnected(false);
std::atomic<int> fWebSocketConnectionAttempts(0);

static void SetNewAndDeleteOldString(std::atomic<char*>& str, char* newval)
{
    char* toDelete = str.exchange(newval);

    if (toDelete != nullptr)
        delete[] toDelete;
}

static void SetNewAndDeleteOldString(
    std::atomic<char*>& str, const char* newval,
    boost::memory_order mem_ord = boost::memory_order_relaxed)
{
    if (newval == nullptr)
    {
        SetNewAndDeleteOldString(str, (char*)nullptr, mem_ord);
        return;
    }
    size_t len = strlen(newval) + 1;
    char* newStr = new char[len];
    memcpy(newStr, newval, len);
    SetNewAndDeleteOldString(str, newStr);
}


// Never destroyed, so plain pointers. Detached threads may still be running
// io_context->run() at process exit, and ~io_context waits for operations that
// will never complete, so destroying it hung the exit. Releasing unique_ptrs
// from an atexit hook avoided that but raced those threads' reads of the
// pointers (#873). The OS frees the memory.
boost::asio::io_context* EDreamClient::io_context = nullptr;
boost::asio::steady_timer* EDreamClient::ping_timer = nullptr;
boost::asio::steady_timer* EDreamClient::quota_timer = nullptr;
EDreamClient::TimerStrand* EDreamClient::ping_strand = nullptr;
EDreamClient::TimerStrand* EDreamClient::quota_strand = nullptr;

void EDreamClient::EnsureIOContext()
{
    if (!io_context) {
        io_context = new boost::asio::io_context();
        ping_strand = new TimerStrand(io_context->get_executor());
        quota_strand = new TimerStrand(io_context->get_executor());
        // On their strands, so their completion handlers are serialized too.
        ping_timer = new boost::asio::steady_timer(*ping_strand);
        quota_timer = new boost::asio::steady_timer(*quota_strand);
    }
}

static void OnQuotaUpdate(sio::event& _wsEvent);

// The server replies with "Validation error" when it rejects one of our
// remote-control events, and "Error" when it can't act on one (e.g. an
// unknown dream). Neither says which event it was, so log the message.
static const char* const kServerErrorEvents[] = {"Validation error", "Error"};

static void OnServerError(sio::event& _wsEvent)
{
    std::string message;
    auto msg = _wsEvent.get_message();
    if (msg && msg->get_flag() == sio::message::flag_object)
    {
        const auto& map = msg->get_map();
        auto it = map.find("error");
        if (it != map.end() && it->second &&
            it->second->get_flag() == sio::message::flag_string)
            message = it->second->get_string();
    }
    else if (msg && msg->get_flag() == sio::message::flag_string)
    {
        message = msg->get_string();
    }
    g_Log->Error("WebSocket server error (%s): %s", _wsEvent.get_name().c_str(),
                 message.empty() ? "<no message>" : message.c_str());
}

static void BindRemoteControlEvents(const sio::socket::ptr& socket)
{
    socket->off("new_remote_control_event");
    socket->on("new_remote_control_event", &OnWebSocketMessage);
    socket->off("quota_update");
    socket->on("quota_update", &OnQuotaUpdate);
    for (const char* event : kServerErrorEvents)
    {
        socket->off(event);
        socket->on(event, &OnServerError);
    }
}

// MARK: Ping via websocket
// When the last ping went out, in steady_clock ticks; SendPing runs on more than
// one thread.
static std::atomic<std::chrono::steady_clock::rep> s_lastPingTicks{0};

void EDreamClient::SendPing()
{
    s_lastPingTicks.store(std::chrono::steady_clock::now().time_since_epoch().count());

    // Check if websocket is connected
    auto socket = s_SIOClient.socket("/remote-control");
    if (!socket) {
        g_Log->Warning("SendPing: WebSocket not connected, skipping ping");
        ScheduleNextPing();
        return;
    }

    // Only mark connected / bind once the namespace is actually open. Emits before
    // open are queued by the sio client and flushed on CONNECT.
    if (!fIsWebSocketConnected.load() && s_SIOClient.opened()) {
        g_Log->Info("SendPing: Socket open but not marked connected, binding callbacks now");
        BindRemoteControlEvents(socket);
        fIsWebSocketConnected.exchange(true);
    }

    // Send simple ping first (for backwards compatibility / basic keepalive)
    socket->emit("ping");
    g_Log->Info("WebSocket emit: event='ping'");

    // Get current player state
    // Copies: the main thread destroys the clip, and rewrites its frame metadata, while
    // this runs.
    const std::optional<CPlayer::PlayingDream> playingDream = g_Player().CopyCurrentPlayingDream();
    const std::optional<ContentDecoder::sFrameMetadata> frameMetadata =
        g_Player().CopyCurrentFrameMetadata();

    // Create state sync message
    std::shared_ptr<sio::object_message> ms =
        std::dynamic_pointer_cast<sio::object_message>(
            sio::object_message::create());

    // Add current dream UUID if available
    std::string dreamUUID = "none";
    if (playingDream && !playingDream->uuid.empty()) {
        dreamUUID = playingDream->uuid;
        ms->insert("dream_uuid", dreamUUID);
    }

    // Add current playlist UUID if available
    std::string playlistUUID = g_Settings()->Get("settings.content.current_playlist_uuid", std::string(""));
    if (!playlistUUID.empty()) {
        ms->insert("playlist", playlistUUID);
    }

    // Add current timecode using the same calculation as the HUD display
    // This ensures timecode in state_sync matches what's shown on screen
    double timecode = 0.0;
    if (frameMetadata && playingDream) {
        double baseFps = playingDream->fps;
        auto [currentTime, totalTime] = CElectricSheep::CalculateTimecode(&*frameMetadata, baseFps);
        timecode = currentTime;
    }
    if (timecode < 0.0) timecode = 0.0;  // Clamp to 0 if negative
    ms->insert("timecode", std::to_string(timecode));

    // Add HUD state
    std::string hudState = "none";
    Hud::spCHudManager hudManager = g_Client()->GetHudManager();
    if (hudManager) {
        auto helpEntry = hudManager->Get("helpmessage");
        auto statsEntry = hudManager->Get("dreamstats");

        if (helpEntry && helpEntry->Visible()) {
            hudState = "help";
        } else if (statsEntry && statsEntry->Visible()) {
            hudState = "stats";
        }
        ms->insert("hud", hudState);
    }

    // Add paused state
    std::string pausedState = g_Player().IsPaused() ? "true" : "false";
    ms->insert("paused", pausedState);

    // Add playback speed (FPS)
    double playbackSpeed = g_Player().GetPerceptualFPS();
    ms->insert("playback_speed", std::to_string(playbackSpeed));

    // Send state sync data
    sio::message::list list;
    list.push(ms);
    socket->emit("state_sync", list);

    // Log EXACTLY what was sent to socket
    g_Log->Info("WebSocket emit: event='state_sync' data={dream_uuid:'%s', playlist:'%s', timecode:%g, hud:'%s', paused:'%s', playback_speed:%g}",
                dreamUUID.c_str(),
                !playlistUUID.empty() ? playlistUUID.c_str() : "none",
                timecode,
                hudState.c_str(),
                pausedState.c_str(),
                playbackSpeed);

    ScheduleNextPing();
}

void EDreamClient::ScheduleNextPing()
{
    // SendPing runs on the connect thread too, not only from the timer.
    boost::asio::dispatch(*ping_strand, [timer = ping_timer]() {
        timer->expires_after(std::chrono::seconds(30));
        timer->async_wait([](const boost::system::error_code& ec) {
            if (!ec) {
                SendPing();
            }
        });
    });
}

void EDreamClient::SendStateUpdate()
{
    // Post to io_context thread for thread safety
    // boost::asio timers are not thread-safe for cancel() from multiple threads
    if (io_context && !io_context->stopped()) {
        boost::asio::post(*ping_strand, [timer = ping_timer]() {
            // At most one ping per kMinStateUpdateInterval. A state that flips
            // every frame once sent ~240 pings a second, and every ping is a
            // database write on the server (#1047). Changes within the interval
            // share one ping when it's up, carrying the state as it is then.
            using Clock = std::chrono::steady_clock;
            const Clock::time_point earliest =
                Clock::time_point(Clock::duration(s_lastPingTicks.load())) +
                kMinStateUpdateInterval;
            if (Clock::now() >= earliest) {
                timer->cancel();
                SendPing();
                return;
            }
            if (timer->expiry() <= earliest)
                return;  // a ping is already due by then
            timer->expires_at(earliest);
            timer->async_wait([](const boost::system::error_code& ec) {
                if (!ec) {
                    SendPing();
                }
            });
        });
    }
}

// MARK: Quota update timer
// The hourly refresh (#1083): POST /client/hello with "refresh", for the quota, the NSFW
// setting and the dislike sync. An older backend without the POST gets /client/quota, as
// before. A failure changes nothing; the next try is in an hour.
void EDreamClient::UpdateQuota()
{
    // Signed out: DidSignIn starts the timer again.
    if (!IsLoggedIn())
    {
        g_Log->Info("Hello refresh: signed out, skipping");
        return;
    }
    const HelloResult hello = HelloDetailed(HelloReason::Refresh);
    // Signed out while it waited: DidSignIn starts the timer again.
    if (hello.reason == HelloFailureReason::SignedOut)
        return;
    if (hello.legacy)
        UpdateQuotaLegacy();
    else if (!hello.success)
        g_Log->Error("Hello refresh failed (HTTP %d): %s", hello.httpCode, hello.message.c_str());
    ScheduleNextQuotaUpdate();
}

// Parses quota and quotaExpiresAt, as Hello and /client/quota both send them.
void EDreamClient::ApplyQuotaReply(const boost::json::object& data, const char* who)
{
    Cache::CacheManager& cm = Cache::CacheManager::getInstance();
    remainingQuota = data.at("quota").as_int64();
    cm.setRemainingQuota(remainingQuota);

    const boost::json::value* expiresAt = data.if_contains("quotaExpiresAt");
    if (!expiresAt || !expiresAt->is_string())
    {
        g_Log->Info("%s: quota %lld", who, remainingQuota);
        return;
    }
    const std::string expiresAtStr(expiresAt->as_string());
    // ISO 8601, e.g. "2026-02-27T16:37:09.942Z"
    std::tm tm = {};
    std::istringstream ss(expiresAtStr);
    ss >> std::get_time(&tm, "%Y-%m-%dT%H:%M:%S");
    if (ss.fail())
    {
        g_Log->Warning("%s: quota %lld; failed to parse quotaExpiresAt: %s", who,
                       remainingQuota, expiresAtStr.c_str());
        return;
    }
#if defined(_WIN32) || defined(_WIN64)
    const auto tp = std::chrono::system_clock::from_time_t(_mkgmtime(&tm));
#else
    const auto tp = std::chrono::system_clock::from_time_t(timegm(&tm));
#endif
    quotaExpiresAt = tp;
    cm.setQuotaExpiresAt(tp);
    g_Log->Info("%s: quota %lld, expires at %s", who, remainingQuota,
                expiresAtStr.c_str());
}

// The hourly quota check before the POST Hello (#1083). Drop it once every backend the
// client points at has the POST.
void EDreamClient::UpdateQuotaLegacy()
{
    const uint64_t generation = AccountGeneration();
    const AuthenticatedResponse reply = PerformAuthenticated("UpdateQuota", ServerConfig::ServerConfigManager::getInstance().getEndpoint(ServerConfig::Endpoint::QUOTA));
    if (!reply)
    {
        g_Log->Error("UpdateQuota: Failed to get quota");
        return;
    }
    try
    {
        json::value response = json::parse(reply.download->Data());
        std::lock_guard account(fAccountMutex);
        if (AccountGeneration() != generation)
        {
            g_Log->Info("UpdateQuota: signed out while waiting for the reply; dropped");
            return;
        }
        ApplyQuotaReply(response.at("data").as_object(), "UpdateQuota");
    }
    catch (const boost::system::system_error& e)
    {
        g_Log->Error("UpdateQuota: Failed to parse quota response");
        JSONUtil::LogException(e, reply.download->Data());
    }
}

// Every hour; tests set INFINIDREAM_TEST_HELLO_REFRESH_SECONDS to see refreshes sooner.
static std::chrono::seconds HelloRefreshInterval()
{
    static const std::chrono::seconds interval = [] {
        if (const char* value = getenv("INFINIDREAM_TEST_HELLO_REFRESH_SECONDS"); value && *value)
            if (const int seconds = atoi(value); seconds > 0)
                return std::chrono::seconds(std::max(seconds, 5));
        return std::chrono::seconds(3600);
    }();
    return interval;
}

void EDreamClient::ScheduleNextQuotaUpdate()
{
    const auto interval = HelloRefreshInterval();
    g_Log->Info("Scheduling next Hello refresh in %lld seconds",
                static_cast<long long>(interval.count()));
    boost::asio::dispatch(*quota_strand, [timer = quota_timer, interval]() {
        timer->expires_after(interval);
        timer->async_wait([](const boost::system::error_code& ec) {
            if (!ec) {
                UpdateQuota();
            }
        });
    });
}

void EDreamClient::SendGoodbye()
{
    if (!s_SIOClient.opened())
    {
        g_Log->Info("WebSocket not connected, skipping goodbye message");
        return;
    }

    auto socket = s_SIOClient.socket("/remote-control");
    if (socket) {
        socket->emit("goodbye");
        g_Log->Info("Goodbye message sent");
    }
}

void EDreamClient::SendGoodbyeAndDisconnect()
{
    if (!s_SIOClient.opened())
    {
        // Still close: a socket the server just dropped (as logout does) is waiting to
        // reconnect, and close() is what cancels that.
        g_Log->Info("WebSocket not connected, skipping goodbye message");
        s_SIOClient.sync_close();
        return;
    }

    SendGoodbye();
    // emit() only queues the frame; wait for it to be written so the
    // shutdown watchdog's _exit() can't drop it.
    if (!s_SIOClient.wait_for_writes(std::chrono::milliseconds(300)))
        g_Log->Warning("Goodbye not written before timeout");
    // Close so no later ping or state_sync makes the player look present
    // again after the goodbye, and so the socket doesn't reconnect.
    s_SIOClient.sync_close();
}

static void BindWebSocketCallbacks()
{
    g_Log->Info("Binding web socket callbacks");
    auto socket = s_SIOClient.socket("/remote-control");
    if (socket) {
        g_Log->Info("WebSocket socket found, binding callbacks");
        BindRemoteControlEvents(socket);
        EDreamClient::fIsWebSocketConnected.exchange(true);
    } else {
        // Namespace socket not ready yet - retry after a short delay
        g_Log->Warning("WebSocket namespace not ready, scheduling retry...");
        std::thread([]() {
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
            auto socket = s_SIOClient.socket("/remote-control");
            if (socket) {
                g_Log->Info("WebSocket socket found on retry, binding callbacks");
                BindRemoteControlEvents(socket);
                EDreamClient::fIsWebSocketConnected.exchange(true);
            } else {
                g_Log->Error("WebSocket namespace still not available after retry");
            }
        }).detach();
    }
}

void EDreamClient::UnbindWebSocketCallbacks()
{
    fIsWebSocketConnected.exchange(false);
    auto socket = s_SIOClient.socket("/remote-control");
    if (socket) {
        socket->off("new_remote_control_event");
        socket->off("quota_update");
        for (const char* event : kServerErrorEvents)
            socket->off(event);
    }
}

bool EDreamClient::IsWebSocketConnected()
{
    return s_SIOClient.opened() && fIsWebSocketConnected;
}

static void OnWebSocketConnected()
{
    if (s_SocketBlockedBySignOut.load())
    {
        g_Log->Warning("WebSocket connected while signed out, closing it");
        s_SIOClient.close();  // Not sync_close(): this runs on the sio strand.
        return;
    }
    g_Log->Info("WebSocket connected successfully.");

    // Bind callbacks only after connection is established
    BindWebSocketCallbacks();

    // Reset the connection attempt count
    fWebSocketConnectionAttempts = 0;
}


static void OnWebSocketClosed(const sio::client::close_reason& _reason)
{
    g_Log->Info("WebSocket connection closed. Reason: %d", static_cast<int>(_reason));
    EDreamClient::UnbindWebSocketCallbacks();
}

static void OnWebSocketFail()
{
    g_Log->Error("WebSocket connection failed.");
    EDreamClient::UnbindWebSocketCallbacks();
    fWebSocketConnectionAttempts++;
}

static void OnWebSocketReconnecting()
{
    EDreamClient::UnbindWebSocketCallbacks();
    if (s_SocketBlockedBySignOut.load())
    {
        // close() stops retries at once, so the reconnect being scheduled never runs.
        g_Log->Warning("WebSocket tried to reconnect while signed out, stopped it");
        s_SIOClient.close();  // Not sync_close(): this runs on the sio strand.
        return;
    }
    g_Log->Info("WebSocket reconnecting...");
}

static void OnWebSocketReconnect(unsigned _num, unsigned _delay)
{
    g_Log->Info("WebSocket reconnected after %u attempts, delay was %u ms", _num, _delay);
    BindWebSocketCallbacks();
}

// Over plain http a real login must never leave the machine, even if a stray setting
// points an everyday install at an http server: stored credentials read as absent and
// only the env key is used.
//
// A test of session refresh (#901) needs a session all the same. Like the key, it comes
// from the environment (INFINIDREAM_TEST_SESSION), and what the server sends to replace it
// is kept here in memory: over plain http the stored session is neither read nor written.
static std::mutex s_testSessionMutex;
static std::string s_testSession;
static bool s_testSessionLoaded = false;

static std::string StoredSealedSession()
{
    if (ServerConfig::ServerConfigManager::getInstance().isPlaintext())
    {
        std::scoped_lock lock(s_testSessionMutex);
        if (!s_testSessionLoaded)
        {
            const char* envSession = getenv("INFINIDREAM_TEST_SESSION");
            s_testSession = envSession ? envSession : "";
            s_testSessionLoaded = true;
        }
        return s_testSession;
    }
    return g_Settings()->Get("settings.content.sealed_session", std::string(""));
}

// Every change of the session goes through here; "" signs out. The caller commits.
static void StoreSealedSession(const std::string& session)
{
    if (ServerConfig::ServerConfigManager::getInstance().isPlaintext())
    {
        std::scoped_lock lock(s_testSessionMutex);
        s_testSession = session;
        s_testSessionLoaded = true;
        return;
    }
    g_Settings()->Set("settings.content.sealed_session", session);
}

static std::string CurrentApiKey()
{
    if (ServerConfig::ServerConfigManager::getInstance().isPlaintext())
    {
        const char* envKey = getenv("INFINIDREAM_API_KEY");
        return envKey ? envKey : "";
    }
    return g_Settings()->Get("settings.content.api_key", std::string(""));
}

static std::atomic<bool> fWebSocketReauthInFlight(false);
static std::atomic<int64_t> fWebSocketLastReauthMs(0);

// The server validates the wos-session cookie on the socket handshake but, unlike the
// REST endpoints, never refreshes it, and the sio client's reconnect loop keeps resending
// the cookie captured at connect(). Once the access token has expired every reconnect is
// rejected, so refresh the sealed session and reconnect with the new cookie.
static void OnWebSocketConnectError(std::string const& nsp, std::string const& payload)
{
    if (payload.find("UNAUTHORIZED") == std::string::npos)
        return;
    // Api-Key auth has nothing to refresh.
    if (StoredSealedSession().empty())
        return;

    // At most one refresh per minute, so a server that rejects even a fresh cookie
    // doesn't turn the 5-25 s reconnect backoff into a refresh loop.
    const int64_t nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    if (nowMs - fWebSocketLastReauthMs.load() < 60000)
        return;
    if (fWebSocketReauthInFlight.exchange(true))
        return;
    fWebSocketLastReauthMs.store(nowMs);

    // Called on the sio network thread; the refresh is a blocking HTTP request.
    std::thread([]() {
        g_Log->Info("WebSocket session rejected, refreshing sealed session before reconnecting");
        EDreamClient::AuthRefreshResult result = EDreamClient::RefreshSealedSession();
        if (result == EDreamClient::AuthRefreshResult::Success) {
            EDreamClient::ConnectRemoteControlSocket();
        } else {
            g_Log->Warning("WebSocket session refresh failed (%d), will retry on a later rejection",
                           static_cast<int>(result));
        }
        fWebSocketReauthInFlight.store(false);
    }).detach();
}

// Both startup and DidSignIn() install these; DidSignIn() used to re-add all
// but the connect-error listener, so after an interactive sign-in an expired
// session was never refreshed on reconnect.
static void SetWebSocketListeners()
{
    s_SIOClient.set_open_listener(&OnWebSocketConnected);
    s_SIOClient.set_close_listener(&OnWebSocketClosed);
    s_SIOClient.set_fail_listener(&OnWebSocketFail);
    s_SIOClient.set_reconnecting_listener(&OnWebSocketReconnecting);
    s_SIOClient.set_reconnect_listener(&OnWebSocketReconnect);
    s_SIOClient.set_connect_error_listener(&OnWebSocketConnectError);
}

void EDreamClient::InitializeClient()
{
    if (g_Client()->IsMultipleInstancesMode()) {
        g_Log->Info("Disabling auth in multiple instance mode");
        // CPlayer::Start waits on HasCompletedInitialAuth(); no auth thread here.
        fInitialAuthComplete.store(true);
        return;
    }

    // Initialize io_context and timers on first use to avoid static initialization order issues
    EnsureIOContext();

    // Start in offline mode until initial auth completes; this prevents
    // remote/online UI from appearing before we know the auth result.
    g_Player().SetOfflineMode(true);

    SetWebSocketListeners();

    fInitialAuthComplete.store(false);

    boost::thread authThread(&EDreamClient::Authenticate);
    authThread.detach();
}

void EDreamClient::DeinitializeClient()
{
    // Signal auth retry loop to exit (if running)
    fAuthRetryAbort.store(true);
    // Multiple instances do not connect to websocket, just return
    if (g_Client()->IsMultipleInstancesMode()) {
        return;
    }
    // Mark websocket as disconnected immediately
    UnbindWebSocketCallbacks();
    // Stop the timers and io_context
    // On the strands, like every other timer use (#873). If stop() below beats
    // them, they run first thing after a restart, before any new arming: each
    // strand runs its work in order.
    if (ping_timer) {
        boost::asio::post(*ping_strand, [timer = ping_timer]() { timer->cancel(); });
    }
    if (quota_timer) {
        boost::asio::post(*quota_strand, [timer = quota_timer]() { timer->cancel(); });
    }
    if (io_context) {
        io_context->stop();
    }

    // Say goodbye and close the socket, as quitting does. Sign-out comes here: an open socket
    // would stay signed in as the old account, and the next sign-in would reuse it
    // (ConnectRemoteControlSocket skips connecting while one is open). Our own Socket.IO
    // client (sio/) can close and connect again; the upstream one this used to be crashed.
    SendGoodbyeAndDisconnect();
}

// Appends the appropriate auth header to a request.
// Prefers wos-session cookie (sealed session), falls back to Api-Key header.
// Returns the sealed session it sent, or "" when it sent an API key or nothing.
std::string EDreamClient::AppendAuthHeader(Network::spCFileDownloader& spDownload)
{
    std::string sealedSession = StoredSealedSession();
    if (!sealedSession.empty())
    {
        spDownload->AppendHeader("Cookie: wos-session=" + sealedSession);
        return sealedSession;
    }
    std::string apiKey = CurrentApiKey();
    if (!apiKey.empty())
    {
        spDownload->AppendHeader("Api-Key: " + apiKey);
    }
    return "";
}

EDreamClient::AuthenticatedResponse EDreamClient::PerformAuthenticated(
    const char* name, const std::string& url, const std::string* postBody)
{
    return PerformAuthenticated(name, url, postBody, AuthenticatedOptions());
}

// One request to an authenticated endpoint (#901): auth header, Perform, a session refresh
// and another try when the server rejects the session, and saving the session the server
// may rotate on a good answer (#656). Every authenticated endpoint goes through here, so
// none can leave a step out.
EDreamClient::AuthenticatedResponse EDreamClient::PerformAuthenticated(
    const char* name, const std::string& url, const std::string* postBody,
    const AuthenticatedOptions& options)
{
    AuthenticatedResponse reply;
    for (int attempt = 1; attempt <= options.attempts; ++attempt)
    {
        // Lets a shutdown through between attempts.
        if (g_NetworkManager->IsAborted())
        {
            g_Log->Info("%s: aborted due to shutdown", name);
            reply.failure = RequestFailure::Aborted;
            return reply;
        }

        reply.download = std::make_shared<Network::CFileDownloader>(name);
        Network::NetworkHeaders::addStandardHeaders(reply.download);
        reply.download->AppendHeader("Content-Type: application/json");
        reply.download->SetTimeouts(options.timeouts);
        const std::string sessionSent = AppendAuthHeader(reply.download);
        // curl keeps the pointer, not a copy: the caller's string outlives Perform.
        if (postBody)
            reply.download->SetPostFields(postBody->c_str());

        if (reply.download->Perform(url))
        {
            ParseAndSaveCookies(reply.download);
            reply.httpCode = reply.download->ResponseCode();
            reply.failure = RequestFailure::None;
            return reply;
        }

        reply.httpCode = reply.download->ResponseCode();
        if (options.missingEndpointFails && (reply.httpCode == 404 || reply.httpCode == 405))
        {
            g_Log->Info("%s: the server has no such endpoint (HTTP %ld)", name, reply.httpCode);
            reply.failure = RequestFailure::Failed;
            return reply;
        }
        const bool sessionRejected = options.any4xxIsAuth
            ? (reply.httpCode >= 400 && reply.httpCode < 500)
            : (reply.httpCode == 400 || reply.httpCode == 401);
        if (!sessionRejected)
        {
            g_Log->Error("%s: request failed. Server returned %ld: %s", name, reply.httpCode,
                         reply.download->Data().c_str());
            reply.failure = RequestFailure::Failed;
            // A server that didn't answer in time won't answer a moment later: trying
            // again now would only make the caller wait as long again (#894). The
            // caller's own later retry, if it has one, is soon enough.
            if (reply.download->TimedOut())
            {
                reply.timedOut = true;
                g_Log->Error("%s: timed out, not retrying now", name);
                return reply;
            }
            continue;
        }

        reply.failure = RequestFailure::SessionRejected;
        if (attempt == options.attempts)
            break;
        const AuthRefreshResult refreshed = RefreshSealedSession(sessionSent);
        if (refreshed == AuthRefreshResult::InvalidSession)
        {
            reply.failure = RequestFailure::RefreshRejected;
            return reply;
        }
        if (refreshed == AuthRefreshResult::TransientFailure)
        {
            reply.failure = RequestFailure::RefreshFailed;
            return reply;
        }
    }
    g_Log->Error("%s: failed after %d attempts", name, options.attempts);
    return reply;
}

// Marks the client as authenticated using a bare API key (no session exchange needed —
// the backend middleware accepts Api-Key header directly on all protected endpoints).
bool EDreamClient::SignInWithApiKey(const std::string& apiKey)
{
    // Don't let a test key replace a stored real one if a stray setting points here.
    if (!ServerConfig::ServerConfigManager::getInstance().isPlaintext())
    {
        g_Settings()->Set("settings.content.api_key", apiKey);
        g_Settings()->Storage()->Commit();
    }
    g_Log->Info("Signed in with API key");
    return true;
}

// Interactive magic-link login. Reads the user's email from
// settings.generator.nickname (settings.json), prompts for confirmation, sends
// a one-time code to that address, reads the code from stdin, and exchanges it
// for a sealed session (saved to settings). Requires a tty.
// Returns true only if a sealed session was successfully obtained.
// NOTE: ValidateCodeDetailed() calls RefreshSealedSession() internally, so
// callers must NOT call RefreshSealedSession() again after this returns true.
#ifdef LINUX_GNU
namespace {

static void PrintLinuxMagicLinkFailure(FILE* sink, const char* leadPrefix, const std::string& message,
                                       int retryAfterSeconds)
{
    std::fprintf(sink, "%s%s", leadPrefix, message.c_str());
    if (retryAfterSeconds >= 0)
        std::fprintf(sink, "%sTry again in %d seconds.", message.empty() ? "\n" : "\n\n",
                     retryAfterSeconds);
    std::fputs("\n", sink);
}

}  // namespace
#endif

bool EDreamClient::LoginWithMagicLinkCode()
{
#ifndef LINUX_GNU
    return false;  // Interactive terminal auth is Linux/headless only.
#else
    std::string email = g_Settings()->Get("settings.generator.nickname", std::string(""));

    if (!isatty(STDIN_FILENO))
    {
        if (email.empty())
            g_Log->Warning("No email in settings and no tty — "
                           "set settings.generator.nickname in ~/.config/infinidream/settings.json");
        else
            g_Log->Warning("No tty for magic link code entry — "
                           "run interactively once to establish a session");
        return false;
    }

    if (email.empty())
    {
        // First run: prompt the user for their email and save it to settings.
        fprintf(stderr,
            "\nWelcome to infinidream!\n"
            "Enter your invited email address to get started.\n"
            "It will be saved to ~/.config/infinidream/settings.json for future runs.\n"
            "Email: ");
        fflush(stderr);

        if (!std::getline(std::cin, email)) return false;

        email.erase(0, email.find_first_not_of(" \t\r\n"));
        auto trimEnd = email.find_last_not_of(" \t\r\n");
        if (trimEnd != std::string::npos) email.erase(trimEnd + 1);
        if (email.empty()) return false;

        g_Settings()->Set("settings.generator.nickname", email);
        g_Settings()->Storage()->Commit();
        fprintf(stderr, "(Email saved to settings.json)\n\n");
        g_Log->Info("Email saved to settings");
    }

    fprintf(stderr, "No sealed session token found. Would you like us to send a login code to %s? (y/N): ",
            email.c_str());
    fflush(stderr);

    std::string response;
    if (!std::getline(std::cin, response) || (response != "y" && response != "Y"))
        return false;

    auto sendResult = SendCode();
    if (!sendResult.success)
    {
        PrintLinuxMagicLinkFailure(stderr, "Failed to send login code: ", sendResult.message,
                                   sendResult.retryAfterSeconds);
        return false;
    }

    fprintf(stderr, "Check your email for the code then enter it here: ");
    fflush(stderr);

    std::string code;
    if (!std::getline(std::cin, code) || code.empty())
        return false;

    // Trim whitespace from code
    code.erase(0, code.find_first_not_of(" \t\r\n"));
    auto last = code.find_last_not_of(" \t\r\n");
    if (last != std::string::npos) code.erase(last + 1);

    auto result = ValidateCodeDetailed(code);
    if (!result.success)
    {
        PrintLinuxMagicLinkFailure(stderr, "Login failed: ", result.message, result.retryAfterSeconds);
        return false;
    }

    fprintf(stderr, "Login successful!\n");
    g_Log->Info("Magic link login successful, sealed session saved");
    return true;
#endif  // LINUX_GNU
}

// MARK : Auth (via refresh)
bool EDreamClient::Authenticate()
{
    PlatformUtils::SetThreadName("Authenticate");
    fAuthRetryAbort.store(false);
    fAuthRetryPending.store(false);
    g_Log->Info("Starting Authentication...");

    // Check if we have a sealed session
    std::string sealedSession = StoredSealedSession();

    if (sealedSession.empty())
    {
        g_Log->Warning("No sealed session found");

        // Try magic link login via email in settings (settings.generator.nickname).
        // On Linux, skip the console path if a GUI wizard is registered — the wizard
        // will handle authentication and the auth loop will retry automatically.
        // On Mac/Windows the GUI wizard is always registered but those platforms use
        // their own GUI auth flow; magic link is still attempted as a fallback.
        // ValidateCodeDetailed() calls RefreshSealedSession() internally — no
        // second refresh needed if this returns true.
#ifdef LINUX_GNU
        if (!ESHasFirstTimeSetupCallback() && LoginWithMagicLinkCode())
#else
        if (LoginWithMagicLinkCode())
#endif
        {
            fIsLoggedIn.exchange(true);
            fInitialAuthComplete.store(true);
            g_Player().SetOfflineMode(false);
            fAuthCV.notify_one();
            g_Log->Info("Sign in success via magic link");
            boost::thread webSocketThread(&EDreamClient::ConnectRemoteControlSocket);
            return true;
        }

        // Fallback: API key auth (Linux / headless environments).
        // Check the INFINIDREAM_API_KEY env var first so users can pass a key without
        // editing the settings file. If present it is persisted for future runs.
        const char* envKey = getenv("INFINIDREAM_API_KEY");
        if (envKey && *envKey)
        {
            g_Log->Info("Found INFINIDREAM_API_KEY env var, using it");
            if (SignInWithApiKey(std::string(envKey)))
            {
                fIsLoggedIn.exchange(true);
                fInitialAuthComplete.store(true);
                fAuthCV.notify_one();
                boost::thread webSocketThread(&EDreamClient::ConnectRemoteControlSocket);
                return true;
            }
        }
        else
        {
            std::string storedKey = CurrentApiKey();
            if (!storedKey.empty())
            {
                g_Log->Info("Found stored API key, using it");
                fIsLoggedIn.exchange(true);
                fInitialAuthComplete.store(true);
                fAuthCV.notify_one();
                boost::thread webSocketThread(&EDreamClient::ConnectRemoteControlSocket);
                return true;
            }
        }

        g_Log->Warning("No sealed session or API key found.");
        fIsLoggedIn.exchange(false);
        fInitialAuthComplete.store(true);
        fAuthCV.notify_one();
        if (!shownSettingsOnce) {
            shownSettingsOnce = true;
            ESShowFirstTimeSetup();
        }
        return false;
    }

    constexpr int kRetryDelayInitialSeconds = 60;
    constexpr int kRetryDelayMultiplier = 3;
    constexpr int kRetryDelayMaxSeconds = 24 * 3600; // 24 hours

    AuthRefreshResult result = RefreshSealedSession();

    if (result == AuthRefreshResult::Success)
    {
        fIsLoggedIn.exchange(true);
        fInitialAuthComplete.store(true);
        g_Player().SetOfflineMode(false);
        fAuthCV.notify_one();
        g_Log->Info("Sign in success: true");
        boost::thread webSocketThread(&EDreamClient::ConnectRemoteControlSocket);
        return true;
    }

    if (result == AuthRefreshResult::InvalidSession)
    {
        // The refresh endpoint rejected the session, but this doesn't necessarily mean the
        // session is dead for all API calls. The same 400 is returned for a genuinely expired
        // grant AND for edge cases like MFA re-enrolment or SSO policy changes, where the
        // session token may still be accepted by other endpoints.
        //
        // Rather than blindly wiping the session (original behaviour — wrong for the above
        // edge cases) or blindly proceeding as logged-in (wrong for a genuinely expired
        // session), we make a real authenticated request to the QUOTA endpoint. The server's
        // response tells us definitively whether the token still works:
        //   HTTP 200 → token is valid for API calls → proceed logged in, keep session
        //   HTTP 4xx → token is dead everywhere    → wipe session, force re-login
        {
            auto spValidate = std::make_shared<Network::CFileDownloader>("ValidateSession");
            Network::NetworkHeaders::addStandardHeaders(spValidate);
            spValidate->SetTimeouts(Network::kQuickTimeouts);
            AppendAuthHeader(spValidate);
            const bool reachable = spValidate->Perform(
                ServerConfig::ServerConfigManager::getInstance().getEndpoint(
                    ServerConfig::Endpoint::QUOTA));
            const long httpCode = static_cast<long>(spValidate->ResponseCode());
            // FIX (issue #656): persist any session rotation returned on this validation call.
            ParseAndSaveCookies(spValidate);

            if (reachable && httpCode == 200)
            {
                g_Log->Info("Auth refresh rejected but session is still valid (HTTP 200 on QUOTA) — proceeding as logged in.");
                fIsLoggedIn.exchange(true);
                fInitialAuthComplete.store(true);
                g_Player().SetOfflineMode(false);
                fAuthCV.notify_one();
                boost::thread webSocketThread(&EDreamClient::ConnectRemoteControlSocket);
                return true;
            }

            // 4xx (or network failure) — session is genuinely unusable.
            g_Log->Warning("Auth refresh failed and session validation returned HTTP %ld — session is invalid, wiping.", httpCode);
        }

        // Before giving up, try re-acquiring a session via magic link.
        if (LoginWithMagicLinkCode())
        {
            // ValidateCodeDetailed() already called RefreshSealedSession() — session is fresh.
            g_Log->Info("Stale session replaced via magic link — session is fresh and valid");
            fIsLoggedIn.exchange(true);
            fInitialAuthComplete.store(true);
            g_Player().SetOfflineMode(false);
            fAuthCV.notify_one();
            boost::thread webSocketThread(&EDreamClient::ConnectRemoteControlSocket);
            return true;
        }

        fIsLoggedIn.exchange(false);
        StoreSealedSession(std::string(""));
        g_Settings()->Storage()->Commit();
        // Signed out: the account's state goes with the session, as at sign-out (#1076).
        ForgetAccountAfterLostSession("rejected at launch");
        fInitialAuthComplete.store(true);
        fAuthCV.notify_one();
        return false;
    }

    // TransientFailure: keep sealed session, notify so startup does not block, then retry with backoff
    g_Log->Warning("Auth refresh failed (transient), will retry. Server indicator may show until server is back.");
    fIsLoggedIn.exchange(false);
    fAuthRetryPending.store(true);  // So UI does not show "open settings to log in"
    fInitialAuthComplete.store(true);
    fAuthCV.notify_one();

    int delaySeconds = kRetryDelayInitialSeconds;
    while (!fAuthRetryAbort.load())
    {
        g_Log->Info("Auth refresh retrying in %d seconds...", delaySeconds);
        for (int remaining = delaySeconds; remaining > 0 && !fAuthRetryAbort.load(); remaining--)
        {
            boost::this_thread::sleep(boost::posix_time::seconds(1));
        }
        if (fAuthRetryAbort.load())
        {
            g_Log->Info("Auth refresh retry aborted (shutdown)");
            fAuthRetryPending.store(false);
            return false;
        }

        result = RefreshSealedSession();
        if (result == AuthRefreshResult::Success)
        {
            g_Log->Info("Auth refresh succeeded after retry");
            fAuthRetryPending.store(false);
            fIsLoggedIn.exchange(true);
            DidSignIn();
            return true;
        }
        if (result == AuthRefreshResult::InvalidSession)
        {
            // Same validation approach as the initial auth attempt above.
            auto spValidate = std::make_shared<Network::CFileDownloader>("ValidateSession");
            Network::NetworkHeaders::addStandardHeaders(spValidate);
            spValidate->SetTimeouts(Network::kQuickTimeouts);
            AppendAuthHeader(spValidate);
            const bool reachable = spValidate->Perform(
                ServerConfig::ServerConfigManager::getInstance().getEndpoint(
                    ServerConfig::Endpoint::QUOTA));
            const long httpCode = static_cast<long>(spValidate->ResponseCode());
            // FIX (issue #656): persist any session rotation returned on this validation call.
            ParseAndSaveCookies(spValidate);

            if (reachable && httpCode == 200)
            {
                g_Log->Info("Auth refresh rejected on retry but session still valid (HTTP 200 on QUOTA) — proceeding as logged in.");
                fAuthRetryPending.store(false);
                fIsLoggedIn.exchange(true);
                DidSignIn();
                return true;
            }

            g_Log->Warning("Auth refresh failed on retry and session validation returned HTTP %ld — wiping session.", httpCode);
            fAuthRetryPending.store(false);

            // Try re-acquiring a session via magic link before giving up.
            if (LoginWithMagicLinkCode())
            {
                // ValidateCodeDetailed() already called RefreshSealedSession() — session is fresh.
                g_Log->Info("Stale session replaced via magic link during retry — session is fresh and valid");
                fIsLoggedIn.exchange(true);
                DidSignIn();
                return true;
            }

            StoreSealedSession(std::string(""));
            g_Settings()->Storage()->Commit();
            ForgetAccountAfterLostSession("rejected on retry");
            return false;
        }
        // TransientFailure again: increase delay (3x, cap 24h)
        delaySeconds = std::min(delaySeconds * kRetryDelayMultiplier, kRetryDelayMaxSeconds);
        g_Log->Warning("Auth refresh failed (transient), retrying in %d seconds", delaySeconds);
    }

    fAuthRetryPending.store(false);
    return false;
}

// MARK: - Sign-in/out status, used externally
void EDreamClient::DidSignIn()
{
    g_Log->Info("Did Sign-in");
    fAuthRetryAbort.store(true);  // Stop auth retry loop if it was waiting (e.g. user logged in manually)
    fAuthRetryPending.store(false);

    // If the app started offline (no internet), the networking infrastructure
    // was never initialized. Transition to online mode now.
    if (g_Client()->IsMultipleInstancesMode()) {
        g_Log->Info("Transitioning from offline/multiple-instances mode to online");
        g_Client()->ForceMultipleInstancesMode(false);
        g_NetworkManager->Startup();
        g_ContentDownloader().m_gDownloader.FindDreamsToDownload();
    }

    g_Player().SetOfflineMode(false);
    std::lock_guard<std::mutex> lock(fAuthMutex);
    fIsLoggedIn.exchange(true);

    // Restart the player if it was previously stopped (e.g., after sign-out)
    if (!g_Player().HasStarted())
    {
        g_Log->Info("Restarting player after sign-in");
        g_Player().Start();
    }

    g_Log->Info("Configuring websocket reconnect after sign-in");

    // Ensure io_context exists (may not if app started offline / in multiple-instances mode).
    EnsureIOContext();

    // Restart io_context deterministically before reconnecting.
    if (io_context->stopped()) {
        g_Log->Info("Restarting io_context after sign-in");
        io_context->restart();
    }

    // Start quota update timer for authenticated state.
    ScheduleNextQuotaUpdate();

    // Reset socket listeners and reconnect immediately (no fixed delay).
    s_SIOClient.clear_con_listeners();
    SetWebSocketListeners();

    if (s_SIOClient.opened())
        g_Log->Warning("Sign-in: reusing a websocket opened before sign-in");
    else
        g_Log->Info("Sign-in: opening a new websocket connection");
    EDreamClient::ConnectRemoteControlSocket();

    // Every sign-in loads the account: Hello (quota, NSFW setting, dislikes) and its
    // playlist (#1082). Not only after an offline start: after a sign-out and an in-place
    // sign-in, the player is running the signed-out cache playlist.
    g_Player().LoadAccountAfterSignIn();
}

void EDreamClient::SignOut()
{
    g_Log->Info("Sign out initiated");

    std::string currentSealedSession;
    {
        std::lock_guard<std::mutex> lock(fAuthMutex);
        // Retrieve the current sealed session from settings
        currentSealedSession = StoredSealedSession();

        if (currentSealedSession.empty())
        {
            // Already signed out without forgetting the account (an old session wiped),
            // or signed in with an API key: forget it anyway (#1076).
            g_Log->Error("No current sealed session found in settings; forgetting the account");
        }
    }  // Release lock before network operations
    if (currentSealedSession.empty())
    {
        ForgetAccountAfterLostSession("sign-out without a session");
        return;
    }

    // From here on, replies to requests sent for this account are dropped (#1076). A Hello
    // answered during the logout below would otherwise apply it after ForgetAccount().
    {
        std::lock_guard account(fAccountMutex);
        ++fAccountGeneration;
    }

    // Say goodbye and close the socket before logging out: logout makes the server drop
    // it, after which the goodbye can't be sent and the client would reconnect.
    s_SocketBlockedBySignOut.store(true);
    SendGoodbyeAndDisconnect();
    if (s_SIOClient.opened())
        g_Log->Warning("Sign out: websocket still open after closing it");
    else
        g_Log->Info("Sign out: websocket closed, reconnects blocked until sign-in");

    Network::spCFileDownloader spDownload = std::make_shared<Network::CFileDownloader>("Sign out Sealed Session");
    spDownload->SetTimeouts(Network::kQuickTimeouts);
    Network::NetworkHeaders::addStandardHeaders(spDownload);
    spDownload->AppendHeader("Content-Type: application/json");

    AppendAuthHeader(spDownload);

    if (spDownload->Perform(ServerConfig::ServerConfigManager::getInstance().getEndpoint(ServerConfig::Endpoint::LOGOUT)))
    {
        if (spDownload->ResponseCode() == 200)
        {
            g_Log->Info("Logged out successful");
        }
        else
        {
            g_Log->Error("Failed to sign out. Server returned %i: %s",
                         spDownload->ResponseCode(), spDownload->Data().c_str());
        }
    }
    else
    {
        g_Log->Error("Network error while signing out");
    }

    {
        std::lock_guard<std::mutex> lock(fAuthMutex);
        fIsLoggedIn.exchange(false);
        StoreSealedSession(std::string(""));
        g_Settings()->Set("settings.content.refresh_token", std::string(""));
        g_Settings()->Storage()->Commit();
    }  // Release lock before external calls

    // Shutdown websocket
    DeinitializeClient();

    // Playing now: it plays the cache after. Paused (the Mac preferences sheet): it stays paused.
    const bool wasPlaying = !g_Player().Stopped();
    // Sign-out can come from the startup thread (Hello found the session dead), where
    // Stop() can't join that thread and throws: forgetting the account must happen anyway.
    try
    {
        g_Player().Stop();
    }
    catch (const std::exception& e)
    {
        g_Log->Error("Sign out: stopping the player failed: %s", e.what());
    }

    // After Stop(), which saves the resume point.
    ForgetAccount();
    g_Player().PlayCacheAfterSignOut(wasPlaying);
    TestSignInAfterSignOut();
}

// Test-only, until tests can drive the wizard (#1090): signs in again 5 s after the first
// sign-out with the session INFINIDREAM_TEST_SIGN_IN_AFTER_SIGN_OUT names, as the wizard's
// code step does (the session stored, then DidSignIn()), so a test can switch accounts in
// place. Honored only in a test run over plain http, like the sign_out command.
void EDreamClient::TestSignInAfterSignOut()
{
    const char* session = getenv("INFINIDREAM_TEST_SIGN_IN_AFTER_SIGN_OUT");
    if (!session || !*session || PlatformUtils::GetDataDirOverride().empty() ||
        !ServerConfig::ServerConfigManager::getInstance().isPlaintext())
        return;
    static std::atomic<bool> used(false);
    if (used.exchange(true))
        return;
    g_Log->Info("Test run: signing in again in 5 s (INFINIDREAM_TEST_SIGN_IN_AFTER_SIGN_OUT)");
    boost::thread([next = std::string(session)]() {
        boost::this_thread::sleep(boost::posix_time::seconds(5));
        if (g_NetworkManager->IsAborted())
            return;
        g_Log->Info("Test run: signing in with %s", next.c_str());
        StoreSealedSession(next);
        DidSignIn();
    }).detach();
}

void EDreamClient::ForgetAccount()
{
    g_Log->Info("Forgetting the account: dislikes, playlist, NSFW setting, resume point, quota");
    // Held throughout, so a reply being applied finishes first or is dropped, never mixed
    // in: the replies check the generation under the same lock.
    std::lock_guard account(fAccountMutex);
    ++fAccountGeneration;
    Cache::CacheManager& cm = Cache::CacheManager::getInstance();
    cm.clearEvictedUUIDs();
    g_Settings()->Set(kDislikesUpdatedAtKey, std::string(""));
    g_Settings()->Set("settings.content.current_playlist_uuid", std::string(""));
    g_Settings()->Set("settings.content.current_playlist", int32_t{0});
    g_Settings()->Set(kNsfwAllowedKey, false);
    g_Settings()->Set("settings.content.last_played_uuid", std::string(""));
    g_Settings()->Set("settings.content.last_played_frame", uint64_t{0});
    g_Settings()->Set("settings.content.last_played_fps", 0.0);
    // SignOut() clears the session and refresh token; these are legacy or for tests. A test
    // run over plain http never reads or writes stored credentials (see StoredSealedSession),
    // and checks they're left alone.
    if (!ServerConfig::ServerConfigManager::getInstance().isPlaintext())
    {
        g_Settings()->Set("settings.content.api_key", std::string(""));
        g_Settings()->Set("settings.content.connect_sid", std::string(""));
    }
    g_Settings()->Storage()->Commit();

    remainingQuota = 0;
    cm.setRemainingQuota(0);
    quotaExpiresAt = std::chrono::system_clock::now();
    cm.setQuotaExpiresAt(quotaExpiresAt);
}

void EDreamClient::ForgetAccountAfterLostSession(const char* why)
{
    g_Log->Info("Session lost (%s): forgetting the account", why);
    ForgetAccount();
    // Playing already (the auth retry, or Hello at sign-in): what it plays now goes by the
    // cleared NSFW setting and dislikes. At launch startup builds the playlist after this.
    if (g_Player().HasStarted())
        g_Player().ReloadPlaylistInBackground("signed out");
}

bool EDreamClient::IsLoggedIn()
{
    // TODO WIN
    //#ifdef MAC
    std::lock_guard<std::mutex> lock(fAuthMutex);
    //#endif
    return fIsLoggedIn.load();
}

bool EDreamClient::IsAuthRetryPending()
{
    return fAuthRetryPending.load();
}

bool EDreamClient::HasCompletedInitialAuth()
{
    return fInitialAuthComplete.load();
}

// Both the settings and the test environment (see StoredSealedSession and CurrentApiKey), so
// it doesn't depend on the server config being set up yet.
bool EDreamClient::HasSavedSignIn()
{
    for (const char* name : {"INFINIDREAM_TEST_SESSION", "INFINIDREAM_API_KEY"})
        if (const char* value = getenv(name); value && *value)
            return true;
    return !g_Settings()->Get("settings.content.sealed_session", std::string("")).empty() ||
           !g_Settings()->Get("settings.content.api_key", std::string("")).empty();
}

// MARK: - Auth v2
// Callback function to write response data
static size_t WriteCallback(void *contents, size_t size, size_t nmemb, void *userp)
{
    ((std::string*)userp)->append((char*)contents, size * nmemb);
    return size * nmemb;
}

namespace {

// Shown in the sign-in window when the server doesn't answer in time.
static const char* const kServerSilentMessage =
    "The server didn't answer. Check your connection and try again.";

static int SignInProgressCallback(void*, curl_off_t, curl_off_t, curl_off_t, curl_off_t)
{
    // Non-zero stops the request, so quitting doesn't wait for it.
    return (g_NetworkManager && g_NetworkManager->IsAborted()) ? 1 : 0;
}

// The two sign-in requests use curl directly. They get the same limits as every other
// small API call (#894): without them a silent server held the sign-in window for five
// minutes or for ever.
static void ApplySignInLimits(CURL* curl)
{
    Network::ApplyTimeouts(curl, Network::kQuickTimeouts);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, SignInProgressCallback);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
}

struct MagicLinkHeaderCtx {
    int retryAfterSeconds = -1;
};

static std::string ToLowerAscii(std::string s)
{
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

static size_t MagicLinkHeaderCallback(char* ptr, size_t size, size_t nmemb, void* userdata)
{
    const size_t nbytes = size * nmemb;
    auto* ctx = static_cast<MagicLinkHeaderCtx*>(userdata);
    std::string line(ptr, nbytes);
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n'))
        line.pop_back();
    const std::string::size_type colon = line.find(':');
    if (colon == std::string::npos)
        return nbytes;
    std::string key = line.substr(0, colon);
    while (!key.empty() && (key.back() == ' ' || key.back() == '\t'))
        key.pop_back();
    if (ToLowerAscii(std::move(key)) != "retry-after")
        return nbytes;
    std::string val = line.substr(colon + 1);
    const auto start = val.find_first_not_of(" \t");
    if (start == std::string::npos)
        return nbytes;
    val.erase(0, start);
    const auto last = val.find_last_not_of(" \t\r\n");
    if (last != std::string::npos)
        val.erase(last + 1);
    try {
        const int sec = std::stoi(val);
        if (sec >= 0)
            ctx->retryAfterSeconds = sec;
    } catch (...) {
    }
    return nbytes;
}

static void ParseMagicLinkErrorBody(const std::string& readBuffer,
                                    std::string& inOutMessage,
                                    std::string& outErrorCode,
                                    int& outRetryAfterSeconds)
{
    outErrorCode.clear();
    outRetryAfterSeconds = -1;
    try {
        const boost::json::value response = boost::json::parse(readBuffer);
        if (!response.is_object())
            return;
        const boost::json::object& o = response.as_object();
        if (o.contains("message")) {
            const boost::json::value& msg = o.at("message");
            if (msg.is_string())
                inOutMessage = std::string(msg.as_string());
        }
        if (o.contains("errorCode")) {
            const boost::json::value& ec = o.at("errorCode");
            if (ec.is_string())
                outErrorCode = std::string(ec.as_string());
        }
        if (o.contains("retryAfterSeconds")) {
            const boost::json::value& r = o.at("retryAfterSeconds");
            if (r.is_int64())
                outRetryAfterSeconds = static_cast<int>(r.as_int64());
            else if (r.is_uint64())
                outRetryAfterSeconds = static_cast<int>(r.as_uint64());
            else if (r.is_double())
                outRetryAfterSeconds = static_cast<int>(r.as_double());
        }
    } catch (...) {
    }
}

static int MergeMagicLinkRetryAfter(int fromJson, int fromHeader)
{
    if (fromJson >= 0)
        return fromJson;
    if (fromHeader >= 0)
        return fromHeader;
    return -1;
}

}  // namespace

EDreamClient::SendCodeResult EDreamClient::SendCode() {
    std::string email = g_Settings()->Get("settings.generator.nickname", std::string(""));
    
    if (email.empty())
    {
        g_Log->Error("Email address not found in settings");
        return SendCodeResult{false, 0, "Email address not provided"};
    }
        
    CURLcode res;
    std::string readBuffer;
        
    auto curlDeleter = [](CURL* c){ if(c) curl_easy_cleanup(c); };
    std::unique_ptr<CURL, decltype(curlDeleter)> curl(curl_easy_init(), curlDeleter);
    
    if (curl) {
        std::string url = ServerConfig::ServerConfigManager::getInstance().getEndpoint(ServerConfig::Endpoint::LOGIN_MAGIC);
        
        // Prepare JSON payload
        boost::json::object payload;
        payload["email"] = email;
        std::string jsonBody = boost::json::serialize(payload);
        
        MagicLinkHeaderCtx hdrCtx;
        char errorBuffer[CURL_ERROR_SIZE] = {0};
        // The system proxy, as every other request gets it (#974).
        if (g_NetworkManager)
            g_NetworkManager->Prepare(curl.get());
        curl_easy_setopt(curl.get(), CURLOPT_URL, url.c_str());
        curl_easy_setopt(curl.get(), CURLOPT_POSTFIELDS, jsonBody.c_str());
        curl_easy_setopt(curl.get(), CURLOPT_WRITEFUNCTION, WriteCallback);
        curl_easy_setopt(curl.get(), CURLOPT_WRITEDATA, &readBuffer);
        curl_easy_setopt(curl.get(), CURLOPT_HEADERFUNCTION, MagicLinkHeaderCallback);
        curl_easy_setopt(curl.get(), CURLOPT_HEADERDATA, &hdrCtx);
        curl_easy_setopt(curl.get(), CURLOPT_ERRORBUFFER, errorBuffer);
        ApplySignInLimits(curl.get());
#ifdef _WIN32
        // Schannel hard-fails the TLS handshake when certificate revocation
        // servers are unreachable (common behind AV TLS interception or
        // filtered networks). Soft-fail like browsers do; genuinely revoked
        // certs are still rejected. No-op on non-Schannel curl backends.
        curl_easy_setopt(curl.get(), CURLOPT_SSL_OPTIONS, CURLSSLOPT_REVOKE_BEST_EFFORT);
#endif

        // Set headers
        struct curl_slist *headers = NULL;
        headers = curl_slist_append(headers, "Content-Type: application/json");
        curl_easy_setopt(curl.get(), CURLOPT_HTTPHEADER, headers);

        res = curl_easy_perform(curl.get());
        curl_slist_free_all(headers);

        if(res != CURLE_OK) {
            const char* detail = errorBuffer[0] ? errorBuffer : curl_easy_strerror(res);
            g_Log->Error("Failed to send verification code. Curl error: %s", detail);
            if (res == CURLE_OPERATION_TIMEDOUT)
                return SendCodeResult{false, 0, kServerSilentMessage};
            return SendCodeResult{false, 0, std::string("Error: ") + detail};
        }
        
        long http_code = 0;
        curl_easy_getinfo(curl.get(), CURLINFO_RESPONSE_CODE, &http_code);
        
        if (http_code == 200) {
            g_Log->Info("Verification code sent successfully");
            return SendCodeResult{true, static_cast<int>(http_code), "Verification code sent successfully"};
        } else {
            g_Log->Error("Failed to send verification code. Server returned %ld: %s", http_code, readBuffer.c_str());
            
            std::string errorMessage = readBuffer.empty() ? std::string("Failed to send verification code.") : readBuffer;
            std::string errorCode;
            int retryFromJson = -1;
            ParseMagicLinkErrorBody(readBuffer, errorMessage, errorCode, retryFromJson);
            const int mergedRetry = MergeMagicLinkRetryAfter(retryFromJson, hdrCtx.retryAfterSeconds);
            
            return SendCodeResult{false, static_cast<int>(http_code), std::move(errorMessage),
                                  std::move(errorCode), mergedRetry};
        }
    }

    return SendCodeResult{false, 0, "Cannot access Network"};
}

std::pair<bool, std::string> EDreamClient::SendVerificationCodeOutcome()
{
    SendCodeResult r = SendCode();
    return {r.success, std::move(r.message)};
}

bool EDreamClient::ValidateCode(const std::string& code)
{
    return ValidateCodeDetailed(code).success;
}

EDreamClient::ValidateCodeResult EDreamClient::ValidateCodeDetailed(const std::string& code)
{
    ValidateCodeResult result{false, ValidationFailureReason::TransientFailure, 0, "Unable to validate verification code"};
    std::string email = g_Settings()->Get("settings.generator.nickname", std::string(""));
    
    if (email.empty())
    {
        g_Log->Error("Email address not found in settings");
        result.reason = ValidationFailureReason::InvalidSession;
        result.message = "Email address not provided";
        return result;
    }

    CURLcode res;
    std::string readBuffer;

    auto curlDeleter = [](CURL* c){ if(c) curl_easy_cleanup(c); };
    std::unique_ptr<CURL, decltype(curlDeleter)> curl(curl_easy_init(), curlDeleter);

    if(curl) {
        std::string url = ServerConfig::ServerConfigManager::getInstance().getEndpoint(ServerConfig::Endpoint::LOGIN_MAGIC);

        // Prepare JSON payload
        boost::json::object payload;
        payload["email"] = email;
        payload["code"] = code;
        std::string jsonBody = boost::json::serialize(payload);

        MagicLinkHeaderCtx hdrCtx;
        char errorBuffer[CURL_ERROR_SIZE] = {0};
        // The system proxy, as every other request gets it (#974).
        if (g_NetworkManager)
            g_NetworkManager->Prepare(curl.get());
        curl_easy_setopt(curl.get(), CURLOPT_URL, url.c_str());
        curl_easy_setopt(curl.get(), CURLOPT_POSTFIELDS, jsonBody.c_str());
        curl_easy_setopt(curl.get(), CURLOPT_WRITEFUNCTION, WriteCallback);
        curl_easy_setopt(curl.get(), CURLOPT_WRITEDATA, &readBuffer);
        curl_easy_setopt(curl.get(), CURLOPT_HEADERFUNCTION, MagicLinkHeaderCallback);
        curl_easy_setopt(curl.get(), CURLOPT_HEADERDATA, &hdrCtx);
        curl_easy_setopt(curl.get(), CURLOPT_ERRORBUFFER, errorBuffer);
        ApplySignInLimits(curl.get());
#ifdef _WIN32
        // Schannel hard-fails the TLS handshake when certificate revocation
        // servers are unreachable (common behind AV TLS interception or
        // filtered networks). Soft-fail like browsers do; genuinely revoked
        // certs are still rejected. No-op on non-Schannel curl backends.
        curl_easy_setopt(curl.get(), CURLOPT_SSL_OPTIONS, CURLSSLOPT_REVOKE_BEST_EFFORT);
#endif

        // Set headers
        struct curl_slist *headers = NULL;
        headers = curl_slist_append(headers, "Content-Type: application/json");
        curl_easy_setopt(curl.get(), CURLOPT_HTTPHEADER, headers);

        res = curl_easy_perform(curl.get());
        curl_slist_free_all(headers);

        if(res != CURLE_OK) {
            const char* detail = errorBuffer[0] ? errorBuffer : curl_easy_strerror(res);
            g_Log->Error("Failed to validate code. Curl error: %s", detail);
            result.reason = ValidationFailureReason::TransientFailure;
            result.message = res == CURLE_OPERATION_TIMEDOUT
                ? std::string(kServerSilentMessage)
                : std::string("Network error: ") + detail;
            return result;
        }

        long http_code = 0;
        curl_easy_getinfo(curl.get(), CURLINFO_RESPONSE_CODE, &http_code);
        result.httpCode = static_cast<int>(http_code);

        if (http_code == 200) {
            try {
                boost::json::value response = boost::json::parse(readBuffer);
                boost::json::object responseObj = response.as_object();
                
                if (!responseObj.contains("success") || !responseObj["success"].as_bool()) {
                    const char* errorMessage = responseObj.contains("message")
                        ? responseObj["message"].as_string().c_str()
                        : "Unknown error";
                    g_Log->Error("Validation failed: %s", errorMessage);
                    
                    // Backend sometimes replies with a non-descriptive "no".
                    // Normalize it so UI can present a helpful message.
                    std::string normalizedMsg = errorMessage ? std::string(errorMessage) : std::string();
                    std::string lower = normalizedMsg;
                    std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c){ return (char)std::tolower(c); });
                    if (lower == "no") {
                        normalizedMsg = "Invalid verification code. Please try again.";
                    }
                    result.reason = ValidationFailureReason::InvalidSession;
                    result.message = normalizedMsg;
                    return result;
                }
                
                if (!responseObj.contains("data") || !responseObj["data"].is_object()) {
                    g_Log->Error("Response doesn't contain data object");
                    result.reason = ValidationFailureReason::InvalidSession;
                    result.message = "Malformed validation response";
                    return result;
                }
                
                boost::json::object dataObj = responseObj["data"].as_object();
                
                if (dataObj.contains("sealedSession") && dataObj["sealedSession"].is_string()) {
                    std::string sealedSession = dataObj["sealedSession"].as_string().c_str();
                    StoreSealedSession(sealedSession);
                    g_Settings()->Storage()->Commit();
                    
                    g_Log->Info("Sealed session saved successfully");
                } else {
                    g_Log->Error("sealedSession not found in the response data");
                    result.reason = ValidationFailureReason::InvalidSession;
                    result.message = "No session token returned by backend";
                    return result;
                }
                
                if (dataObj.contains("user") && dataObj["user"].is_object()) {
                    boost::json::object userObj = dataObj["user"].as_object();
                    g_Log->Info("User object received: %s", boost::json::serialize(userObj).c_str());
                } else {
                    g_Log->Warning("User object not found in the response data");
                }
                
                AuthRefreshResult refreshResult = RefreshSealedSession();
                if (refreshResult == AuthRefreshResult::Success) {
                    return ValidateCodeResult{true, ValidationFailureReason::None, static_cast<int>(http_code), "Validation successful"};
                }
                if (refreshResult == AuthRefreshResult::InvalidSession) {
                    g_Log->Warning("Validation succeeded but session refresh returned invalid session");
                    result.reason = ValidationFailureReason::InvalidSession;
                    result.message = "Session token was rejected by backend";
                    return result;
                }
                g_Log->Warning("Validation succeeded but session refresh failed transiently");
                result.reason = ValidationFailureReason::TransientFailure;
                result.message = "Backend is temporarily unavailable. Please retry.";
                return result;
            } catch (const boost::system::system_error& e) {
                g_Log->Error("JSON parsing error: %s", e.what());
                result.reason = ValidationFailureReason::TransientFailure;
                result.message = "Unable to parse validation response";
                return result;
            }
        } else {
            g_Log->Error("Failed to validate code. Server returned %ld: %s", http_code, readBuffer.c_str());
            std::string errorMessage = readBuffer.empty() ? std::string("Validation failed") : readBuffer;
            std::string errorCode;
            int retryFromJson = -1;
            ParseMagicLinkErrorBody(readBuffer, errorMessage, errorCode, retryFromJson);

            // Normalize non-descriptive backend "no" message.
            {
                std::string lower = errorMessage;
                std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c){ return (char)std::tolower(c); });
                if (lower == "no") {
                    errorMessage = "Invalid verification code. Please try again.";
                }
            }

            const int mergedRetry = MergeMagicLinkRetryAfter(retryFromJson, hdrCtx.retryAfterSeconds);
            const bool rateLimited =
                (http_code == 429) ||
                (errorCode == "RATE_LIMITED");

            if (rateLimited) {
                result.reason = ValidationFailureReason::TransientFailure;
            } else if (http_code >= 400 && http_code < 500) {
                result.reason = ValidationFailureReason::InvalidSession;
            } else {
                result.reason = ValidationFailureReason::TransientFailure;
            }
            result.message = std::move(errorMessage);
            result.errorCode = std::move(errorCode);
            result.retryAfterSeconds = mergedRetry;
            return result;
        }
    }

    g_Log->Error("Failed to initialize curl");
    result.reason = ValidationFailureReason::TransientFailure;
    result.message = "Unable to initialize network stack";
    return result;
}

// rejectedSession: the session a request was just refused with, when the caller has one.
EDreamClient::AuthRefreshResult EDreamClient::RefreshSealedSession(const std::string& rejectedSession)
{
    // One refresh at a time (#901). A refresh token works once, and requests run on several
    // threads: when the session expires they are all refused together, and without this
    // each would refresh with the same stored session, and all but the first be rejected.
    static std::mutex refreshMutex;
    std::scoped_lock lock(refreshMutex);

    // Retrieve the current sealed session from settings
    std::string currentSealedSession = StoredSealedSession();

    // Another thread refreshed while this one waited for the lock: the caller retries
    // with the session that is stored now.
    if (!rejectedSession.empty() && !currentSealedSession.empty() &&
        currentSealedSession != rejectedSession)
    {
        g_Log->Info("Sealed session was already refreshed by another request");
        return AuthRefreshResult::Success;
    }
    
    if (currentSealedSession.empty())
    {
        g_Log->Error("No current sealed session found in settings");
        return AuthRefreshResult::InvalidSession;
    }

    Network::spCFileDownloader spDownload = std::make_shared<Network::CFileDownloader>("Refresh Sealed Session");
    spDownload->SetTimeouts(Network::kQuickTimeouts);
    Network::NetworkHeaders::addStandardHeaders(spDownload);
    spDownload->AppendHeader("Content-Type: application/json");
    
    // Set the cookie with the current sealed session
    std::string cookieHeader = "Cookie: wos-session=" + currentSealedSession;
    spDownload->AppendHeader(cookieHeader);

    // Prepare an empty POST body
    const char* emptyBody = "{}";
    spDownload->SetPostFields(emptyBody);

    if (spDownload->Perform(ServerConfig::ServerConfigManager::getInstance().getEndpoint(ServerConfig::Endpoint::LOGIN_REFRESH)))
    {
        // Perform() returns true only for HTTP 200 (no other codes allowed in CCurlTransfer)
        int responseCode = static_cast<int>(spDownload->ResponseCode());
        if (responseCode == 200)
        {
            try
            {
                boost::json::value response = boost::json::parse(spDownload->Data());
                boost::json::object responseObj = response.as_object();

                // Check if the response was successful
                if (!responseObj.contains("success") || !responseObj["success"].as_bool())
                {
                    g_Log->Error("Sealed session refresh failed (HTTP %i): %s", responseCode,
                                 responseObj.contains("message") ? responseObj["message"].as_string().c_str() : "Unknown error");
                    return AuthRefreshResult::InvalidSession;
                }

                // Check for the data object
                if (!responseObj.contains("data") || !responseObj["data"].is_object())
                {
                    g_Log->Error("Response doesn't contain data object (HTTP %i)", responseCode);
                    return AuthRefreshResult::InvalidSession;
                }

                boost::json::object dataObj = responseObj["data"].as_object();

                // Retrieve and save the new sealedSession
                if (dataObj.contains("sealedSession") && dataObj["sealedSession"].is_string())
                {
                    std::string newSealedSession = dataObj["sealedSession"].as_string().c_str();
                    StoreSealedSession(newSealedSession);
                    g_Settings()->Storage()->Commit();  // Save the settings

                    g_Log->Info("New sealed session saved successfully");
                    return AuthRefreshResult::Success;
                }
                else
                {
                    g_Log->Error("New sealedSession not found in the response data (HTTP %i)", responseCode);
                    return AuthRefreshResult::InvalidSession;
                }
            }
            catch (const boost::system::system_error& e)
            {
                g_Log->Warning("JSON parsing error while refreshing sealed session (HTTP %i, transient), will retry: %s", responseCode, e.what());
                return AuthRefreshResult::TransientFailure;
            }
        }
        // Fallback if transfer ever allows non-200 (e.g. via Allow())
        g_Log->Warning("Auth refresh failed with HTTP %i (transient), will retry: %s",
                       responseCode, spDownload->Data().c_str());
        return AuthRefreshResult::TransientFailure;
    }
    else
    {
        int responseCode = static_cast<int>(spDownload->ResponseCode());
        if (responseCode == 0)
        {
            g_Log->Warning("Network error while refreshing sealed session (no response, transient), will retry");
            return AuthRefreshResult::TransientFailure;
        }
        if (responseCode >= 400 && responseCode < 500)
        {
            g_Log->Warning("Auth refresh rejected by server (HTTP %i): session invalid or expired: %s",
                           responseCode, spDownload->Data().c_str());
            return AuthRefreshResult::InvalidSession;
        }
        g_Log->Warning("Auth refresh failed with HTTP %i (transient), will retry: %s",
                       responseCode, spDownload->Data().c_str());
        return AuthRefreshResult::TransientFailure;
    }
}

void EDreamClient::ParseAndSaveCookies(const Network::spCFileDownloader& spDownload) {
    std::vector<std::string> setCookieHeaders = spDownload->GetResponseHeaders("set-cookie");
    bool changed = false;

    for (const auto& setCookieHeader : setCookieHeaders) {
        size_t pos = setCookieHeader.find('=');
        if (pos != std::string::npos) {
            std::string name = setCookieHeader.substr(0, pos);
            std::string value = setCookieHeader.substr(pos + 1);
            
            // Remove any additional attributes after the value
            pos = value.find(';');
            if (pos != std::string::npos) {
                value = value.substr(0, pos);
            }
            
            // Trim whitespace
            name.erase(0, name.find_first_not_of(" \t"));
            name.erase(name.find_last_not_of(" \t") + 1);
            value.erase(0, value.find_first_not_of(" \t"));
            value.erase(value.find_last_not_of(" \t") + 1);
            
            if (name == "wos-session") {
                // On a 401 the backend clears the cookie ("wos-session=;"). That is not a
                // new session: storing it would sign the user out (#901). Whoever decides
                // the session is dead wipes it explicitly.
                if (value.empty()) {
                    g_Log->Info("Ignored cleared wos-session cookie");
                    continue;
                }
                StoreSealedSession(value);
                g_Log->Info("Updated wos-session cookie");
                changed = true;
            } else if (name == "connect.sid") {
                g_Settings()->Set("settings.content.connect_sid", value);
                g_Log->Info("Updated connect.sid cookie");
                changed = true;
            } else {
                g_Log->Info("Other cookie : %s", name.c_str());
            }
        }
    }

    if (changed) {
        g_Settings()->Storage()->Commit();
    }
}


// MARK: - Hello call
// Post auth initial handshake with server
//
//
// Returns a JSON with a data structure containing
//      "quota": int,   // in bytes
//      "currentPlaylistId": int    // playlistID
// Replaces the local dislike list with the server's (#1076, #1083). False if the list
// couldn't be fetched, which leaves the local one as it was. One at a time: launch's Hello
// retry and the hourly refresh can overlap.
static bool SyncDislikes(const char* why)
{
    static std::mutex syncMutex;
    std::lock_guard lock(syncMutex);
    Cache::CacheManager& cm = Cache::CacheManager::getInstance();
    const uint64_t token = cm.beginEvictedSync();
    const auto dislikes = EDreamClient::FetchUserDislikes();
    if (!dislikes)
    {
        cm.endEvictedSync(token);
        g_Log->Error("Dislike sync (%s): couldn't fetch the server's list; local list unchanged", why);
        return false;
    }
    // Signed out meanwhile: the list cleared at sign-out voided the token (#1076).
    if (!cm.replaceEvictedUUIDs(*dislikes, token))
        return false;
    g_Log->Info("Dislike sync (%s): server has %zu dislikes, local list now %zu", why,
                dislikes->size(), cm.getEvictedUUIDsCount());
    return true;
}

// Saves the server's dislike time as of the last sync, unless the account it came from was
// signed out meanwhile: the next account mustn't skip its sync on the old account's time.
static void SaveDislikesUpdatedAt(const std::string& value, uint64_t generation)
{
    std::lock_guard account(EDreamClient::AccountMutex());
    if (EDreamClient::AccountGeneration() != generation)
        return;
    g_Settings()->Set(kDislikesUpdatedAtKey, value);
    g_Settings()->Storage()->Commit();
}

// Hello's dislike check. The POST sends dislikesUpdatedAt; the GET (an older backend) only
// dislikesCount, compared with the local list's length as before. generation is the
// account's when Hello was sent.
static void CheckDislikes(const json::object& data, bool legacy, uint64_t generation)
{
    const json::value* updatedAt = legacy ? nullptr : data.if_contains("dislikesUpdatedAt");
    if (updatedAt && (updatedAt->is_string() || updatedAt->is_null()))
    {
        const std::string server = updatedAt->is_null() ? std::string("none")
                                                         : std::string(updatedAt->as_string());
        const std::string saved = g_Settings()->Get(kDislikesUpdatedAtKey, std::string(""));
        if (server == saved)
        {
            g_Log->Info("Dislikes unchanged since the last sync (%s)", server.c_str());
            return;
        }
        g_Log->Info("Dislikes changed (server %s, last sync %s): fetching the list",
                    server.c_str(), saved.empty() ? "never" : saved.c_str());
        if (SyncDislikes("updated"))
            SaveDislikesUpdatedAt(server, generation);
        return;
    }

    const json::value* count = data.if_contains("dislikesCount");
    if (!count || !count->is_int64())
    {
        g_Log->Warning("Hello: no dislike time or count in the reply; dislikes not checked");
        return;
    }
    const size_t serverDislikes = static_cast<size_t>(count->as_int64());
    const size_t localEvictedCount = Cache::CacheManager::getInstance().getEvictedUUIDsCount();
    if (serverDislikes == localEvictedCount)
    {
        g_Log->Info("Server dislikes (%zu) match local evicted UUIDs count", serverDislikes);
        return;
    }
    g_Log->Info("Mismatch between server dislikes (%zu) and local evicted UUIDs (%zu)",
                serverDislikes, localEvictedCount);
    // A sync by count says nothing of the time: the next POST Hello syncs again.
    if (SyncDislikes("count"))
        SaveDislikesUpdatedAt("", generation);
}

// Records the account's NSFW setting (#1076). A reply without it (an older backend) leaves
// it as it was. True if it changed.
static bool RecordNsfwSetting(const json::object& data)
{
    const json::value* nsfw = data.if_contains("nsfw");
    if (!nsfw || !nsfw->is_bool())
        return false;
    const bool allowed = nsfw->as_bool();
    if (allowed == g_Settings()->Get(kNsfwAllowedKey, false))
        return false;
    g_Log->Info("NSFW setting changed: %s", allowed ? "allowed" : "not allowed");
    g_Settings()->Set(kNsfwAllowedKey, allowed);
    g_Settings()->Storage()->Commit();
    return true;
}

EDreamClient::HelloResult EDreamClient::HelloDetailed(HelloReason why) {
    HelloResult result{false, HelloFailureReason::TransientFailure, 0, "Handshake failed", ""};
    const bool refresh = why == HelloReason::Refresh;
    const std::string& url =
        ServerConfig::ServerConfigManager::getInstance().getEndpoint(ServerConfig::Endpoint::HELLO);

    // Hello treats every 4xx as a rejected session, not only 400 and 401, except a 404 or
    // 405 to the POST: an older backend that only has the GET.
    AuthenticatedOptions options;
    options.any4xxIsAuth = true;
    options.missingEndpointFails = true;
    const std::string body = refresh ? R"({"reason":"refresh"})" : R"({"reason":"start"})";
    // The account this Hello is for: a reply that comes after it signed out is dropped
    // (#1076), even a failure, which could otherwise sign out the next account.
    const uint64_t generation = AccountGeneration();
    auto signedOut = [&result]() {
        g_Log->Info("Hello: signed out while waiting for the reply; dropped");
        result.reason = HelloFailureReason::SignedOut;
        result.message = "Signed out during Hello";
        return result;
    };
    AuthenticatedResponse reply =
        PerformAuthenticated(refresh ? "Hello! (refresh)" : "Hello!", url, &body, options);
    if (!reply && (reply.httpCode == 404 || reply.httpCode == 405))
    {
        result.legacy = true;
        // The hourly refresh falls back to /client/quota (UpdateQuota), launch to the GET.
        if (refresh)
        {
            result.message = "No POST Hello on this server";
            return result;
        }
        g_Log->Info("Hello: no POST on this server, sending the GET");
        options.missingEndpointFails = false;
        reply = PerformAuthenticated("Hello! (GET)", url, nullptr, options);
    }
    if (AccountGeneration() != generation)
        return signedOut();
    if (!reply)
    {
        result.httpCode = static_cast<int>(reply.httpCode);
        switch (reply.failure)
        {
        case RequestFailure::Aborted:
            result.httpCode = 0;
            result.message = "Client is shutting down";
            break;
        case RequestFailure::SessionRejected:
            result.reason = HelloFailureReason::InvalidSession;
            result.message = "Session token rejected by backend";
            break;
        case RequestFailure::RefreshRejected:
            result.reason = HelloFailureReason::InvalidSession;
            result.message = "Session refresh rejected by backend";
            break;
        case RequestFailure::RefreshFailed:
            result.message = "Session refresh failed transiently";
            break;
        default:
            result.message = "Backend unavailable for hello handshake";
            break;
        }
        return result;
    }
    const Network::spCFileDownloader& spDownload = reply.download;
    
    try
    {
        json::value response = json::parse(spDownload->Data());
        const json::object& data = response.at("data").as_object();

        bool nsfwChanged = false;
        {
            // Under the lock ForgetAccount() holds, so sign-out can't come in between.
            std::lock_guard account(fAccountMutex);
            if (AccountGeneration() != generation)
                return signedOut();

            ApplyQuotaReply(data, refresh ? "Hello refresh" : "Hello");

            // Schedule the next quota update (this ensures quota timer is started even if
            // DidSignIn was called earlier). The refresh reschedules itself.
            if (!refresh)
                ScheduleNextQuotaUpdate();

            // Before the dislikes and the playlist, so what the account may see is current.
            nsfwChanged = RecordNsfwSetting(data);
        }

        CheckDislikes(data, result.legacy, generation);

        // A refresh keeps the playlist: a connected client hears of playlist changes over
        // the websocket. A new NSFW setting applies to it at once, though.
        if (refresh)
        {
            if (nsfwChanged)
                g_Player().ReloadPlaylistInBackground("NSFW setting changed");
            result.success = true;
            result.reason = HelloFailureReason::None;
            return result;
        }

        const json::value* currentPlaylistId = data.if_contains("currentPlaylistUUID");
        result.playlistUUID = currentPlaylistId && currentPlaylistId->is_string()
            ? std::string(currentPlaylistId->as_string())
            : std::string();
        if (result.playlistUUID.empty())
            g_Log->Info("Handshake with server successful, no playlist, remaining quota : %lld", remainingQuota);
        else
            g_Log->Info("Handshake with server successful, playlist id : %s, remaining quota : %lld",
                        result.playlistUUID.c_str(), remainingQuota);
        result.success = true;
        result.reason = HelloFailureReason::None;
        return result;
    }
    catch (const boost::system::system_error& e)
    {
        JSONUtil::LogException(e, spDownload->Data());
    }

    result.reason = HelloFailureReason::TransientFailure;
    result.message = "Malformed hello response";
    return result;
}

std::string EDreamClient::Hello() {
    return HelloDetailed().playlistUUID;
}



std::string EDreamClient::GetCurrentServerPlaylist() {
    std::string localPlaylistId = g_Settings()->Get("settings.content.current_playlist_uuid", std::string(""));
    auto invalidateSessionAndPromptRelogin = []() {
        g_Log->Warning("Invalidating local session and prompting user to sign in again");
        // Prefer the full sign-out path to keep client state consistent and
        // so the red Sign in indicator shows via IsLoggedIn() == false (#969).
        try {
            EDreamClient::SignOut();
        } catch (...) {
            // Defensive: if something throws, still clear local auth state.
            fIsLoggedIn.exchange(false);
            StoreSealedSession(std::string(""));
            g_Settings()->Set("settings.content.refresh_token", std::string(""));
            g_Settings()->Storage()->Commit();
            g_Player().SetOfflineMode(true);
            try {
                ForgetAccountAfterLostSession("sign-out failed");
            } catch (...) {
            }
        }
        ESShowPreferences();
    };
    // Handshake server and get quota and current playlist ID
    auto hello = HelloDetailed();

    if (!hello.success) {
        // Signed out meanwhile: the caller sees that and leaves the cache playing.
        if (hello.reason == HelloFailureReason::SignedOut)
            return localPlaylistId;
        if (hello.reason == HelloFailureReason::InvalidSession) {
            g_Log->Warning("Hello returned invalid session (HTTP %d): %s. Signing out and asking user to relogin.",
                           hello.httpCode, hello.message.c_str());
            invalidateSessionAndPromptRelogin();
            return localPlaylistId;
        }

        g_Log->Warning("Hello transient failure (HTTP %d): %s. Staying signed in and using local playlist.",
                       hello.httpCode, hello.message.c_str());
        static std::atomic<bool> sHelloRetryLoopRunning(false);
        bool expected = false;
        if (sHelloRetryLoopRunning.compare_exchange_strong(expected, true)) {
            boost::thread([invalidateSessionAndPromptRelogin, generation = AccountGeneration()]() {
                constexpr int kRetryDelayInitialSeconds = 60;
                constexpr int kRetryDelayMultiplier = 3;
                constexpr int kRetryDelayMaxSeconds = 24 * 3600;
                int delaySeconds = kRetryDelayInitialSeconds;

                // Until it succeeds, or this account signs out (another may sign in).
                while (EDreamClient::IsLoggedIn() && EDreamClient::AccountGeneration() == generation) {
                    g_Log->Info("Hello retry scheduled in %d seconds", delaySeconds);
                    boost::this_thread::sleep(boost::posix_time::seconds(delaySeconds));
                    if (EDreamClient::AccountGeneration() != generation)
                        break;
                    auto retry = EDreamClient::HelloDetailed();
                    if (retry.success) {
                        g_Log->Info("Hello retry succeeded");
                        break;
                    }
                    if (retry.reason == HelloFailureReason::SignedOut)
                        break;
                    if (retry.reason == HelloFailureReason::InvalidSession) {
                        g_Log->Warning("Hello retry reported invalid session, signing out");
                        invalidateSessionAndPromptRelogin();
                        break;
                    }
                    delaySeconds = std::min(delaySeconds * kRetryDelayMultiplier, kRetryDelayMaxSeconds);
                }
                sHelloRetryLoopRunning.store(false);
            }).detach();
        }
        return localPlaylistId;
    }
    auto playlistId = hello.playlistUUID;
    
    // Fetch playlist if we have one and save it to disk
    if (playlistId != "") {
        FetchPlaylist(playlistId);
    } else {
        FetchDefaultPlaylist();
    }
    
    return playlistId;
}

// MARK: - Telemetry functions
void EDreamClient::SendTelemetry(const std::string& eventType, const boost::json::object& eventData) {
    boost::json::object payload;
    payload["eventType"] = eventType;
    payload["eventData"] = eventData;
    payload["clientVersion"] = PlatformUtils::GetAppVersion();
    payload["clientPlatform"] = PlatformUtils::GetPlatformName();
    const std::string jsonBody = boost::json::serialize(payload);

    // Two attempts: enough to retry once after a session refresh, without holding the
    // caller (the decoder or the downloader) through three tries at a server that is down.
    AuthenticatedOptions options;
    options.attempts = 2;
    if (!PerformAuthenticated("Telemetry", ServerConfig::ServerConfigManager::getInstance().getEndpoint(ServerConfig::Endpoint::TELEMETRY), &jsonBody, options))
        g_Log->Error("Failed to send telemetry");
}

void EDreamClient::ReportMD5Failure(const std::string& uuid, const std::string& foundMd5, bool isStreaming) {
    boost::json::object eventData;
    eventData["uuid"] = uuid;
    eventData["foundMd5"] = foundMd5;
    eventData["isStreaming"] = isStreaming;
    
    SendTelemetry("md5-mismatch", eventData);
}

void EDreamClient::ReportVideoInvalidated(const std::string& uuid, const std::string& oldMd5, const std::string& newMd5) {
    boost::json::object eventData;
    eventData["uuid"] = uuid;
    eventData["oldMd5"] = oldMd5;
    eventData["newMd5"] = newMd5;

    SendTelemetry("video-invalidated", eventData);
}

// MARK: - Async funtions
std::future<bool> EDreamClient::FetchPlaylistAsync(const std::string& uuid) {
    return std::async(std::launch::async, [uuid]() {
        bool result = FetchPlaylist(uuid);
        if (!result) {
            g_Log->Error("Failed to fetch playlist. UUID: %s", uuid.c_str());
        }
        return result;
    });
}

std::future<bool> EDreamClient::FetchDefaultPlaylistAsync() {
    return std::async(std::launch::async, []() {
        bool result = FetchDefaultPlaylist();
        if (!result) {
            g_Log->Error("Failed to fetch default playlist.");
        }
        return result;
    });
}

std::future<bool> EDreamClient::FetchDreamMetadataAsync(const std::string& uuid) {
    return std::async(std::launch::async, [uuid]() {
        bool result = FetchDreamMetadata(uuid);
        if (!result) {
            g_Log->Error("Failed to fetch dream metadata. UUID: %s", uuid.c_str());
        }
        return result;
    });
}

std::future<std::string> EDreamClient::GetDreamDownloadLinkAsync(const std::string& uuid) {
    return std::async(std::launch::async, [uuid]() {
        std::string link = GetDreamDownloadLink(uuid);
        if (link.empty()) {
            g_Log->Error("Failed to get dream download link. UUID: %s", uuid.c_str());
        }
        return link;
    });
}

std::future<void> EDreamClient::SendPlayingDreamAsync(const std::string& uuid) {
    return std::async(std::launch::async, [uuid]() {
        SendPlayingDream(uuid);
        g_Log->Info("Sent playing dream information. UUID: %s", uuid.c_str());
    });
}

std::future<bool> EDreamClient::EnqueuePlaylistAsync(const std::string& uuid) {
    return std::async(std::launch::async, [uuid]() {
        // First, fetch the playlist asynchronously
        auto fetchFuture = FetchPlaylistAsync(uuid);
        
        g_Log->Info("Playlist fetched");
        // Wait for the fetch to complete
        bool fetchSuccess = fetchFuture.get();
        
        if (!fetchSuccess) {
            g_Log->Error("Failed to fetch playlist. UUID: %s", uuid.c_str());
            g_Player().NoteContentSettled();  // ends the wait the play_playlist command started
            return false;
        }

        // Parse on this network worker and hand the result to the player
        // thread. ParsePlaylist fills any missing dream metadata and
        // prefetches the first streaming URL; both operations may block on the
        // server and must not pause rendering during a playlist switch. Nor
        // must the parse itself: about 70 ms for 2,000 dreams (client#883).
        auto prepared = g_Player().m_playlistManager->preparePlaylist(uuid);
        if (!prepared) {
            g_Log->Error("Failed to prepare playlist. UUID: %s", uuid.c_str());
            g_Player().NoteContentSettled();
            return false;
        }

        // save the current playlist id, this will get reused at next startup
        g_Settings()->Set("settings.content.current_playlist_uuid", uuid);

        // Player and renderer state is owned by the frame-update thread.
        g_Player().EnqueuePlaylistChange(uuid, std::move(prepared));
        
        return true;
    });
}

// MARK: - Synchroneous functions
std::optional<std::vector<std::string>> EDreamClient::FetchUserDislikes() {
    const AuthenticatedResponse reply = PerformAuthenticated(
        "Fetch User Dislikes", ServerConfig::ServerConfigManager::getInstance().getEndpoint(ServerConfig::Endpoint::GETDISLIKES));
    if (!reply)
        return std::nullopt;

    try
    {
        std::vector<std::string> dislikes;
        json::value response = json::parse(reply.download->Data());
        json::value data = response.at("data");
        json::array dislikesArray = data.at("dislikes").as_array();

        for (const auto& dislike : dislikesArray) {
            dislikes.push_back(dislike.as_string().c_str());
        }
        return dislikes;
    }
    catch (const boost::system::system_error& e)
    {
        JSONUtil::LogException(e, reply.download->Data());
    }

    return std::nullopt;
}


bool EDreamClient::FetchPlaylist(std::string_view uuid) {
    // Check for abort at start to allow fast shutdown
    if (g_NetworkManager->IsAborted()) {
        g_Log->Info("FetchPlaylist() aborted due to shutdown");
        return false;
    }
    
    // Lets make it simpler
    if (uuid.empty()) {
        g_Log->Info("Rerouting to fetching default playlist");
        return FetchDefaultPlaylist();
    }
    // The id goes into the request's URL and the saved file's name (ClientIdentity::IsSafeId).
    if (!ClientIdentity::IsSafeId(uuid)) {
        g_Log->Warning("Not fetching playlist %.60s: its id isn't a UUID", std::string(uuid).c_str());
        return false;
    }
    
    auto jsonPath = Cache::PathManager::getInstance().jsonPlaylistPath();

    AuthenticatedOptions options;
    options.timeouts = Network::kLargeTimeouts;
    const AuthenticatedResponse reply = PerformAuthenticated(
        "Playlist", string_format("%s/%s", ServerConfig::ServerConfigManager::getInstance().getEndpoint(ServerConfig::Endpoint::GETPLAYLIST).c_str(), std::string(uuid).c_str()), nullptr, options);
    if (!reply)
        return false;
    const Network::spCFileDownloader& spDownload = reply.download;
    
    auto filename = jsonPath / ("playlist_" + std::string(uuid) + ".json");
    if (!spDownload->Save(filename.string()))
    {
        g_Log->Error("Unable to save %s\n", filename.string().c_str());
        return false;
    }
    
    return true;
}

bool EDreamClient::FetchDefaultPlaylist() {
    auto jsonPath = Cache::PathManager::getInstance().jsonPlaylistPath();

    AuthenticatedOptions options;
    options.timeouts = Network::kLargeTimeouts;
    const AuthenticatedResponse reply = PerformAuthenticated(
        "Default Playlist", ServerConfig::ServerConfigManager::getInstance().getEndpoint(ServerConfig::Endpoint::GETDEFAULTPLAYLIST), nullptr, options);
    if (!reply)
        return false;
    const Network::spCFileDownloader& spDownload = reply.download;
    
    auto filename = jsonPath / "playlist_0.json";
    if (!spDownload->Save(filename.string())) {
        g_Log->Error("Unable to save %s\n", filename.string().c_str());
        return false;
    }
    
    return true;
}

bool EDreamClient::FetchDreamMetadata(std::string uuid) {
    if (!ClientIdentity::IsSafeId(uuid)) {
        g_Log->Warning("Not fetching the record of dream %.60s: its id isn't a UUID", uuid.c_str());
        return false;
    }
    auto jsonPath = Cache::PathManager::getInstance().jsonDreamPath();

    AuthenticatedOptions options;
    options.timeouts = Network::kLargeTimeouts;
    const AuthenticatedResponse reply = PerformAuthenticated(
        "Metadata", ServerConfig::ServerConfigManager::getInstance().getEndpoint(ServerConfig::Endpoint::GETDREAM) + "?uuids=" + uuid, nullptr, options);
    if (!reply)
        return false;
    const Network::spCFileDownloader& spDownload = reply.download;
    
    auto filename = jsonPath / (uuid + ".json");
    if (!spDownload->Save(filename.string()))
    {
        g_Log->Error("Unable to save %s\n", filename.string().c_str());
        return false;
    }
    
    return true;
}

bool EDreamClient::FetchDreamsMetadata(const std::vector<std::string>& uuids) {
    if (uuids.empty()) {
        return false;
    }

    // The server caps a single metadata request (it rejects oversized bodies
    // with HTTP 413, see client issue #522). Page large requests into batches
    // so big playlists (e.g. a playlist-of-playlists) load their metadata
    // instead of failing wholesale. Must stay <= the backend's
    // CLIENT_DREAMS_MAX_UUIDS.
    constexpr size_t kMetadataBatchSize = 1000;

    if (uuids.size() <= kMetadataBatchSize) {
        return FetchDreamsMetadataBatch(uuids);
    }

    bool allSucceeded = true;
    for (size_t offset = 0; offset < uuids.size(); offset += kMetadataBatchSize) {
        // Check for abort between batches to allow fast shutdown.
        if (g_NetworkManager->IsAborted()) {
            g_Log->Info("FetchDreamsMetadata() aborted due to shutdown");
            return false;
        }

        const size_t end = std::min(offset + kMetadataBatchSize, uuids.size());
        const std::vector<std::string> batch(uuids.begin() + offset,
                                             uuids.begin() + end);
        if (!FetchDreamsMetadataBatch(batch)) {
            g_Log->Error("Failed to fetch metadata batch [%zu, %zu) of %zu dreams",
                         offset, end, uuids.size());
            // Keep going so we cache as much metadata as possible.
            allSucceeded = false;
        }
    }
    return allSucceeded;
}

bool EDreamClient::FetchDreamsMetadataBatch(const std::vector<std::string>& uuids) {
    if (uuids.empty()) {
        return false;
    }

    auto jsonPath = Cache::PathManager::getInstance().jsonDreamPath();

    boost::json::object requestBody;
    boost::json::array uuidArray;
    for (const auto& uuid : uuids) {
        uuidArray.emplace_back(boost::json::string(uuid));
    }
    requestBody["uuids"] = uuidArray;
    const std::string jsonBody = boost::json::serialize(requestBody);

    g_Log->Info("Fetching metadata for %zu dreams", uuids.size());
    AuthenticatedOptions options;
    options.timeouts = Network::kLargeTimeouts;
    const AuthenticatedResponse reply = PerformAuthenticated(
        "Metadata", ServerConfig::ServerConfigManager::getInstance().getEndpoint(ServerConfig::Endpoint::GETDREAM), &jsonBody, options);
    if (!reply)
        return false;
    const Network::spCFileDownloader& spDownload = reply.download;
        
    try {
        boost::json::value response = boost::json::parse(spDownload->Data());
        auto dreams = response.as_object()["data"].as_object()["dreams"].as_array();
        
        for (const auto& dream : dreams) {
            // Create individual dream response
            boost::json::object individual_response;
            individual_response["success"] = true;
            
            boost::json::object data;
            boost::json::array dreams_array;
            dreams_array.push_back(dream);
            data["dreams"] = dreams_array;
            individual_response["data"] = data;
            
            // Get UUID for filename
            const auto& dream_obj = dream.as_object();
            std::string uuid = dream_obj.at("uuid").as_string().c_str();
            if (!ClientIdentity::IsSafeId(uuid)) {
                g_Log->Warning("Not saving the record of dream %.60s: its id isn't a UUID", uuid.c_str());
                continue;
            }
            
            // Save to file
            auto filename = jsonPath / (uuid + ".json");
            if (SaveFileOrLog(filename.string(), boost::json::serialize(individual_response)))
                g_Log->Info("Saved metadata for dream: %s", uuid.c_str());
        }
    } catch (const boost::system::system_error& e) {
        JSONUtil::LogException(e, spDownload->Data());
        return false;
    }
    
    return true;
}

std::string EDreamClient::GetDreamDownloadLink(const std::string& uuid) {
    if (!ClientIdentity::IsSafeId(uuid)) {
        g_Log->Warning("Not asking for the link of dream %.60s: its id isn't a UUID", uuid.c_str());
        return "";
    }
    const AuthenticatedResponse reply = PerformAuthenticated(
        "Dream Link", ServerConfig::ServerConfigManager::getInstance().getEndpoint(ServerConfig::Endpoint::GETDREAM) + "/" + uuid + "/url");
    if (!reply)
        return "";

    try {
        boost::property_tree::ptree pt;
        std::istringstream is(reply.download->Data());
        boost::property_tree::read_json(is, pt);

        if (pt.get<bool>("success", false))
        {
            // The link goes to curl and names what the decoder opens, so it must be a web
            // link and nothing else: not a file name, a network share or another protocol
            // (#1008). Its text isn't logged: a real link is signed.
            std::string url = pt.get<std::string>("data.url", "");
            if (!url.empty() && !Network::IsWebUrl(url))
            {
                g_Log->Warning("Not using the link for dream %s: it isn't an https link (%zu bytes)",
                               uuid.c_str(), url.size());
                return "";
            }
            return url;
        }
        g_Log->Error("JSON response indicates failure");
    } catch (const boost::property_tree::json_parser_error& e) {
        g_Log->Error("Failed to parse JSON response: %s", e.what());
    }
    return "";
}


std::vector<PlaylistEntry> EDreamClient::ParsePlaylist(std::string_view uuid,
                                                       std::optional<bool> offline) {
    const bool offlineMode = offline.value_or(g_Player().IsOfflineMode());
    // Do not pass std::string_view to "%s" (expects null-terminated const char*).
    if (uuid.empty())
        g_Log->Info("Parse Playlist default playlist");
    else
        g_Log->Info("Parse Playlist %.*s", static_cast<int>(uuid.size()), uuid.data());
    // Grab the CacheManager
    Cache::CacheManager& cm = Cache::CacheManager::getInstance();

    // Note: Download queue is no longer used - downloads are pulled dynamically from PlaylistManager

    // Collect all UUIDs/keyframes from the json for individual dreams
    // We also check via our cache if we have metadata or need to download
    std::vector<PlaylistEntry> entries;
    std::vector<std::string> needsMetadataUuids;

    if (!uuid.empty() && !ClientIdentity::IsSafeId(uuid)) {
        g_Log->Warning("Not reading playlist %.60s: its id isn't a UUID", std::string(uuid).c_str());
        return entries;
    }

    // Open playlist and grab content. Default playlist is named playlist_0
    fs::path filePath = Cache::PathManager::getInstance().jsonPlaylistPath() / (uuid == "" ? "playlist_0.json" : "playlist_" + std::string(uuid) + ".json");

    std::ifstream file(filePath);
    if (!file.is_open())
    {
        g_Log->Error("Error opening file: %s", filePath.string().c_str());
        return entries;
    }
    std::string contents{(std::istreambuf_iterator<char>(file)),
        (std::istreambuf_iterator<char>())};
    file.close();
    

    std::string needsStreamingUuid;

    try
    {
        boost::system::error_code ec;
        auto response = json::parse(contents, ec).as_object();
        auto data = response["data"].as_object();
        
        // Urgggghh, default playlist doesn't use the same format...
        boost::json::array itemArray;
        if (uuid == "") {
            itemArray = data["playlist"].as_array();
        } else {
            auto playlist = data["playlist"].as_object();
            itemArray = playlist["contents"].as_array();
        }

        bool isFirst = true;
        
        for (auto& item : itemArray) {
            auto itemObj = item.as_object();
            
            auto dreamUuid = std::string(itemObj["uuid"].as_string());
            if (!ClientIdentity::IsSafeId(dreamUuid)) {
                g_Log->Warning("Skipping dream %.60s in the playlist: its id isn't a UUID", dreamUuid.c_str());
                continue;
            }
            auto timestamp = itemObj["timestamp"].as_int64();
            
            // Create PlaylistEntry with optional keyframe fields
            std::optional<std::string> startKeyframe;
            std::optional<std::string> endKeyframe;

            // Check for optional keyframe fields
            if (itemObj.contains("start_keyframe")) {
                auto& startVal = itemObj["start_keyframe"];
                if (!startVal.is_null()) {
                    startKeyframe = std::string(startVal.as_string());
                }
            }
            if (itemObj.contains("end_keyframe")) {
                auto& endVal = itemObj["end_keyframe"];
                if (!endVal.is_null()) {
                    endKeyframe = std::string(endVal.as_string());
                }
            }
            
            // Create the entry
            PlaylistEntry entry(dreamUuid, startKeyframe, endKeyframe);
            
            
            // Do we have the metadata?
            if (cm.needsMetadata(dreamUuid, timestamp)) {
                needsMetadataUuids.push_back(dreamUuid.c_str());
            }
            
            // Do we have the video?
            if (!cm.hasDiskCachedItem(dreamUuid.c_str()))
            {
                if (isFirst) {
                    // Prefetch download link for 1st video from playlist if we don't have it
                    needsStreamingUuid = dreamUuid;
                }
            }
            
            entries.push_back(std::move(entry));
            isFirst = false;
        }
    }
    catch (const boost::system::system_error& e)
    {
        JSONUtil::LogException(e, contents);
    }

    // Do we need to fetch metadata?
    if (!needsMetadataUuids.empty()) {
        if (EDreamClient::IsLoggedIn() && !offlineMode) {
            // send that array and try to fetch all at once
            FetchDreamsMetadata(needsMetadataUuids);

            // Then reload metadata for each of the uuids (reloadMetadata also
            // validates cached video md5 and may invalidate stale MP4s).
            for (const auto& needsMetadata : needsMetadataUuids) {
                cm.reloadMetadata(needsMetadata);
            }
        } else {
            g_Log->Info("Skipping metadata fetch at startup (offline/not logged in). Missing metadata count: %zu",
                        needsMetadataUuids.size());
        }
    }

    // Re-check every cached video against its metadata md5, not only the ones
    // just refreshed or in this playlist (a dream can also be played on its own). A mismatch can outlive the refresh that found it: on
    // Windows the delete is deferred while the clip is open, and that pending
    // list is lost on exit. Also covers entries cached before md5 was stored,
    // including dreams re-encoded before this client was installed (see
    // validateCachedVideo). Skipped offline so we never drop a video we cannot
    // re-download.
    if (EDreamClient::IsLoggedIn() && !offlineMode) {
        std::unordered_set<std::string> refreshed(needsMetadataUuids.begin(),
                                                  needsMetadataUuids.end());
        cm.validateAllCachedVideos(refreshed);
    }

    // Downloads will be pulled dynamically by FindDreamsThread from PlaylistManager
    
    // Finally, if needed fetch streaming link for 1st video
    if (!needsStreamingUuid.empty() && EDreamClient::IsLoggedIn() && !offlineMode) {
        // Grab a pointer to the dream metadata
        auto dream = cm.getDream(needsStreamingUuid);

        if (dream) {
            // EnqueuePlaylistAsync prepares this on its network worker before
            // the player parses the playlist. Do not perform the request again
            // when the player-thread parse sees the already prepared dream.
            if (dream->getStreamingUrl().empty()) {
                g_Log->Info("Parse playlist blocking call for download link");
                auto path = EDreamClient::GetDreamDownloadLink(dream->uuid);
                dream->setStreamingUrl(path);
            }
        } else {
            // Metadata fetch failed or didn't include this dream; skip the
            // prefetch. The entry gets filtered out of the playlist anyway
            // (isDreamProcessed returns false without metadata), and PlayClip
            // can fetch the link on demand if it ever does play.
            g_Log->Error("No cached metadata for first uncached dream %s, skipping streaming link prefetch",
                         needsStreamingUuid.c_str());
        }
    } else if (!needsStreamingUuid.empty()) {
        g_Log->Info("Skipping blocking prefetch of streaming link (offline/not logged in). First uncached UUID: %s",
                    needsStreamingUuid.c_str());
    }
    
    return entries;
}

PlaylistMetadata EDreamClient::ParsePlaylistMetadata(std::string_view uuid) {
    // Default playlist doesn't have any metadata right now, hardcoding this
    if (uuid.empty()) {
        return {"Popular dreams", "Various artists"};
    }
    if (!ClientIdentity::IsSafeId(uuid))
        return {};

    // Open playlist and grab content
    fs::path filePath = Cache::PathManager::getInstance().jsonPlaylistPath() / ("playlist_" + std::string(uuid) + ".json");
    std::ifstream file(filePath);
    if (!file.is_open())
    {
        g_Log->Error("Error opening file: %s", filePath.string().c_str());
        return {};
    }
    std::string contents{(std::istreambuf_iterator<char>(file)),
        (std::istreambuf_iterator<char>())};
    file.close();

    try
    {
        boost::property_tree::ptree pt;
        std::istringstream is(contents);
        boost::property_tree::read_json(is, pt);

        auto data = pt.get_child("data");
        auto playlist = data.get_child("playlist");

        std::string name = playlist.get<std::string>("name", "");
        std::string artist = playlist.get<std::string>("artist", "");
        bool nsfw = playlist.get<bool>("nsfw", false);
        int64_t timestamp = playlist.get<int64_t>("timestamp", 0);
        int loops = playlist.get<int>("loops", 0);
        // JSON null reads back as "null" and fails conversion -> nullopt.
        std::optional<float> transitionTime;
        if (auto t = playlist.get_optional<float>("transitionTime"))
            transitionTime = *t;

        return {name, artist, nsfw, timestamp, loops, transitionTime};
    }
    catch (const boost::property_tree::json_parser_error& e)
    {
        g_Log->Error("JSON parsing error: %s", e.what());
    }
    catch (const std::exception& e)
    {
        g_Log->Error("Error parsing playlist metadata: %s", e.what());
    }

    return {};
}


bool EDreamClient::EnqueuePlaylist(std::string_view uuid) {
    // Fetch the playlist and save it to disk

    // First, fetch the playlist asynchronously
    auto fetchFuture = FetchPlaylistAsync(std::string(uuid));
    
    // Wait for the fetch to complete
    bool fetchSuccess = fetchFuture.get();
    
    if (!fetchSuccess) {
        g_Log->Error("Failed to fetch playlist. UUID: %s", std::string(uuid).c_str());
        return false;
    }

    // Parse the playlist, we do this here as, in cascade, it will also fetch any dream metadata we need.
    // The player thread gets the parsed result, so it doesn't parse again (client#883).
    auto prepared = g_Player().m_playlistManager->preparePlaylist(std::string(uuid));

    if (!prepared) {
        return false;
    }

    // save the current playlist id, this will get reused at next startup
    g_Settings()->Set("settings.content.current_playlist_uuid", uuid);
    g_Player().EnqueuePlaylistChange(std::string(uuid), std::move(prepared));
    
    return true;
}


// ---------------------------------------------------------------------------
// Known WebSocket event names — avoids repeated string-literal comparisons
// and makes unhandled events easier to spot.
// ---------------------------------------------------------------------------
namespace WsEvent {
    constexpr std::string_view kPlayDream        = "play_dream";
    constexpr std::string_view kPlayPlaylist     = "play_playlist";
    constexpr std::string_view kLike             = "like_current_dream";
    constexpr std::string_view kDislike          = "dislike_current_dream";
    constexpr std::string_view kReport           = "report_current_dream";
    constexpr std::string_view kNext             = "next";
    constexpr std::string_view kPrevious         = "previous";
    constexpr std::string_view kShuffle          = "shuffle";
    constexpr std::string_view kForward          = "forward";
    constexpr std::string_view kBackward         = "backward";
    constexpr std::string_view kPlaybackSlower   = "playback_slower";
    constexpr std::string_view kPlaybackFaster   = "playback_faster";
    constexpr std::string_view kRepeat           = "repeat";
    constexpr std::string_view kHelp             = "help";
    constexpr std::string_view kStatus           = "status";
    constexpr std::string_view kPause            = "pause";
    constexpr std::string_view kCredit           = "credit";
    constexpr std::string_view kResetPlaylist    = "reset_playlist";
    constexpr std::string_view kWeb              = "web";
    constexpr std::string_view kBrighter         = "brighter";
    constexpr std::string_view kDarker           = "darker";
    constexpr std::string_view kSetSpeed1        = "set_speed_1";
    constexpr std::string_view kSetSpeed2        = "set_speed_2";
    constexpr std::string_view kSetSpeed3        = "set_speed_3";
    constexpr std::string_view kSetSpeed4        = "set_speed_4";
    constexpr std::string_view kSetSpeed5        = "set_speed_5";
    constexpr std::string_view kSetSpeed6        = "set_speed_6";
    constexpr std::string_view kSetSpeed7        = "set_speed_7";
    constexpr std::string_view kSetSpeed8        = "set_speed_8";
    constexpr std::string_view kSetSpeed9        = "set_speed_9";
    constexpr std::string_view kPlaying          = "playing";
    // Test-only: honored only when INFINIDREAM_DATA_DIR is set, so a server can never quit
    // a real user's app (client#733).
    constexpr std::string_view kQuit             = "quit";
    // Test-only, the same way: signs out as the settings' Sign out does (hello_test.py),
    // until tests can click it (#1090).
    constexpr std::string_view kSignOut          = "sign_out";
} // namespace WsEvent

// The string field `key` of a remote-control message, or nullptr if it's missing or not a
// string. The server is trusted to send well-formed messages, but a malformed one must not
// crash the client (#733 crash_test.py).
static const std::string* GetStringField(const std::map<std::string, sio::message::ptr>& fields,
                                         const char* key)
{
    auto found = fields.find(key);
    if (found == fields.end())
        return nullptr;
    auto stringMessage = std::dynamic_pointer_cast<sio::string_message>(found->second);
    return stringMessage ? &stringMessage->get_string() : nullptr;
}

static void OnWebSocketMessage(sio::event& _wsEvent)
{
    auto objectMessage =
        std::dynamic_pointer_cast<sio::object_message>(_wsEvent.get_message());
    if (!objectMessage)
    {
        g_Log->Warning("Ignoring remote-control message that isn't an object");
        return;
    }
    // The map's values are shared_ptrs, so this copy keeps them alive for the whole handler.
    const std::map<std::string, sio::message::ptr> response = objectMessage->get_map();
    const std::string* eventField = GetStringField(response, "event");
    if (!eventField)
    {
        g_Log->Warning("Ignoring remote-control message with no string 'event' field");
        return;
    }
    std::string_view event = *eventField;

    g_Log->Info("Received WebSocket message: %s", eventField->c_str());

    if (event == WsEvent::kPlayDream)
    {
        const std::string* uuid = GetStringField(response, "uuid");
        if (!uuid || uuid->empty())
        {
            g_Log->Warning("Ignoring play_dream with no uuid");
            return;
        }
        if (!ClientIdentity::IsSafeId(*uuid))
        {
            g_Log->Warning("Ignoring play_dream %.60s: its id isn't a UUID", uuid->c_str());
            return;
        }

        int64_t frameNumber = -1;
        auto frameField = response.find("frameNumber");
        if (frameField != response.end() && frameField->second)
        {
            if (auto asInt = std::dynamic_pointer_cast<sio::int_message>(frameField->second))
                frameNumber = asInt->get_int();
            else if (auto asDouble = std::dynamic_pointer_cast<sio::double_message>(frameField->second))
                frameNumber = std::isfinite(asDouble->get_double())
                                  ? static_cast<int64_t>(asDouble->get_double())
                                  : -1;
            else
                g_Log->Warning("play_dream frameNumber isn't a number; playing from the start");
        }

        g_Log->Info("should play : %s", uuid->c_str());
        g_Client()->EnqueueCommand(
            CElectricSheep::eClientCommand::CLIENT_COMMAND_PLAY_DREAM_RECEIVED);
        g_Player().EnqueuePlayDream(*uuid, frameNumber);
    }
    else if (event == WsEvent::kPlayPlaylist)
    {
        const std::string* uuid = GetStringField(response, "uuid");
        if (!uuid || uuid->empty())
        {
            g_Log->Warning("Ignoring play_playlist with no uuid");
            return;
        }
        if (!ClientIdentity::IsSafeId(*uuid))
        {
            g_Log->Warning("Ignoring play_playlist %.60s: its id isn't a UUID", uuid->c_str());
            return;
        }
        g_Log->Info("should play : %s", uuid->c_str());
        g_Client()->EnqueueCommand(
            CElectricSheep::eClientCommand::CLIENT_COMMAND_PLAY_PLAYLIST_RECEIVED);
        EDreamClient::EnqueuePlaylistAsync(uuid->c_str());
    }
    else if (event == WsEvent::kLike)
    {
        g_Client()->EnqueueCommand(
            CElectricSheep::eClientCommand::CLIENT_COMMAND_LIKE);
    }
    else if (event == WsEvent::kDislike)
    {
        g_Client()->EnqueueCommand(
            CElectricSheep::eClientCommand::CLIENT_COMMAND_DISLIKE);
    }
    else if (event == WsEvent::kReport)
    {
        g_Client()->EnqueueCommand(
            CElectricSheep::eClientCommand::CLIENT_COMMAND_REPORT);
    }
    else if (event == WsEvent::kNext)
    {
        g_Client()->EnqueueCommand(
            CElectricSheep::eClientCommand::CLIENT_COMMAND_NEXT);
    }
    else if (event == WsEvent::kPrevious)
    {
        g_Client()->EnqueueCommand(
            CElectricSheep::eClientCommand::CLIENT_COMMAND_PREVIOUS);
    }
    else if (event == WsEvent::kShuffle)
    {
        g_Client()->EnqueueCommand(
            CElectricSheep::eClientCommand::CLIENT_COMMAND_SHUFFLE);
    }
    else if (event == WsEvent::kForward)
    {
        g_Client()->EnqueueCommand(
            CElectricSheep::eClientCommand::CLIENT_COMMAND_SKIP_FW);
    }
    else if (event == WsEvent::kBackward)
    {
        g_Client()->EnqueueCommand(
            CElectricSheep::eClientCommand::CLIENT_COMMAND_SKIP_BW);
    }
    else if (event == WsEvent::kPlaybackSlower)
    {
        g_Client()->EnqueueCommand(
            CElectricSheep::eClientCommand::CLIENT_COMMAND_PLAYBACK_SLOWER);
    }
    else if (event == WsEvent::kPlaybackFaster)
    {
        g_Client()->EnqueueCommand(
            CElectricSheep::eClientCommand::CLIENT_COMMAND_PLAYBACK_FASTER);
    }
    else if (event == WsEvent::kRepeat)
    {
        g_Client()->EnqueueCommand(
            CElectricSheep::eClientCommand::CLIENT_COMMAND_REPEAT);
    }
    else if (event == WsEvent::kHelp)
    {
        g_Client()->EnqueueCommand(
            CElectricSheep::eClientCommand::CLIENT_COMMAND_F1);
    }
    else if (event == WsEvent::kStatus)
    {
        g_Client()->EnqueueCommand(
            CElectricSheep::eClientCommand::CLIENT_COMMAND_F2);
    }
    else if (event == WsEvent::kPause)
    {
        g_Client()->EnqueueCommand(
            CElectricSheep::eClientCommand::CLIENT_COMMAND_PAUSE);
    }
    else if (event == WsEvent::kCredit)
    {
        g_Client()->EnqueueCommand(
            CElectricSheep::eClientCommand::CLIENT_COMMAND_CREDIT);
    }
    else if (event == WsEvent::kResetPlaylist)
    {
        g_Client()->EnqueueCommand(
            CElectricSheep::eClientCommand::CLIENT_COMMAND_RESET_PLAYLIST);
    }
    else if (event == WsEvent::kWeb)
    {
        g_Client()->EnqueueCommand(
            CElectricSheep::eClientCommand::CLIENT_COMMAND_WEBPAGE);
    }
    else if (event == WsEvent::kBrighter)
    {
        g_Client()->EnqueueCommand(
            CElectricSheep::eClientCommand::CLIENT_COMMAND_BRIGHTNESS_UP);
    }
    else if (event == WsEvent::kDarker)
    {
        g_Client()->EnqueueCommand(
            CElectricSheep::eClientCommand::CLIENT_COMMAND_BRIGHTNESS_DOWN);
    }
    else if (event == WsEvent::kSetSpeed1)
    {
        g_Client()->EnqueueCommand(
            CElectricSheep::eClientCommand::CLIENT_COMMAND_SPEED_1);
    }
    else if (event == WsEvent::kSetSpeed2)
    {
        g_Client()->EnqueueCommand(
            CElectricSheep::eClientCommand::CLIENT_COMMAND_SPEED_2);
    }
    else if (event == WsEvent::kSetSpeed3)
    {
        g_Client()->EnqueueCommand(
            CElectricSheep::eClientCommand::CLIENT_COMMAND_SPEED_3);
    }
    else if (event == WsEvent::kSetSpeed4)
    {
        g_Client()->EnqueueCommand(
            CElectricSheep::eClientCommand::CLIENT_COMMAND_SPEED_4);
    }
    else if (event == WsEvent::kSetSpeed5)
    {
        g_Client()->EnqueueCommand(
            CElectricSheep::eClientCommand::CLIENT_COMMAND_SPEED_5);
    }
    else if (event == WsEvent::kSetSpeed6)
    {
        g_Client()->EnqueueCommand(
            CElectricSheep::eClientCommand::CLIENT_COMMAND_SPEED_6);
    }
    else if (event == WsEvent::kSetSpeed7)
    {
        g_Client()->EnqueueCommand(
            CElectricSheep::eClientCommand::CLIENT_COMMAND_SPEED_7);
    }
    else if (event == WsEvent::kSetSpeed8)
    {
        g_Client()->EnqueueCommand(
            CElectricSheep::eClientCommand::CLIENT_COMMAND_SPEED_8);
    }
    else if (event == WsEvent::kSetSpeed9)
    {
        g_Client()->EnqueueCommand(
            CElectricSheep::eClientCommand::CLIENT_COMMAND_SPEED_9);
    }
    else if (event == WsEvent::kPlaying)
    {
        // Server acknowledgement of our state_sync — no action needed.
    }
    else if (event == WsEvent::kQuit)
    {
        if (PlatformUtils::GetDataDirOverride().empty())
            g_Log->Warning("Ignoring quit: only honored when INFINIDREAM_DATA_DIR is set");
        else if (ESRequestQuit())
            g_Log->Info("Quitting at the server's request (test run)");
        else
            g_Log->Warning("Ignoring quit: not supported on this platform yet");
    }
    else if (event == WsEvent::kSignOut)
    {
        if (PlatformUtils::GetDataDirOverride().empty())
        {
            g_Log->Warning("Ignoring sign_out: only honored when INFINIDREAM_DATA_DIR is set");
        }
        else
        {
            // Off the socket's thread, which SignOut() closes; as the settings do.
            g_Log->Info("Signing out at the server's request (test run)");
            boost::thread([] { EDreamClient::SignOut(); }).detach();
        }
    }
    else
    {
        g_Log->Error("Unknown event type received: %s", event.data());
    }
}

void EDreamClient::SetQuota(long long quota, std::chrono::system_clock::time_point expiresAt)
{
    remainingQuota = quota;
    quotaExpiresAt = expiresAt;

    Cache::CacheManager& cm = Cache::CacheManager::getInstance();
    cm.setRemainingQuota(quota);
    cm.setQuotaExpiresAt(expiresAt);

    g_Log->Info("SetQuota: quota updated to %lld", quota);
}

static void OnQuotaUpdate(sio::event& _wsEvent)
{
    std::shared_ptr<sio::object_message> objectMessage =
        std::dynamic_pointer_cast<sio::object_message>(_wsEvent.get_message());
    if (!objectMessage) {
        g_Log->Warning("OnQuotaUpdate: received non-object message");
        return;
    }

    std::map<std::string, sio::message::ptr> response = objectMessage->get_map();

    long long newQuota = 0;
    auto expiresAt = std::chrono::system_clock::time_point{};

    if (response.find("quota") != response.end()) {
        std::shared_ptr<sio::int_message> quotaObj =
            std::dynamic_pointer_cast<sio::int_message>(response["quota"]);
        if (quotaObj) {
            newQuota = quotaObj->get_int();
        }
    }

    if (response.find("quotaExpiresAt") != response.end()) {
        std::shared_ptr<sio::string_message> expiresObj =
            std::dynamic_pointer_cast<sio::string_message>(response["quotaExpiresAt"]);
        if (expiresObj) {
            std::string expiresAtStr = expiresObj->get_string();
            std::tm tm = {};
            std::istringstream ss(expiresAtStr);
            ss >> std::get_time(&tm, "%Y-%m-%dT%H:%M:%S");
            if (!ss.fail()) {
                #if defined(_WIN32) || defined(_WIN64)
                expiresAt = std::chrono::system_clock::from_time_t(_mkgmtime(&tm));
                #else
                expiresAt = std::chrono::system_clock::from_time_t(timegm(&tm));
                #endif
            }
        }
    }

    if (newQuota > 0) {
        EDreamClient::SetQuota(newQuota, expiresAt);
    }
}

void EDreamClient::SendPlayingDream(std::string uuid)
{
    std::shared_ptr<sio::object_message> ms =
        std::dynamic_pointer_cast<sio::object_message>(
            sio::object_message::create());
    ms->insert("event", "playing");
    ms->insert("uuid", uuid);

    sio::message::list list;
    list.push(ms);
    auto socket = s_SIOClient.socket("/remote-control");
    if (socket) {
        socket->emit("new_remote_control_event", list);
    }
}

void EDreamClient::SendFinishedDream(const std::string& uuid,
                                     std::string_view reason, uint32_t frame,
                                     uint32_t frameCount, double seconds)
{
    std::shared_ptr<sio::object_message> ms =
        std::dynamic_pointer_cast<sio::object_message>(
            sio::object_message::create());
    ms->insert("event", "finished");
    ms->insert("uuid", uuid);
    ms->insert("reason", std::string(reason));
    ms->insert("frame", sio::int_message::create(frame));
    ms->insert("frames", sio::int_message::create(frameCount));
    // frame is 0-based, so the last frame counts as 100%.
    if (frameCount > 0)
        ms->insert("progress",
                   sio::double_message::create(
                       100.0 * std::min(frame + 1, frameCount) / frameCount));
    ms->insert("seconds", sio::double_message::create(seconds));

    sio::message::list list;
    list.push(ms);
    auto socket = s_SIOClient.socket("/remote-control");
    if (socket) {
        socket->emit("new_remote_control_event", list);
    }
}

void EDreamClient::ConnectRemoteControlSocket()
{
    PlatformUtils::SetThreadName("ConnectRemoteControl");
    
    // Use mutex to prevent concurrent connection attempts
    std::lock_guard<std::mutex> lock(fWebSocketMutex);
    
    g_Log->Info("Performing remote control connect.");
    // Only called once signed in, so a sign-out's block ends here.
    s_SocketBlockedBySignOut.store(false);

    // io_context is created lazily (EnsureIOContext) and never in busy /
    // multiple-instances mode. Callers create it first today; don't crash if
    // one doesn't (client#895, same pattern as #526).
    if (!io_context) {
        g_Log->Warning("Cannot connect WebSocket: io_context not initialized.");
        return;
    }

    // If io_context was stopped (e.g. by a player restart), restart it. The WebSocket
    // runs on its own thread and may still be open, so this doesn't imply a reconnect.
    const bool ioWasStopped = io_context->stopped();
    if (ioWasStopped) {
        g_Log->Info("io_context was stopped, restarting...");
        io_context->restart();
    }

    // Already connected: rebind instead of unbinding and calling connect(), which
    // the sio client ignores while open, so the callbacks would stay unbound.
    auto existingSocket = s_SIOClient.socket("/remote-control");
    if (s_SIOClient.opened() && existingSocket)
    {
        g_Log->Info("WebSocket already connected with namespace, skipping reconnection.");
        BindWebSocketCallbacks();
        if (ioWasStopped) {
            // Re-arm the ping timer and pump the restarted io_context.
            SendPing();
            std::thread([]() {
                io_context->run();
            }).detach();
        }
        return;
    }

    // Unbind old callbacks before reconnecting
    EDreamClient::UnbindWebSocketCallbacks();

    std::map<std::string, std::string> query;
    std::map<std::string, std::string> headers;

    std::string sealedSession = StoredSealedSession();
    std::string apiKey = CurrentApiKey();

    if (sealedSession.empty() && apiKey.empty())
    {
        g_Log->Error("Cannot connect WebSocket: no sealed session or API key available.");
        return;
    }

    const std::string clientType = PlatformUtils::GetPlatformName();
    const std::string clientVersion = PlatformUtils::GetAppVersion();

    const std::string clientId = ClientIdentity::Id();
    const std::string clientMode = ClientIdentity::Mode();

    query["Edream-Client-Type"] = clientType;
    query["Edream-Client-Version"] = clientVersion;
    if (!clientId.empty())
        query["Edream-Client-Id"] = clientId;
    if (!clientMode.empty())
        query["Edream-Client-Mode"] = clientMode;

    if (!sealedSession.empty())
        headers["Cookie"] = string_format("wos-session=%s", sealedSession.c_str());
    else
        headers["Api-Key"] = apiKey;

    headers["Edream-Client-Type"] = clientType;
    headers["Edream-Client-Version"] = clientVersion;
    if (!clientId.empty())
        headers["Edream-Client-Id"] = clientId;
    if (!clientMode.empty())
        headers["Edream-Client-Mode"] = clientMode;

    g_Log->Info("Connecting to WebSocket server: %s", 
                ServerConfig::ServerConfigManager::getInstance().getWebsocketServer().c_str());
    
    // Through the same proxy as every other request (#974): the system's, or else the one
    // in the environment, which libcurl follows by itself.
    std::string proxy = g_NetworkManager ? g_NetworkManager->ProxyUrl() : std::string();
    for (const char* name : {"https_proxy", "HTTPS_PROXY", "all_proxy", "ALL_PROXY"})
    {
        if (!proxy.empty())
            break;
        if (const char* value = std::getenv(name))
            proxy = value;
    }
    s_SIOClient.set_proxy(proxy);

    // Always call connect() - Socket.IO client will handle reconnection internally
    s_SIOClient.connect(ServerConfig::ServerConfigManager::getInstance().getWebsocketServer(), query, headers);
    
    // Send first ping immediately so frontend knows we're here
    SendPing();

    // Run the app io_context (ping/quota timers) on a detached thread.
    // The Socket.IO Beast shim drives WebSocket I/O on its own m_ioc thread;
    // this run() no longer pumps the socket.
    std::thread([]() {
        io_context->run();
    }).detach();
}

void EDreamClient::Like(std::string uuid) {
    g_Log->Info("Sending like for UUID %s", uuid.c_str());
    
    std::shared_ptr<sio::object_message> ms =
        std::dynamic_pointer_cast<sio::object_message>(
            sio::object_message::create());
    ms->insert("event", "like");
    ms->insert("uuid", uuid);
    sio::message::list list;
    list.push(ms);
    auto socket = s_SIOClient.socket("/remote-control");
    if (socket) {
        socket->emit("new_remote_control_event", list);
    }
}

void EDreamClient::Dislike(std::string uuid) {
    g_Log->Info("Sending dislike for UUID %s", uuid.c_str());
    
    std::shared_ptr<sio::object_message> ms =
        std::dynamic_pointer_cast<sio::object_message>(
            sio::object_message::create());
    ms->insert("event", "dislike");
    ms->insert("uuid", uuid);
    sio::message::list list;
    list.push(ms);
    auto socket = s_SIOClient.socket("/remote-control");
    if (socket) {
        socket->emit("new_remote_control_event", list);
    }
}

void EDreamClient::Report(std::string uuid) {
    g_Log->Info("Sending report for UUID %s", uuid.c_str());
    
    std::shared_ptr<sio::object_message> ms =
        std::dynamic_pointer_cast<sio::object_message>(
            sio::object_message::create());
    ms->insert("event", "report");
    ms->insert("uuid", uuid);
    sio::message::list list;
    list.push(ms);
    auto socket = s_SIOClient.socket("/remote-control");
    if (socket) {
        socket->emit("new_remote_control_event", list);
    }
}



void EDreamClient::SetCPUUsage(int _cpuUsage) { fCpuUsage.exchange(_cpuUsage); }
