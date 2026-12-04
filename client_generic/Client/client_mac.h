#ifndef CLIENT_MAC_H_INCLUDED
#define CLIENT_MAC_H_INCLUDED

#ifndef MAC
#error This file is not supposed to be used for this platform...
#endif

#include <string>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <pwd.h>
#include <sys/stat.h>
#include <unistd.h>
#include <ApplicationServices/ApplicationServices.h>
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/ps/IOPSKeys.h>
#include <IOKit/ps/IOPowerSources.h>
#include <SystemConfiguration/SystemConfiguration.h>

#include "Exception.h"
#include "Log.h"
#include "MathBase.h"
#include "Player.h"
#include "Settings.h"
#include "SimplePlaylist.h"
#include "Timer.h"
#include "base.h"
#include "storage.h"
#include "dlfcn.h"
#include "libgen.h"
#include "ServerConfig.h"

#include "../MacBuild/ESScreensaver.h"

#include "proximus.h"

/*
        CElectricSheep_Mac().
        Mac specific client code.
*/
class CElectricSheep_Mac : public CElectricSheep
{
    std::vector<CGraphicsContext> m_graphicsContextList;
    UInt8 m_proxyHost[256];
    UInt8 m_proxyUser[32];
    UInt8 m_proxyPass[32];
    Boolean m_proxyEnabled;
    std::string m_verStr;
    int m_lckFile;
    std::string m_LockUnavailable;  // why there's no lock file, for the log; empty if there is
    bool m_InstanceClaimed = false;
    bool m_LockReleasedByShutdown = false;
    bool m_DataRootRefused = false;  // the data folder is someone else's (#957)

  public:
    CElectricSheep_Mac() : CElectricSheep()
    {
        
        printf("CElectricSheep_Mac()\n");

        *m_proxyHost = 0;
        *m_proxyUser = 0;
        *m_proxyPass = 0;

        m_lckFile = -1;

        FSRef foundRef;

        UInt8 path[1024];

        OSErr err = FSFindFolder(kUserDomain, kDomainLibraryFolderType, false,
                                 &foundRef);

        if (err == noErr)
        {
            CFURLRef appSupportURL =
                CFURLCreateFromFSRef(kCFAllocatorDefault, &foundRef);
            if (appSupportURL != NULL)
            {
                if (CFURLGetFileSystemRepresentation(appSupportURL, true, path,
                                                     sizeof(path) - 1))
                {
#ifdef STAGE
                    m_AppData = ChooseDataRoot("infinidream.ai-stage");
#else
                    m_AppData = ChooseDataRoot("infinidream.ai");
#endif


#ifndef SCREEN_SAVER
                    //m_AppData += "/Containers/com.apple.ScreenSaver.Engine.legacyScreenSaver/Data/Library";
#endif
                    //m_AppData += "/Application Support/infinidream.ai/";
                }

                CFRelease(appSupportURL);
            }
        }

        CFBundleRef bundle = CopyDLBundle_ex();

        if (bundle != NULL)
        {
            CFURLRef resourcesURL = CFBundleCopyResourcesDirectoryURL(bundle);

            if (resourcesURL != NULL)
            {
                if (CFURLGetFileSystemRepresentation(resourcesURL, true, path,
                                                     sizeof(path) - 1))
                {
                    m_WorkingDir = (char*)path;

                    m_WorkingDir += "/";
                }

                CFRelease(resourcesURL);
            }

            CFStringRef cfver =
                (CFStringRef)CFBundleGetValueForInfoDictionaryKey(
                    bundle, CFSTR("CFBundleShortVersionString"));

            char verstr[64];

            verstr[0] = '\0';

            CFStringGetCString(cfver, verstr, sizeof(verstr) - 1,
                               kCFStringEncodingASCII);

            m_verStr.assign(verstr);

            CFRelease(bundle);
        }

        ApplyDataDirOverride();
        // Tests of the folder choice (#902) set INFINIDREAM_SHARED_DIR, and still set
        // INFINIDREAM_DATA_DIR for its other test-run effects; the choice wins.
        if (const char* shared = std::getenv("INFINIDREAM_SHARED_DIR"); shared && *shared)
        {
#ifdef STAGE
            m_AppData = ChooseDataRoot("infinidream.ai-stage");
#else
            m_AppData = ChooseDataRoot("infinidream.ai");
#endif
        }

#ifdef SCREEN_SAVER
        // The saver bundle is loaded by processes that never draw (System
        // Settings loads it while listing screensavers). Taking the lock here let
        // such a process hold it while the real thumbnail renderers exited one
        // after another as "ghosts" — the flashing thumbnail. So the saver takes
        // the lock in ClaimInstance(), from startAnimation. Until then settings
        // are read-only (initWithFrame reads a few) and the log isn't attached.
        RefuseDataRootIfNotOurs();
        InitStorage(true);
#else
        ClaimInstance();
#endif

        GetClientProxy();
    }

    // Take the instance lock (or find it taken), then set up storage and the log
    // to match: the main log for the holder, a per-PID log otherwise. Runs once.
    void ClaimInstance()
    {
        if (m_InstanceClaimed)
            return;
        m_InstanceClaimed = true;

        // On a clean install the data dir doesn't exist yet; create it so the
        // first launch takes the lock too (otherwise a screensaver starting
        // later becomes the primary instance alongside us).
        std::error_code ec;
        std::filesystem::create_directories(m_AppData, ec);
        // Checked once the folder exists, so one somebody else made just now counts too.
        if (RefuseDataRootIfNotOurs()) {
            m_MultipleInstancesMode = true;
            InitStorage(true);
            return;
        }
        MakeDataRootPrivate();

        if (std::filesystem::exists(m_AppData)) {
            // check the exclusive file lock to see if we are running alone...
            m_MultipleInstancesMode = !TakeInstanceLock();
        } else {
            m_MultipleInstancesMode = false;
        }

        // Make sure we are in read only mode in that case !
        InitStorage(m_MultipleInstancesMode);

        AttachLog();
        g_Log->Info("Data folder: %s", m_AppData.c_str());
        if (!m_LockUnavailable.empty())
            g_Log->Warning("%s", m_LockUnavailable.c_str());
    }

    // The screensaver found its data folder to be someone else's and must not play.
    bool DataRootRefused() const { return m_DataRootRefused; }

    virtual ~CElectricSheep_Mac() {}

    // The screensaver bundle is built with SCREEN_SAVER; the app without (#907).
    std::string ClientMode() const override
    {
#ifdef SCREEN_SAVER
        return "screensaver";
#else
        return "app";
#endif
    }

  private:
    // Try to take the exclusive instance lock; true if we now hold it.
    bool TakeInstanceLock()
    {
        const std::string lockfile = m_AppData + "lock";
        m_lckFile =
            open(lockfile.c_str(), O_WRONLY + O_EXLOCK + O_NONBLOCK + O_CREAT,
                 S_IWUSR + S_IWGRP + S_IWOTH);
        if (m_lckFile < 0) {
            if (errno == EWOULDBLOCK || errno == EAGAIN)
                return false;  // another instance holds it
            // The file couldn't be made at all: a full disk or a read-only folder.
            // Then nobody else can hold it either, so run as the only instance
            // rather than as an offline second one, which also left the client deaf
            // to the server, e.g. to quit (#903). Its writes fail and are logged.
            fprintf(stderr, "Can't create the instance lock %s (%s); running without it\n",
                    lockfile.c_str(), strerror(errno));
            m_LockUnavailable = std::string("Can't create the instance lock ") + lockfile +
                                " (" + strerror(errno) + "); running without it";
            return true;
        }
        WriteInstanceOwner();
        // Older clients called it .instance-lock; nothing uses that file now.
        unlink((m_AppData + ".instance-lock").c_str());
        return true;
    }

    // The data folder under /Users/Shared (#902). The first user keeps
    // <base>/; any other user gets <base>-<username>/, a sibling, since nobody
    // else can create anything inside a folder its owner made. In order:
    //   1. <base>-<me>/ if it exists, so a second user stays put even if the
    //      first one's folder goes away;
    //   2. <base>/ if it doesn't exist or is mine;
    //   3. <base>-<me>/ otherwise.
    // The app and the screensaver run as the same user, so they agree.
    // INFINIDREAM_SHARED_DIR replaces /Users/Shared, for tests.
    static std::string ChooseDataRoot(const std::string& base)
    {
        const char* sharedOverride = std::getenv("INFINIDREAM_SHARED_DIR");
        std::string shared = (sharedOverride && *sharedOverride) ? sharedOverride : "/Users/Shared";
        if (shared.back() != '/')
            shared += '/';

        const uid_t me = getuid();
        std::string user;
        if (const passwd* pw = getpwuid(me))
            user = pw->pw_name;
        // A user named "stage..." would land on the stage folders; use the uid.
        if (user.empty() || user.rfind("stage", 0) == 0)
            user = std::to_string(me);

        const std::string common = shared + base;
        const std::string mine = common + "-" + user;
        struct stat info;
        if (stat(mine.c_str(), &info) == 0 && S_ISDIR(info.st_mode))
            return mine + "/";
        if (stat(common.c_str(), &info) != 0 || info.st_uid == me)
            return common + "/";
        return mine + "/";
    }

    // Whether somebody else made the data folder, or the link that stands for it, and if
    // so who. False when it's ours or isn't there yet. /Users/Shared is
    // open to every user, so anyone can make a folder with our name before we do.
    static bool OwnedByAnother(const std::string& folder, uid_t* owner)
    {
        std::string path = folder;
        while (path.size() > 1 && path.back() == '/')
            path.pop_back();  // or lstat would follow a link
        const uid_t me = getuid();
        struct stat link, target;
        if (lstat(path.c_str(), &link) != 0)
            return false;
        *owner = link.st_uid;
        if (link.st_uid != me)
            return true;
        if (stat(path.c_str(), &target) != 0)
            return false;  // our own dangling link: nothing to read, and creating it fails
        *owner = target.st_uid;
        return target.st_uid != me;
    }

    // Never use a data folder another user owns (#957): they could read the session we
    // would save there, and whatever settings.json they left in it would steer us, e.g.
    // to their own server. The app says so and quits. The screensaver can't quit, as
    // System Settings loads it too: it reads its settings from a folder nobody can make,
    // so it has none, and stays black (startAnimation asks DataRootRefused).
    bool RefuseDataRootIfNotOurs()
    {
        if (m_DataRootRefused)
            return true;
        uid_t owner = 0;
        if (!OwnedByAnother(m_AppData, &owner))
            return false;

        std::string folder = m_AppData;
        while (folder.size() > 1 && folder.back() == '/')
            folder.pop_back();
        const passwd* pw = getpwuid(owner);
        const std::string who = pw ? pw->pw_name : "user " + std::to_string(owner);
        const std::string message =
            folder + " belongs to another user (" + who + "). Ask them or an administrator "
            "to remove it, then open infinidream again.";
        fprintf(stderr, "Can't use the data folder: %s\n", message.c_str());
        m_DataRootRefused = true;
#ifdef SCREEN_SAVER
        m_AppData = "/var/empty/infinidream.ai/";
        return true;
#else
        // Not in a test run, where nobody is there to answer.
        if (PlatformUtils::GetDataDirOverride().empty())
        {
            CFStringRef text =
                CFStringCreateWithCString(kCFAllocatorDefault, message.c_str(), kCFStringEncodingUTF8);
            CFUserNotificationDisplayAlert(0, kCFUserNotificationStopAlertLevel, NULL, NULL, NULL,
                                           CFSTR("infinidream can't use its data folder"), text,
                                           CFSTR("Quit"), NULL, NULL, NULL);
            if (text)
                CFRelease(text);
        }
        exit(EXIT_FAILURE);
#endif
    }

    // Only its owner can read the data folder: it holds the signed-in session.
    // Folders made before #902 are 755, so this tightens them at launch too.
    void MakeDataRootPrivate()
    {
        struct stat info;
        if (stat(m_AppData.c_str(), &info) == 0 && info.st_uid == getuid() &&
            (info.st_mode & 0777) != 0700)
            chmod(m_AppData.c_str(), 0700);
    }

    // Record our PID and kind next to the lock so a secondary screensaver can
    // tell whether the holder is the app (play offline) or another screensaver
    // process (a Settings ghost, exit). The lock file itself is created
    // write-only, so it can't carry this.
    void WriteInstanceOwner()
    {
        const std::string path = m_AppData + ".instance-owner";
        const int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666);
        if (fd < 0)
            return;
        fchmod(fd, 0666);
#ifdef SCREEN_SAVER
        dprintf(fd, "%d saver\n", (int)getpid());
#else
        dprintf(fd, "%d app\n", (int)getpid());
#endif
        close(fd);
    }

  public:

    CFStringRef GetBundleVersion()
    {
        CFBundleRef bundle = CopyDLBundle_ex();

        if (bundle == NULL)
            return NULL;

        CFStringRef verStr = (CFStringRef)CFBundleGetValueForInfoDictionaryKey(
            bundle, CFSTR("CFBundleShortVersionString"));

        CFRelease(bundle);

        return (CFStringRef)verStr;
    }

    void GetClientProxy(void)
    {
        // Keep the string alive: getDreamServer() returns by value, so taking c_str() of the
        // temporary left a dangling pointer (found by AddressSanitizer, client#733).
        const std::string server = ServerConfig::ServerConfigManager::getInstance().getDreamServer();
        const UInt8* dreamServer = reinterpret_cast<const UInt8*>(server.c_str());

        m_proxyEnabled = get_proxy_for_server105(dreamServer,
            m_proxyHost, sizeof(m_proxyHost) - 1, m_proxyUser,
            sizeof(m_proxyUser) - 1, m_proxyPass, sizeof(m_proxyPass) - 1);
    }

    int AddGraphicsContext(CGraphicsContext _context)
    {
        if (g_Player().Display() == NULL)
        {
            m_graphicsContextList.push_back(_context);
            return (int)m_graphicsContextList.size() - 1;
        }
        else
        {
#ifdef DO_THREAD_UPDATE
            std::scoped_lock lock(m_BarrierMutex);

            DestroyUpdateThreads();
#endif

            int display = g_Player().AddDisplay(0, _context);

#ifdef DO_THREAD_UPDATE
            CreateUpdateThreads();
#endif
            return display;
        }
    }

    void SetUpConfig() { InitStorage(); }
    
    // Who holds the lock, as recorded in .instance-owner by the holder.
    // Gone: the recorded holder has exited (we lost a race with its exit).
    enum class InstanceOwner { Unknown, App, Screensaver, Gone };

    bool HoldsInstanceLock() const { return m_lckFile >= 0; }

    // Reads .instance-owner. Unknown when the file is missing, malformed or
    // names this process (e.g. the holder is an older build that doesn't
    // write it). Gone when the recorded process no longer exists.
    InstanceOwner GetInstanceOwner(int* _pid = nullptr) const
    {
        if (_pid)
            *_pid = 0;
        FILE* f = fopen((m_AppData + ".instance-owner").c_str(), "r");
        if (f == nullptr)
            return InstanceOwner::Unknown;
        int pid = 0;
        char kind[16] = {0};
        const int n = fscanf(f, "%d %15s", &pid, kind);
        fclose(f);
        if (n != 2 || pid <= 0 || pid == getpid())
            return InstanceOwner::Unknown;
        if (_pid)
            *_pid = pid;
        if (kill(pid, 0) != 0 && errno != EPERM)
            return InstanceOwner::Gone;
        if (strcmp(kind, "saver") == 0)
            return InstanceOwner::Screensaver;
        if (strcmp(kind, "app") == 0)
            return InstanceOwner::App;
        return InstanceOwner::Unknown;
    }

    void ReleaseLockFile() {
        if (m_lckFile >= 0) {
            close(m_lckFile);
            m_lckFile = -1;
        }
    }

    //
    virtual bool Startup()
    {
        using namespace DisplayOutput;

        printf("Startup()\n");

        // Shutdown() gave the lock up; an in-process restart (e.g. after
        // first-time setup) must take it back, or the next screensaver
        // becomes a second primary instance.
        if (m_LockReleasedByShutdown) {
            m_LockReleasedByShutdown = false;
            if (TakeInstanceLock()) {
                g_Log->Info("Instance lock re-taken after restart");
            } else {
                g_Log->Info("Instance lock taken by another instance during restart");
                m_MultipleInstancesMode = true;
            }
        }

        // This was determined in constructor, and we've already initialized logging
        if (m_MultipleInstancesMode) {
            g_Log->Info("⛓️‍💥⛓️‍💥⛓️‍💥 Running in busy mode ⛓️‍💥⛓️‍💥⛓️‍💥");
        }
        
        // if m_proxyHost is set, the proxy resolver found one. If not, we
        // should not override preferences.
        if (*m_proxyHost)
        {
            g_Settings()->Set("settings.content.use_proxy",
                              (bool)(m_proxyEnabled != 0));

            g_Settings()->Set("settings.content.proxy",
                              std::string((char*)m_proxyHost));

            // for now the resolver doesn't support user/password combination,
            // so we should not touch it so user can set it in prefs.
            // g_Settings()->Set( "settings.content.proxy_username",
            // std::string( (char*)m_proxyUser ) ); g_Settings()->Set(
            // "settings.content.proxy_password", std::string(
            // (char*)m_proxyPass ) );
        }

        std::string tmp = "Working dir: " + m_WorkingDir;
        g_Log->Info(tmp.c_str());

        std::vector<CGraphicsContext>::const_iterator it =
            m_graphicsContextList.begin();
        uint32_t i = 0;
        for (; it != m_graphicsContextList.end(); it++)
        {
            g_Player().AddDisplay(i++, *it);
        }

        m_graphicsContextList.clear();

        return CElectricSheep::Startup();
    }

    virtual void Shutdown()
    {
        CElectricSheep::Shutdown();

        if (m_lckFile >= 0)
        {
            close(m_lckFile);
            m_lckFile = -1;
            m_LockReleasedByShutdown = true;
        }
    }

    //
    virtual bool Update(int _displayIdx)
    {
        using namespace DisplayOutput;

        PROFILER_BEGIN("Render Frame");

        if (!CElectricSheep::Update(_displayIdx))
            return false;

        //	Update display events.
        DisplayOutput::spCDisplayOutput display =
            g_Player().Display(_displayIdx);
        if (display)
            display->Update();

        HandleEvents();

        PROFILER_END("Renderer Frame");

        return true;
    }

    virtual int GetACLineStatus()
    {
        CFTypeRef blob = IOPSCopyPowerSourcesInfo();
        CFArrayRef sources = IOPSCopyPowerSourcesList(blob);

        CFDictionaryRef pSource = NULL;

        CFIndex srcCnt = CFArrayGetCount(sources);

        if (srcCnt == 0)
        {
            CFRelease(blob);
            CFRelease(sources);
            return -1; // Could not retrieve battery information.  System may
                       // not have a battery.
        }

        bool charging = false;

        for (CFIndex i = 0; i < srcCnt; i++)
        {
            pSource = IOPSGetPowerSourceDescription(
                blob, CFArrayGetValueAtIndex(sources, i));
            CFStringRef cfStateStr = (CFStringRef)CFDictionaryGetValue(
                pSource, CFSTR(kIOPSPowerSourceStateKey));

            if (cfStateStr != NULL &&
                CFEqual(cfStateStr, CFSTR(kIOPSACPowerValue)))
            {
                charging = true;
                break;
            }
        }

        CFRelease(blob);
        CFRelease(sources);

        return (charging ? 1 : 0);
    }
};

#endif // CLIENT_H_INCLUDED
