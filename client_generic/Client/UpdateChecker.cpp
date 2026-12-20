//
//  UpdateChecker.cpp
//  Client
//

#include "UpdateChecker.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

#include <curl/curl.h>
#include <boost/json.hpp>

#include "Log.h"
#include "Networking.h"
#include "PlatformUtils.h"
#include "ServerConfig.h"

namespace UpdateChecker
{
namespace
{

using namespace std::chrono_literals;

// The published file, next to the appcast the Mac reads. Stage builds read the stage copy.
constexpr const char* kVersionsUrl =
#ifdef STAGE
    "https://infinidream.ai/stage/latest.json";
#else
    "https://infinidream.ai/alpha/latest.json";
#endif

// This platform's key in that file.
constexpr const char* kPlatformKey =
#ifdef _WIN32
    "windows";
#else
    "linux";
#endif

// How long after the first Tick() to check: past sign-in and the first playlist fetch.
constexpr auto kInitialDelay = 15s;
// A check that was answered, if only with "no such file": look again tomorrow.
constexpr auto kInterval = 24h;
// The file couldn't be fetched or parsed. Try again in an hour rather than a day, since a bad
// file on the server is usually fixed quickly; nothing is shown meanwhile.
constexpr auto kRetryInterval = 1h;
// Offline: the network may be back any moment.
constexpr auto kOfflineRetryInterval = 5min;

// More than this and it isn't our file (an error page, say).
constexpr size_t kMaxFileBytes = 64 * 1024;

struct State
{
    std::mutex mutex;
    bool started = false;  // has seen the first Tick()
    std::chrono::steady_clock::time_point nextCheck{};
    std::atomic<bool> stopping{false};
    std::thread worker;
    std::atomic<bool> workerDone{false};

    std::atomic<bool> available{false};
    std::string latest;  // under mutex
};

// Never destroyed: a check can still be running while the statics go away at exit.
State& S()
{
    static State* s = new State();
    return *s;
}

// The numeric parts of a version: "0.17.10" is {0, 17, 10}. Reading stops at the first
// character that isn't a digit or a dot, so the suffix of a development build
// ("0.17.6-12-gc7171648-dirty") is ignored. Nullopt when there's no number at all ("",
// "unknown").
std::optional<std::vector<unsigned long>> ParseVersion(const std::string& _version)
{
    std::vector<unsigned long> parts;
    size_t i = 0;
    while (i < _version.size())
    {
        if (_version[i] == '.')
        {
            ++i;
            continue;
        }
        if (!std::isdigit(static_cast<unsigned char>(_version[i])))
            break;
        unsigned long value = 0;
        while (i < _version.size() && std::isdigit(static_cast<unsigned char>(_version[i])))
            value = value * 10 + static_cast<unsigned long>(_version[i++] - '0');
        parts.push_back(value);
    }
    if (parts.empty())
        return std::nullopt;
    return parts;
}

// Whether _a is newer than _b, part by part, so 0.17.10 is newer than 0.17.9. A missing part
// is 0, so 0.17 equals 0.17.0.
bool IsNewer(const std::vector<unsigned long>& _a, const std::vector<unsigned long>& _b)
{
    const size_t count = std::max(_a.size(), _b.size());
    for (size_t i = 0; i < count; ++i)
    {
        const unsigned long a = i < _a.size() ? _a[i] : 0;
        const unsigned long b = i < _b.size() ? _b[i] : 0;
        if (a != b)
            return a > b;
    }
    return false;
}

size_t WriteCallback(void* _contents, size_t _size, size_t _nmemb, void* _userp)
{
    const size_t bytes = _size * _nmemb;
    auto* buffer = static_cast<std::string*>(_userp);
    if (buffer->size() + bytes > kMaxFileBytes)
        return 0;  // anything but the byte count makes curl stop, with CURLE_WRITE_ERROR
    buffer->append(static_cast<const char*>(_contents), bytes);
    return bytes;
}

// Ends the transfer when Stop() is called, so a check never holds up shutdown for its
// timeout. Non-zero stops the request.
int ProgressCallback(void*, curl_off_t, curl_off_t, curl_off_t, curl_off_t)
{
    return S().stopping.load() ? 1 : 0;
}

enum class FetchResult
{
    Ok,
    NotPublished,  // HTTP 404
    Failed
};

// GETs the published file into _out, which is only the file when this returns Ok.
FetchResult Fetch(std::string& _out)
{
    auto deleter = [](CURL* _curl) {
        if (_curl)
            curl_easy_cleanup(_curl);
    };
    std::unique_ptr<CURL, decltype(deleter)> curl(curl_easy_init(), deleter);
    if (!curl)
        return FetchResult::Failed;

    char errorBuffer[CURL_ERROR_SIZE] = {0};
    // As every other request (#974): the web protocols only, the Schannel revocation
    // soft-fail on Windows, and the system proxy.
    if (g_NetworkManager)
        g_NetworkManager->Prepare(curl.get());
    curl_easy_setopt(curl.get(), CURLOPT_URL, kVersionsUrl);
    curl_easy_setopt(curl.get(), CURLOPT_WRITEFUNCTION, WriteCallback);
    curl_easy_setopt(curl.get(), CURLOPT_WRITEDATA, &_out);
    curl_easy_setopt(curl.get(), CURLOPT_ERRORBUFFER, errorBuffer);
    curl_easy_setopt(curl.get(), CURLOPT_XFERINFOFUNCTION, ProgressCallback);
    curl_easy_setopt(curl.get(), CURLOPT_NOPROGRESS, 0L);
    Network::ApplyTimeouts(curl.get(), Network::kQuickTimeouts);
    // The file is served at this exact address; a redirect somewhere else is an error, not
    // something to follow (#1008).
    curl_easy_setopt(curl.get(), CURLOPT_FOLLOWLOCATION, 0L);

    const CURLcode res = curl_easy_perform(curl.get());
    if (res != CURLE_OK)
    {
        g_Log->Warning("Update check: couldn't fetch %s: %s", kVersionsUrl,
                       errorBuffer[0] ? errorBuffer : curl_easy_strerror(res));
        return FetchResult::Failed;
    }
    long httpCode = 0;
    curl_easy_getinfo(curl.get(), CURLINFO_RESPONSE_CODE, &httpCode);
    if (httpCode == 404)
    {
        // Not a fault: nobody has published one. That's normal for stage, where release.py
        // doesn't write it, and for production until the first release that does.
        g_Log->Info("Update check: %s isn't published", kVersionsUrl);
        return FetchResult::NotPublished;
    }
    if (httpCode != 200)
    {
        g_Log->Warning("Update check: %s answered HTTP %ld", kVersionsUrl, httpCode);
        return FetchResult::Failed;
    }
    return FetchResult::Ok;
}

// One check, on the worker thread. Returns how long to wait before the next one. A failure
// is logged and leaves whatever the last check found.
std::chrono::seconds Check()
{
    const std::string running = PlatformUtils::GetAppVersion();
    const std::optional<std::vector<unsigned long>> runningParts = ParseVersion(running);
    const bool known =
        runningParts &&
        std::any_of(runningParts->begin(), runningParts->end(),
                    [](unsigned long _part) { return _part != 0; });
    if (!known)
    {
        // A source tree with no tag reports 0.0.0: there's nothing to compare against.
        g_Log->Info("Update check: the running version \"%s\" isn't a release; nothing to check",
                    running.c_str());
        return kInterval;
    }

    if (!PlatformUtils::IsInternetReachable())
        return kOfflineRetryInterval;

    std::string file;
    switch (Fetch(file))
    {
    case FetchResult::Ok:
        break;
    case FetchResult::NotPublished:
        return kInterval;
    case FetchResult::Failed:
        return kRetryInterval;
    }

    // This platform's entry, e.g. "windows": "0.17.6".
    std::string published;
    try
    {
        const boost::json::value root = boost::json::parse(file);
        const boost::json::value* entry =
            root.is_object() ? root.as_object().if_contains(kPlatformKey) : nullptr;
        if (entry && entry->is_string())
            published.assign(entry->as_string().data(), entry->as_string().size());
    }
    catch (const boost::system::system_error& e)
    {
        // what() adds the parser's source location; the code's message is the readable part.
        g_Log->Warning("Update check: %s isn't JSON (%s)", kVersionsUrl,
                       e.code().message().c_str());
        return kRetryInterval;
    }
    catch (const std::exception& e)
    {
        g_Log->Warning("Update check: couldn't read %s (%s)", kVersionsUrl, e.what());
        return kRetryInterval;
    }
    if (published.empty())
    {
        g_Log->Warning("Update check: %s has no \"%s\" version", kVersionsUrl, kPlatformKey);
        return kRetryInterval;
    }

    const std::optional<std::vector<unsigned long>> publishedParts = ParseVersion(published);
    if (!publishedParts)
    {
        g_Log->Warning("Update check: \"%s\" isn't a version", published.c_str());
        return kRetryInterval;
    }

    // A build on the published version, or newer than it (a prerelease tester, a development
    // build), is left alone.
    const bool newer = IsNewer(*publishedParts, *runningParts);
    {
        std::lock_guard<std::mutex> lock(S().mutex);
        S().latest = newer ? published : std::string();
    }
    S().available = newer;
    g_Log->Info("Update check: running %s, published %s: %s", running.c_str(),
                published.c_str(), newer ? "update available" : "up to date");
    return kInterval;
}

} // namespace

void Tick()
{
    State& s = S();
    std::lock_guard<std::mutex> lock(s.mutex);

    if (s.stopping)
    {
        // Stopped by Shutdown() and running again (restarting after the first-run wizard):
        // start over once the last check has been reaped.
        if (s.worker.joinable())
            return;
        s.stopping = false;
        s.nextCheck = std::chrono::steady_clock::now() + kInitialDelay;
        return;
    }

    const auto now = std::chrono::steady_clock::now();
    if (!s.started)
    {
        s.started = true;
        s.nextCheck = now + kInitialDelay;
        return;
    }

    // Reap the last check's thread.
    if (s.worker.joinable() && s.workerDone.load())
        s.worker.join();
    if (now < s.nextCheck || s.worker.joinable())
        return;

    s.workerDone = false;
    try
    {
        s.worker = std::thread([&s] {
            PlatformUtils::SetThreadName("UpdateCheck");
            const std::chrono::seconds wait = Check();
            std::lock_guard<std::mutex> lock(s.mutex);
            s.nextCheck = std::chrono::steady_clock::now() + wait;
            s.workerDone = true;
        });
    }
    catch (const std::system_error& e)
    {
        g_Log->Warning("Update check: couldn't start a thread (%s)", e.what());
        s.nextCheck = now + kRetryInterval;
    }
}

void Stop()
{
    State& s = S();
    {
        // Under the mutex, so a check can't start after this: Tick() sees stopping first.
        std::lock_guard<std::mutex> lock(s.mutex);
        s.stopping = true;
    }
    // The transfer drops out as soon as its progress callback runs, so this is brief.
    if (s.worker.joinable())
        s.worker.join();
}

bool IsUpdateAvailable()
{
    return S().available.load();
}

std::string LatestVersion()
{
    State& s = S();
    std::lock_guard<std::mutex> lock(s.mutex);
    return s.available.load() ? s.latest : std::string();
}

} // namespace UpdateChecker
