#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <sys/types.h>
#if defined(WIN32) && !defined(_MSC_VER)
#include <dirent.h>
#endif
#include <cstring>
#if !defined(WIN32) && !defined(MAC)
#include <strings.h>
#endif
#ifdef WIN32
#include <process.h>
#include <windows.h>
#endif
#include <float.h>
#include <signal.h>

#include "client.h"

#ifdef WIN32
#include "client_win32.h"
typedef CElectricSheep_Win32 CElectricSheepClient;
#else
#ifdef MAC
#include "client_mac.h"
#include <GLUT/glut.h>
#include <OpenGL/gl.h>
typedef CElectricSheep_Mac CElectricSheepClient;
#else  // Linux
#include "client_linux.h"
typedef CElectricSheep_Linux CElectricSheepClient;
#endif
#endif

//
#ifdef WIN32
int32_t APIENTRY WinMain(HINSTANCE hInstance, HINSTANCE hPrevInstance,
                         LPSTR lpCmdLine, int nCmdShow)
{
    bool cachedOnlyMode = false; // WIN32 does not support --cached flag parsing yet
#else
#if !defined(WIN32) && !defined(MAC)
// Mesa's Intel Vulkan driver only exposes Vulkan Video when ANV_DEBUG contains
// video-decode, and reads it when a Vulkan instance is created. Must run before
// that and before any other thread starts, because setenv isn't thread-safe.
// Other drivers ignore the variable; CRendererVulkan decides whether to use it.
static void EnableIntelVulkanVideoDecode()
{
    if (getenv("INFINIDREAM_NO_HW_DECODE"))
        return;
    const char* current = getenv("ANV_DEBUG");
    if (!current || !*current)
        setenv("ANV_DEBUG", "video-decode", 1);
    else if (!strstr(current, "video-decode"))
        setenv("ANV_DEBUG", (std::string(current) + ",video-decode").c_str(), 1);
}
#endif

#if !defined(WIN32) && !defined(MAC)
static bool InfiniDreamEnvFlagEnabled(const char* value)
{
    if (!value || !*value)
        return false;
    return strcmp(value, "0") != 0 && strcasecmp(value, "false") != 0 &&
           strcasecmp(value, "no") != 0 && strcasecmp(value, "off") != 0;
}
#endif

int32_t main(int argc, char* argv[])
{
#if !defined(WIN32) && !defined(MAC)
    EnableIntelVulkanVideoDecode();
#endif
    // Parse our flags before glutInit so GLUT doesn't interfere.
    bool cachedOnlyMode = false;
    for (int i = 1; i < argc; ++i)
        if (strcmp(argv[i], "--cached") == 0) { cachedOnlyMode = true; break; }

#if !defined(MAC)  // Linux: --fullscreen starts fullscreen; default is windowed (Windows parses it in client_win32.h).
    bool startFullscreen = false;
    bool wantLayerShell = false;
    std::string waylandOutputName;
    const char *envLayer = getenv("INFINIDREAM_WLR_LAYER_SHELL");
    const char *envOutput = getenv("WLR_LAYER_SHELL_OUTPUT_NAME");
    if (InfiniDreamEnvFlagEnabled(envLayer) || (envOutput && *envOutput))
        wantLayerShell = true;
    if (envOutput && *envOutput)
        waylandOutputName = envOutput;
    for (int i = 1; i < argc; ++i)
    {
        if (strcmp(argv[i], "--fullscreen") == 0) { startFullscreen = true; continue; }
        if (strcmp(argv[i], "--wlr-layer-shell") == 0 || strcmp(argv[i], "--layer-shell") == 0 ||
            strcmp(argv[i], "--background") == 0 || strcmp(argv[i], "--wallpaper") == 0)
        {
            wantLayerShell = true;
            continue;
        }
        if (strcmp(argv[i], "--output") == 0)
        {
            if (i + 1 >= argc || !argv[i + 1][0] || argv[i + 1][0] == '-')
            {
                fprintf(stderr, "infinidream: --output requires an output name\n");
                return 2;
            }
            waylandOutputName = argv[++i];
            continue;
        }
        if (strncmp(argv[i], "--output=", 9) == 0)
        {
            if (!argv[i][9])
            {
                fprintf(stderr, "infinidream: --output requires an output name\n");
                return 2;
            }
            waylandOutputName = argv[i] + 9;
            continue;
        }
    }
#endif

#if defined(MAC) || (defined(USE_GLUT) && !defined(WIN32))
    glutInit(&argc, argv);
#endif
#endif

    //	Start log (unattached).
    g_Log->Startup();

    CElectricSheepClient client;
    client.SetCachedOnlyMode(cachedOnlyMode);
#if !defined(WIN32) && !defined(MAC)
    client.SetStartFullscreen(startFullscreen);
    if (wantLayerShell || !waylandOutputName.empty())
    {
        DisplayOutput::CDisplayVulkan::ConfigureWaylandLayerShell(true, waylandOutputName);
        client.SetStartFullscreen(false); // layer surface controls size
    }
#endif

    const bool started = client.Startup();
    if (started)
        client.Run();
    else
        g_ForceExitCode.store(1);
    if (g_Player().Display() && g_Player().Display()->ClosedWithError())
        g_ForceExitCode.store(1);

    //    g_Log->Info( "Raising access violation...\n" );
    //    asm( "movl $0, %eax" );
    //    asm( "movl $1, (%eax)" );

    //    __asm("int3");

    client.Shutdown();

#if !defined(WIN32) && !defined(MAC)
    // Linux ends here with _exit() (ForceExitProcess), as the shutdown watchdog would 200 ms
    // later: returning would run static destructors while detached threads still use those
    // objects (a TSan heap-use-after-free on the main-thread queue). In an ASan build it runs
    // the leak check first, here rather than racing the watchdog's own (#871).
    fflush(nullptr);
    ForceExitProcess(g_ForceExitCode.load());
#endif

    //g_Log->Shutdown();

    return 0;
}
