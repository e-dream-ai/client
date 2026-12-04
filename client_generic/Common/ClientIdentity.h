#ifndef _CLIENTIDENTITY_H_
#define _CLIENTIDENTITY_H_

// What the client tells the server about itself besides its type and version, so
// analytics can tell machines apart (#910) and the app from the screensaver (#907).
// Sent as Edream-Client-Id and Edream-Client-Mode wherever Edream-Client-Type is.
//
// Set once at startup, before the network starts; read from network threads.

#include <chrono>
#include <cstdio>
#include <mutex>
#include <random>
#include <string>

namespace ClientIdentity
{
inline std::mutex& Mutex()
{
    static std::mutex mutex;
    return mutex;
}

inline std::string& IdStorage()
{
    static std::string id;
    return id;
}

inline std::string& ModeStorage()
{
    static std::string mode;
    return mode;
}

// The random install ID from settings; empty until startup has set it.
inline std::string Id()
{
    std::scoped_lock lock(Mutex());
    return IdStorage();
}

// "app", "screensaver" or "wallpaper"; empty until SetMode has run.
inline std::string Mode()
{
    std::scoped_lock lock(Mutex());
    return ModeStorage();
}

inline void SetMode(const std::string& mode)
{
    std::scoped_lock lock(Mutex());
    ModeStorage() = mode;
}

// A random (version 4) UUID, in lowercase.
inline std::string NewUuid()
{
    std::random_device device;
    std::mt19937_64 generator((static_cast<uint64_t>(device()) << 32) ^ device() ^
                              static_cast<uint64_t>(
                                  std::chrono::high_resolution_clock::now().time_since_epoch().count()));
    uint64_t high = generator(), low = generator();
    high = (high & 0xFFFFFFFFFFFF0FFFULL) | 0x0000000000004000ULL;  // version 4
    low = (low & 0x3FFFFFFFFFFFFFFFULL) | 0x8000000000000000ULL;    // RFC 4122 variant
    char text[37];
    std::snprintf(text, sizeof(text), "%08x-%04x-%04x-%04x-%012llx",
                  static_cast<unsigned>(high >> 32), static_cast<unsigned>((high >> 16) & 0xFFFF),
                  static_cast<unsigned>(high & 0xFFFF), static_cast<unsigned>(low >> 48),
                  static_cast<unsigned long long>(low & 0xFFFFFFFFFFFFULL));
    return text;
}

inline bool IsUuid(const std::string& text)
{
    if (text.size() != 36)
        return false;
    for (size_t i = 0; i < text.size(); ++i)
    {
        const char c = text[i];
        if (i == 8 || i == 13 || i == 18 || i == 23)
        {
            if (c != '-')
                return false;
        }
        else if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F')))
            return false;
    }
    return true;
}

// Whether a dream's or playlist's id, which comes from the server (and from files it was
// saved in), is safe to put in a file name or a URL: only a UUID is. Anything else could
// hold "../" or be an absolute path, and name a file outside the content folder.
inline bool IsSafeId(std::string_view id) { return IsUuid(std::string(id)); }

inline void SetId(const std::string& id)
{
    std::scoped_lock lock(Mutex());
    IdStorage() = id;
}
} // namespace ClientIdentity

#endif
