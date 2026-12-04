#include <atomic>
#include <sys/stat.h>

#include "ESScreensaver.h"
#include "DisplayMetal.h"
#include "client.h"
#include "client_mac.h"
#include <GLUT/glut.h>
#include <OpenGL/OpenGL.h>

CElectricSheep_Mac gClient;

CFBundleRef CopyDLBundle_ex(void)
{

    CFBundleRef bundle = NULL;
    Dl_info info;

    if (dladdr((const void*)__func__, &info))
    {

        const char* bundle_path = dirname((char*)info.dli_fname);

        do
        {
            if (bundle != NULL)
            {
                CFRelease(bundle);
                bundle = NULL;
            }

            CFURLRef bundleURL = CFURLCreateFromFileSystemRepresentation(
                kCFAllocatorDefault, (UInt8*)bundle_path,
                (CFIndex)strlen(bundle_path), true);

            bundle = CFBundleCreate(kCFAllocatorDefault, bundleURL);

            CFRelease(bundleURL);

            if (bundle == NULL)
                return NULL;

            if (CFBundleGetValueForInfoDictionaryKey(
                    bundle, kCFBundleExecutableKey) != NULL)
            {
                break;
            }
            bundle_path = dirname((char*)bundle_path);
        } while (strcmp(bundle_path, "."));
    }

    return (bundle);
}

int ESScreenSaver_AddGraphicsContext(void* _glContext)
{
    return gClient.AddGraphicsContext((CGraphicsContext)_glContext);
}

void ESScreensaver_ClaimInstance(void)
{
    gClient.ClaimInstance();
}

void ESScreensaver_ReleaseInstance(void)
{
    if (gClient.HoldsInstanceLock())
        g_Log->Info("Releasing the instance lock");
    gClient.ReleaseLockFile();
}

bool ESScreensaver_DataRootRefused(void)
{
    return gClient.DataRootRefused();
}

bool ESScreensaver_IsGhostInstance(void)
{
    // Ask the lock itself, not IsMultipleInstancesMode(): that flag is also set
    // for previews and when the internet is down at startup.
    if (gClient.HoldsInstanceLock())
        return false;
    int pid = 0;
    switch (gClient.GetInstanceOwner(&pid))
    {
    case CElectricSheep_Mac::InstanceOwner::Screensaver:
        g_Log->Info("Instance lock held by screensaver process %d", pid);
        return true;
    case CElectricSheep_Mac::InstanceOwner::Gone:
        // The holder exited after our lock attempt failed. We're already set up
        // read-only; exit and let the next launch take the lock. Playing on
        // would leave a ghost that outlives System Settings (#690).
        g_Log->Info("Instance lock holder %d has exited — exiting so a fresh instance takes the lock", pid);
        return true;
    case CElectricSheep_Mac::InstanceOwner::App:
        g_Log->Info("Instance lock held by the app (pid %d) — screensaver plays offline", pid);
        return false;
    default:
        // Older holder build, or a stale file. Playing offline is the pre-#690
        // behavior; exiting here risks a black screen (#756).
        g_Log->Info("Instance lock holder unknown — screensaver plays offline");
        return false;
    }
}

// The engine's threads are up: set by ESScreensaver_Start, cleared by ESScreensaver_Deinit.
// exit() must not run while it's set, since static destructors would run under those
// threads (#918).
static std::atomic<bool> s_engineRunning{false};

bool ESScreensaver_Start(bool _bPreview, uint32 _width, uint32 _height)
{
    s_engineRunning.store(true);
#ifdef SCREEN_SAVER
    // Settings thumbnail: mark preview + offline/busy, but KEEP the instance lock.
    // Releasing it (old behavior) let a second legacyScreenSaver process take the
    // lock, keep playing after Settings closed, and made hot-corner resume mid-clip.
    if (_bPreview) {
        gClient.SetIsPreview(true);
        gClient.ForceMultipleInstancesMode(true);
    } else {
        gClient.SetIsPreview(false);
        // Only clear busy if we actually own the lock (primary process).
        if (!gClient.IsMultipleInstancesMode())
            gClient.ForceMultipleInstancesMode(false);
    }

    if (g_Player().Display() == NULL)
    {
        DisplayOutput::CDisplayMetal::SetDefaultWidthAndHeight(_width, _height);
        gClient.Startup();
        g_Player().ForceWidthAndHeight(0, _width, _height);
    }
    else if (g_Player().Stopped())
    {
        // Engine still alive (another view holds it) but paused — keep playing.
        g_Player().ResumeAfterPause();
    }
    // Do not ForceWidthAndHeight(0) on secondary starts — that would resize the
    // Settings thumbnail (often display 0) to the full-screen size.
#else
    // App path unchanged.
    gClient.SetIsPreview(_bPreview);
    
    // Force busy mode for preview to avoid network/auth activity
    // Also release the lock file so the main app can run normally
    if (_bPreview) {
        gClient.ReleaseLockFile();
        gClient.ForceMultipleInstancesMode(true);
    }
    
    if (g_Player().Display() == NULL)
    {
        DisplayOutput::CDisplayMetal::SetDefaultWidthAndHeight(_width, _height);

        gClient.Startup();
        // we should stop the player, if it is started by default, just to be
        // sure. g_Player().Stop();
    }

    g_Player().ForceWidthAndHeight(0, _width, _height);
#endif

    return true;
}

bool ESScreensaver_DoFrame(int _displayIdx)
{
    return gClient.Update(_displayIdx);
}

void ESScreensaver_SetOverlayDisplay(int _displayIdx)
{
    if (_displayIdx >= 0)
        g_Player().SetOverlayDisplayUnit((uint32_t)_displayIdx);
}

int ESScreensaver_OverlayDisplay(void)
{
    return (int)g_Player().OverlayDisplayUnit();
}

int ESScreensaver_SetRefreshRate(int _displayIdx, double _hz)
{
    auto display = std::dynamic_pointer_cast<DisplayOutput::CDisplayMetal>(
        g_Player().Display((uint32_t)_displayIdx));
    if (!display)
        return -1;
    const bool changed = display->RefreshRateHz() != _hz;
    display->SetRefreshRateHz(_hz);
    return changed ? 1 : 0;
}

void ESScreensaver_Stop(void) { g_Player().Stop(); }

void ESScreensaver_Resume(void) { g_Player().ResumeAfterPause(); }

bool ESScreensaver_Stopped(void) { return g_Player().Stopped(); }

void ESScreensaver_ForceWidthAndHeight(uint32 _width, uint32 _height)
{
    g_Player().ForceWidthAndHeight(0, _width, _height);
}

void ESScreensaver_SetDisplaySize(int _displayIdx, uint32 _width, uint32 _height)
{
    if (_displayIdx < 0)
        return;
    g_Log->Info("Saver display %d: player size set to %ux%u (#235)", _displayIdx, _width, _height);
    g_Player().ForceWidthAndHeight((uint32_t)_displayIdx, _width, _height);
}

void ESScreensaver_SetVideoRotation(uint32 _degrees)
{
    g_Player().SetVideoRotation(0, _degrees);
}

void ESScreensaver_Deinit(void)
{
    if (s_engineRunning.exchange(false))
        gClient.Shutdown();
}

bool ESScreensaver_EngineRunning(void) { return s_engineRunning.load(); }

void ESScreensaver_AppendKeyEvent(DisplayOutput::CKeyEvent::eKeyCode keyCode)
{
    using namespace DisplayOutput;

    if (g_Player().Display() != NULL)
    {
        spCKeyEvent spEvent = std::make_shared<CKeyEvent>();
        spEvent->m_bPressed = true;
        spEvent->m_Code = keyCode;

        g_Player().Display()->AppendEvent(spEvent);
    }
}

CFStringRef ESScreensaver_GetVersion(void)
{
    return gClient.GetBundleVersion();
}

//void ESScreensaver_InitClientStorage(void) { gClient.SetUpConfig(); }

CFStringRef ESScreensaver_CopyGetRoot(void)
{
    std::string root = g_Settings()->Get("settings.content.sheepdir",
                                         g_Settings()->Root() + "content");

    if (root.empty())
    {
        root = g_Settings()->Root() + "content";
        g_Settings()->Set("settings.content.sheepdir", root);
    }

    return CFStringCreateWithCString(NULL, root.c_str(), kCFStringEncodingUTF8);
}

CFStringRef ESScreensaver_CopyGetStringSetting(const char* url,
                                               std::string_view defval)
{
    std::string val = g_Settings()->Get(std::string(url), std::string(defval));

    return CFStringCreateWithCString(NULL, val.c_str(), kCFStringEncodingUTF8);
}

SInt32 ESScreensaver_GetIntSetting(const char* url, const SInt32 defval)
{
    return g_Settings()->Get(std::string(url), defval);
}

bool ESScreensaver_GetBoolSetting(const char* url, const bool defval)
{
    return g_Settings()->Get(std::string(url), (bool)defval);
}

double ESScreensaver_GetDoubleSetting(const char* url, const double defval)
{
    return g_Settings()->Get(std::string(url), defval);
}

void ESScreensaver_SetStringSetting(const char* url, const char* val)
{
    g_Settings()->Set(std::string(url), std::string(val));
}

void ESScreensaver_SetIntSetting(const char* url, const SInt32 val)
{
    g_Settings()->Set(std::string(url), val);
}

void ESScreensaver_SetBoolSetting(const char* url, const bool val)
{
    g_Settings()->Set(std::string(url), val);
}

void ESScreensaver_SetDoubleSetting(const char* url, const double val)
{
    g_Settings()->Set(std::string(url), val);
}

/*void ESScreensaver_DeinitClientStorage(void)
{
    g_Settings()->Storage()->Commit();
}*/

void ESScreensaver_SetIsFullScreen(bool _bFullScreen)
{
    gClient.SetIsFullScreen(_bFullScreen);
}

#include <boost/filesystem.hpp>
using namespace boost::filesystem;

static uint64 GetFlockSizeBytes(const std::string& path, int sheeptype)
{
    std::string mp4path(path);

    if (mp4path.substr(mp4path.size() - 1, 1) != "/")
        mp4path += "/";
    uint64 retval = 0;

    try
    {
        boost::filesystem::path p(mp4path.c_str());

        directory_iterator end_itr; // default construction yields past-the-end
        for (directory_iterator itr(p); itr != end_itr; ++itr)
        {
            if (!is_directory(itr->status()))
            {
                std::string fname(itr->path().filename().string());

                std::string ext(itr->path().extension().string());

                if (ext == std::string(".mp4"))
                {
                    int generation;
                    int id;
                    int first;
                    int last;
                    struct stat sbuf;

                    if (stat((mp4path + "/" + fname).c_str(), &sbuf) == 0)
                        retval += (uint64)sbuf.st_size;
                }
            }
            else
                retval += GetFlockSizeBytes(itr->path().string(), sheeptype);
        }
    }
    catch (boost::filesystem::filesystem_error& err)
    {
        g_Log->Error("Path enumeration threw error: %s", err.what());
        return 0;
    }
    return retval;
}

size_t ESScreensaver_GetFlockSizeMBs(const char* mp4path, int sheeptype)
{
    return GetFlockSizeBytes(mp4path, sheeptype) / 1024 / 1024;
}

// Update availability state - set from Objective-C code
static bool g_updateAvailable = false;

void ESScreensaver_SetUpdateAvailable(bool available)
{
    g_updateAvailable = available;
}

bool ESScreensaver_IsUpdateAvailable(void)
{
    return g_updateAvailable;
}
