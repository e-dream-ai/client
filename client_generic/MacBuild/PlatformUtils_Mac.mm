//
//  PlatformUtils.c
//  e-dream
//
//  Created by Tibi Hencz on 12.12.2023.
//

#import <Foundation/Foundation.h>
#import <Network/Network.h>
#import <Bugsnag/Bugsnag.h>

#import "ESScreensaverView.h"

#include <atomic>
#include <string_view>
#include <pthread.h>
#include <sys/sysctl.h>
#include <CoreFoundation/CoreFoundation.h>

#include "Log.h"
#include "PlatformUtils.h"

#include <openssl/md5.h>
#include <fstream>
#include <sstream>
#include <iomanip>

// Kept up to date by an nw_path_monitor on its own queue, so this is an atomic read. It used
// to create an SCNetworkReachability for www.apple.com on every call and never release it,
// and a hostname target can block while DNS resolves; it's called from the render thread
// every half second, and from the quit path (code review M2).
bool PlatformUtils::IsInternetReachable()
{
    static std::atomic<bool> s_reachable{true};
    static nw_path_monitor_t s_monitor = nil;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        dispatch_semaphore_t firstPath = dispatch_semaphore_create(0);
        __block bool signalled = false;
        s_monitor = nw_path_monitor_create();
        nw_path_monitor_set_queue(
            s_monitor, dispatch_queue_create("ai.infinidream.path-monitor",
                                             DISPATCH_QUEUE_SERIAL));
        nw_path_monitor_set_update_handler(s_monitor, ^(nw_path_t path) {
            s_reachable.store(nw_path_get_status(path) == nw_path_status_satisfied);
            if (!signalled)
            {
                signalled = true;
                dispatch_semaphore_signal(firstPath);
            }
        });
        nw_path_monitor_start(s_monitor);
        // The first path comes at once; until it does, assume a network rather than block.
        dispatch_semaphore_wait(firstPath,
                                dispatch_time(DISPATCH_TIME_NOW, 200 * NSEC_PER_MSEC));
    });
    return s_reachable.load();
}

static std::string GetDictValue(std::string_view key)
{
    static NSDictionary* dict = nil;
    if (dict == nil)
    {
        NSBundle* bundle = [NSBundle bundleForClass:ESScreensaverView.class];
        NSString* path = [bundle pathForResource:@"BuildData" ofType:@"json"];
        NSData* data = [NSData dataWithContentsOfFile:path];
        NSError* error;
        dict = [NSJSONSerialization JSONObjectWithData:data
                                               options:0
                                                 error:&error];
        if (error)
        {
            g_Log->Error("Error deserializing BuildData.json: %s",
                         error.localizedDescription.UTF8String);
            return "";
        }
    }
    NSString* str =
        [dict objectForKey:[NSString stringWithUTF8String:key.data()]];
    if (!str)
        return "";
    return str.UTF8String;
}

std::string PlatformUtils::GetBuildDate() { return GetDictValue("BUILD_DATE"); }

std::string PlatformUtils::GetGitRevision() { return GetDictValue("REVISION"); }

std::string PlatformUtils::GetAppVersion()
{
    NSBundle* bundle = [NSBundle bundleForClass:ESScreensaverView.class];
    NSString* str =
        [bundle objectForInfoDictionaryKey:@"CFBundleShortVersionString"];
    return str.UTF8String;
}

// Reports the hardware architecture, not the build slice: the x86_64 slice
// running under Rosetta reports arm64, since that machine can run an
// arm64-only build.
static const char* GetHardwareArch()
{
    int value = 0;
    size_t size = sizeof(value);
    if (sysctlbyname("hw.optional.arm64", &value, &size, NULL, 0) == 0 &&
        value == 1)
        return "arm64";
    return "x86_64";
}

std::string PlatformUtils::GetPlatformName() {
    static const std::string name = [] {
        NSOperatingSystemVersion v =
            [[NSProcessInfo processInfo] operatingSystemVersion];
        return std::string("macOS ") + GetHardwareArch() + " " +
               std::to_string(v.majorVersion) + "." +
               std::to_string(v.minorVersion);
    }();
    return name;
}

std::string PlatformUtils::GetWorkingDir() {
    // We have to access the bundle this way so it works in screensaver mode
    NSBundle* bundle = [NSBundle bundleForClass:ESScreensaverView.class];
    NSString* resourcePath = [[bundle resourcePath] stringByAppendingString:@"/"];
    return std::string([resourcePath UTF8String]);
}

// [NSCursor hide] hides the cursor on every screen, but the app only hears the mouse move
// over its own windows: hidden while the pointer was on another screen, nothing showed it
// again. So it hides only while the pointer is over one of the app's windows (the next move
// over them tries again), and hide and unhide stay balanced, as NSCursor requires.
// Main thread only.
void PlatformUtils::SetCursorHidden(bool _hidden)
{
    static bool s_hidden = false;
    if (_hidden == s_hidden)
        return;
    if (_hidden)
    {
        const NSInteger windowNumber =
            [NSWindow windowNumberAtPoint:[NSEvent mouseLocation] belowWindowWithWindowNumber:0];
        if (![NSApp windowWithWindowNumber:windowNumber])
            return;
        [NSCursor hide];
    }
    else
    {
        [NSCursor unhide];
    }
    s_hidden = _hidden;
}

void PlatformUtils::SetOnMouseMovedCallback(
    std::function<void(int, int)> _callback)
{
    // One monitor at a time. Startup() sets the callback on every engine restart (the
    // settings sheet, sign-in), and each call used to add a monitor that was never removed,
    // each keeping its own CDelayedDispatch (code review M11).
    static id s_mouseMovedMonitor = nil;
    if (s_mouseMovedMonitor)
    {
        [NSEvent removeMonitor:s_mouseMovedMonitor];
        s_mouseMovedMonitor = nil;
    }
    if (_callback)
    {
        s_mouseMovedMonitor = [NSEvent
            addLocalMonitorForEventsMatchingMask:NSEventMaskMouseMoved
                                         handler:^(NSEvent* event) {
                                             NSPoint mouseLocation =
                                                 [event locationInWindow];
                                             _callback((int)mouseLocation.x,
                                                       (int)mouseLocation.y);
                                             return event;
                                         }];
    }
}

void PlatformUtils::OpenURLExternally(std::string_view _url)
{
    NSString* str = [[NSString alloc] initWithBytes:_url.data()
                                             length:_url.length()
                                           encoding:NSUTF8StringEncoding];
    NSURL* linkURL = str ? [NSURL URLWithString:str] : nil;
    // NSWorkspace opens any scheme: a file: URL opens or runs that file, and apps register
    // schemes of their own. Only web links get through (#959). URLWithString returns nil for
    // a string that isn't a URL, e.g. one with a space or a quote in it.
    NSString* scheme = linkURL.scheme.lowercaseString;
    if (![scheme isEqualToString:@"https"] && ![scheme isEqualToString:@"http"])
    {
        g_Log->Error("Not opening %s: not a web link", std::string(_url).c_str());
        return;
    }
    if (![[NSWorkspace sharedWorkspace] openURL:linkURL])
        g_Log->Error("Couldn't open %s", std::string(_url).c_str());
}

void PlatformUtils::SetThreadName(std::string_view _name)
{
    // pthread_setname_np requires null-terminated string
    // string_view is not guaranteed to be null-terminated, so convert to std::string
    pthread_setname_np(std::string{_name}.c_str());
}

void PlatformUtils::DispatchOnMainThread(std::function<void()> _func)
{
    dispatch_async(dispatch_get_main_queue(), ^{
        _func();
    });
}

std::string PlatformUtils::GetAppPath() {
    // fileSystemRepresentation always gives the bytes. CFStringGetCStringPtr, used before,
    // may return NULL (for example, for a path that isn't ASCII), and std::string(NULL)
    // crashes (code review M7).
    @autoreleasepool {
        const char* path = NSBundle.mainBundle.bundleURL.fileSystemRepresentation;
        return path ? std::string(path) : std::string();
    }
}


void PlatformUtils::NotifyError(std::string_view errorMessage) {
    NSString *nsErrorMessage = [NSString stringWithUTF8String:errorMessage.data()];

    // Report the error to Bugsnag
    //[Bugsnag notify:[NSException exceptionWithName:@"Error" reason:nsErrorMessage userInfo:nil]];
}


CDelayedDispatch::CDelayedDispatch(std::function<void()> _func)
    : m_DispatchTime(0), m_Func(_func)
{
}

void CDelayedDispatch::Cancel() { m_DispatchTime = 0; }

void CDelayedDispatch::DispatchAfter(uint64_t seconds)
{
    dispatch_time_t thisDispatchTime =
        dispatch_time(DISPATCH_TIME_NOW, (int64_t)(seconds * NSEC_PER_SEC));
    m_DispatchTime = thisDispatchTime;
    dispatch_after(thisDispatchTime, dispatch_get_main_queue(), ^{
        if (m_DispatchTime == thisDispatchTime)
        {
            m_Func();
        }
    });
}

// This uses OpenSSL implementation of md5.
// Note : should we have issues on other platforms, boost also has an implementation
std::string PlatformUtils::CalculateFileMD5(const std::string& filepath) {
    std::ifstream file(filepath, std::ios::binary);
    if (!file) {
        return "";
    }

    MD5_CTX context;
    MD5_Init(&context);

    char buffer[1024];
    while (file.read(buffer, sizeof(buffer))) {
        MD5_Update(&context, buffer, file.gcount());
    }
    if (file.gcount() > 0) {
        MD5_Update(&context, buffer, file.gcount());
    }

    unsigned char digest[MD5_DIGEST_LENGTH];
    MD5_Final(digest, &context);

    std::stringstream ss;
    for (int i = 0; i < MD5_DIGEST_LENGTH; i++) {
        ss << std::hex << std::setw(2) << std::setfill('0')
           << static_cast<int>(digest[i]);
    }
    
    return ss.str();
}
