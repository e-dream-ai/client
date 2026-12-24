#ifndef CLIENT_LINUX_H_INCLUDED
#define CLIENT_LINUX_H_INCLUDED

#ifdef WIN32
#error This file is not supposed to be used for this platform...
#endif

#include "DisplayVulkan.h"
#include "Exception.h"
#include "FirstTimeSetupVulkan.h"
#include "SettingsDialogVulkan.h"
#include "Log.h"
#include "MathBase.h"
#include "PlatformUtils.h"
#include "Player.h"
#include "Settings.h"
#include "SimplePlaylist.h"
#include "ThemeLinux.h"
#include "Timer.h"
#include "base.h"
#include "storage.h"
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/prctl.h>
#include <unistd.h>

/*
        CElectricSheep_Linux().
        Linux specific client code.
*/
class CElectricSheep_Linux : public CElectricSheep
{
    /*	std::vector<uint32_t> m_glContextList;*/

    // Set by the test-only "quit" remote-control command (client#733), which arrives on a
    // network thread. HandleEvents acts on it on the main thread, the same way Ctrl+Q does.
    static inline std::atomic<bool> s_quitRequested{false};
    static void QuitFromRemoteControl() { s_quitRequested = true; }

    // The instance lock: <data folder>/lock, held while this copy runs (#902, as on the
    // Mac). A second copy finds it taken and runs offline in busy mode, instead of
    // sharing the content folder and the settings with the first.
    int m_LockFile = -1;
    std::string m_LockUnavailable;  // why there's no lock file, for the log; empty if there is

    // True if this copy may run as the only one: it holds the lock, or the lock can't be
    // made at all (a full disk or a read-only folder), when nobody else can hold it
    // either (#903). False if another copy holds it.
    bool TakeInstanceLock()
    {
        const std::string lockfile = m_AppData + "lock";
        // Close-on-exec: the shell that relaunches after a content folder move must not
        // inherit it, or the new copy would find the lock taken.
        m_LockFile = open(lockfile.c_str(), O_WRONLY | O_CREAT | O_CLOEXEC, 0600);
        if (m_LockFile < 0)
        {
            m_LockUnavailable = "Can't create the instance lock " + lockfile + " (" +
                                strerror(errno) + "); running without it";
            return true;
        }
        if (flock(m_LockFile, LOCK_EX | LOCK_NB) != 0)
        {
            const int error = errno;
            close(m_LockFile);
            m_LockFile = -1;
            if (error == EWOULDBLOCK)
                return false;  // another copy holds it
            m_LockUnavailable = "Can't lock " + lockfile + " (" + strerror(error) +
                                "); running without it";
            return true;
        }
        return true;
    }

  public:
    CElectricSheep_Linux() : CElectricSheep()
    {
        printf("CElectricSheep_Linux()\n");
    }

    //
    virtual std::string ClientMode() const override
    {
        if (DisplayOutput::CDisplayVulkan::WantsWaylandLayerShell())
            return "wallpaper";
        return CElectricSheep::ClientMode();
    }

    virtual bool Startup()
    {
        using namespace DisplayOutput;

        printf("Startup()\n");

        ThemeLinux::Start();

        // Stage keeps its own folder so prod and stage state don't collide.
#ifdef STAGE
        m_AppData = HomeFolder() + "/.config/infinidream-stage/";
#else
        m_AppData = HomeFolder() + "/.config/infinidream/";
#endif
        ApplyDataDirOverride();
        m_WorkingDir = PlatformUtils::GetWorkingDir();

        // Test runs only: let the test harness that started us, and the debugger it
        // starts, read our stacks when we hang. Ubuntu's ptrace_scope=1 lets only a
        // process's ancestors attach otherwise, and the debugger is a sibling.
        if (!PlatformUtils::GetDataDirOverride().empty())
            prctl(PR_SET_PTRACER, static_cast<unsigned long>(getppid()), 0, 0, 0);

        // On a clean install the data folder doesn't exist yet: make it, so the first
        // copy takes the lock too.
        std::error_code ec;
        std::filesystem::create_directories(m_AppData, ec);
        m_MultipleInstancesMode = !TakeInstanceLock();

        // Another copy holds the lock: read-only settings, and a log of its own.
        InitStorage(m_MultipleInstancesMode);
        AttachLog();
        g_Log->Info("Data folder: %s", m_AppData.c_str());
        if (!m_LockUnavailable.empty())
            g_Log->Warning("%s", m_LockUnavailable.c_str());
        if (m_MultipleInstancesMode)
            g_Log->Info("Another copy is running (it holds %slock): running offline",
                        m_AppData.c_str());

        g_Log->Info("Working dir: %s", m_WorkingDir.c_str());

        //	Run gui.

        // Start windowed by default; --fullscreen (m_StartFullscreen) opts into
        // fullscreen at launch. F toggles at runtime; ESC exits fullscreen.
        g_Player().Fullscreen(m_StartFullscreen);

        if (g_Player().AddDisplay(g_Settings()->Get("settings.player.screen", 0), nullptr) == -1 &&
            DisplayOutput::CDisplayVulkan::WantsWaylandLayerShell())
        {
            g_Log->Error("Layer-shell mode startup failed: no display could be created");
            return false;
        }

        // if( true )
        {
            g_Log->Info("Running config...");
            // g_Settings()->Storage()->ConfigUI( m_WorkingDir +
            // "Scripts/config.lua"
            // );
        }

        FirstTimeSetupVulkan_Register();
        SettingsDialogVulkan_Register();
        ESSetQuitCallback(QuitFromRemoteControl);

        if (CElectricSheep::Startup() == false)
            return false;

        //	Start downloader.	This should be moved to client.h!
        // g_Log->Info( "Starting downloader..." );
        // g_ContentDownloader().Startup( false /*m_ScrMode == ePreview*/ );
        // //	Removed for 2.7b11...

        return true;
    }

    virtual bool HandleOneEvent(DisplayOutput::spCEvent& spEvent) override
    {
        if (spEvent->Type() != DisplayOutput::CEvent::Event_KEY)
            return false;

        auto spKey = std::static_pointer_cast<DisplayOutput::CKeyEvent>(spEvent);
        if (!spKey->m_bPressed)
            return true; // swallow all key releases

        // Wizard/settings have already consumed this via FeedKey; block game bindings while up.
        if (FirstTimeSetupVulkan_IsWizardVisible())
            return true;
        if (SettingsDialogVulkan_IsVisible())
            return true;

        switch (spKey->m_Code)
        {
        // Linux-only: ESC exits fullscreen back to windowed (never quits).
        case DisplayOutput::CKeyEvent::KEY_Esc:
        {
            auto spDisp = g_Player().Display();
            if (spDisp && spDisp->IsFullscreen())
            {
                auto spVk = std::dynamic_pointer_cast<DisplayOutput::CDisplayVulkan>(spDisp);
                if (spVk) spVk->ToggleFullscreen(); // fullscreen -> windowed
                RestartCursorIdleTimer();
            }
            return true;
        }

        // Linux-only: Ctrl+Q quits.
        case DisplayOutput::CKeyEvent::KEY_Q:
            if (spKey->m_bCtrl)
            {
                g_Log->Info("Ctrl+Q: closing the window");
                if (auto spDisp = g_Player().Display())
                    spDisp->Close();
                return true;
            }
            CElectricSheep::HandleOneEvent(spEvent);
            return true;

        // Control-F toggles fullscreen, as on Windows. Plain F does nothing.
        case DisplayOutput::CKeyEvent::KEY_F:
        {
            if (!spKey->m_bCtrl)
                return true;
            auto spDisp = std::dynamic_pointer_cast<DisplayOutput::CDisplayVulkan>(
                g_Player().Display());
            if (spDisp) spDisp->ToggleFullscreen();
            RestartCursorIdleTimer();
            return true;
        }

        // Linux-only: HUD overlays
        case DisplayOutput::CKeyEvent::KEY_F1:
            m_F1F4Timer.Reset();
            m_HudManager->Toggle("helpmessage");
            return true;
        case DisplayOutput::CKeyEvent::KEY_F2:
            m_F1F4Timer.Reset();
            m_HudManager->Toggle("dreamstats");
            return true;
        case DisplayOutput::CKeyEvent::KEY_F3:
            m_F1F4Timer.Reset();
            m_HudManager->Toggle("renderstats");
            return true;
        case DisplayOutput::CKeyEvent::KEY_F4:
            m_F1F4Timer.Reset();
            m_HudManager->Toggle("displaystats");
            return true;

        // Linux-only: Ctrl+R opens the remote-control page in a browser
        case DisplayOutput::CKeyEvent::KEY_R:
            if (spKey->m_bCtrl) {
#ifdef STAGE
                PlatformUtils::OpenURLExternally("https://stage.infinidream.ai/rc");
#else
                PlatformUtils::OpenURLExternally("https://alpha.infinidream.ai/rc");
#endif
                return true;
            }
            CElectricSheep::HandleOneEvent(spEvent);
            return true;

        // Linux-only: Ctrl+B opens the playlists page in a browser
        case DisplayOutput::CKeyEvent::KEY_B:
            if (spKey->m_bCtrl) {
#ifdef STAGE
                PlatformUtils::OpenURLExternally("https://stage.infinidream.ai/playlists");
#else
                PlatformUtils::OpenURLExternally("https://alpha.infinidream.ai/playlists");
#endif
                return true;
            }
            CElectricSheep::HandleOneEvent(spEvent);
            return true;

        // Linux-only: Ctrl+, opens the settings dialog (matches Mac/Windows).
        case DisplayOutput::CKeyEvent::KEY_Comma:
            if (spKey->m_bCtrl) { ESShowPreferences(); return true; }
            CElectricSheep::HandleOneEvent(spEvent);
            return true;

        // Delegate everything else silently to parent
        default:
            CElectricSheep::HandleOneEvent(spEvent);
            return true;
        }
    }

    virtual bool HandleEvents()
    {
        DisplayOutput::spCDisplayOutput spDisplay = g_Player().Display();

        //	Handle events.
        DisplayOutput::spCEvent spEvent;
        while (spDisplay->GetEvent(spEvent))
        {
            if (HandleOneEvent(spEvent) == false)
            {
                if (CElectricSheep::HandleOneEvent(spEvent) == false)
                    return false;
            }
        }

        ProcessCommandQueue();

        if (s_quitRequested.exchange(false))
            spDisplay->Close();
        return true;
    }

    //
    bool Update()
    {
        using namespace DisplayOutput;

        g_Player().BeginFrameUpdate();
        if (!DoRealFrameUpdate(0))
            return false;
        g_Player().EndFrameUpdate();

        HandleEvents();

        return true;
    }

    //
    virtual void Shutdown()
    {
        try
        {
            printf("CElectricSheep_Linux::Shutdown()\n");
            CElectricSheep::Shutdown();
            if (m_LockFile >= 0)
            {
                close(m_LockFile);
                m_LockFile = -1;
            }
        }
        catch (Base::CException& _e)
        {
            _e.ReportCatch();
        }
    }

    /* gf: try
    void AddGLContext( uint32_t _glContext )
    {
            if ( g_Player().Display() == NULL )
            {
                    m_glContextList.push_back( _glContext );
            }
            else
            {
                    g_Player().AddDisplay( _glContext );
            }
            } */

};

#endif // CLIENT_H_INCLUDED
