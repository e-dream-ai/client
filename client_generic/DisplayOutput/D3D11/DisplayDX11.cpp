#include "DisplayDX11.h"
#include "ClientIdentity.h"
#include "Log.h"
#include "PlatformUtils.h"
#include "Player.h"
#include "RendererDX11.h"
#include "Settings.h"
#include "base.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#if defined(WIN32) || defined(_WIN32) || defined(_WIN64)
#include <d3d11_4.h>
#include <dxgi1_3.h>
#endif

#ifdef WIN32
#include "AboutDialogWin32.h"
#include "FirstTimeSetupWin32.h"
#include "SettingsDialogWin32.h"
#include "ThemeWin32.h"
#include <dwmapi.h>
#include <ShellScalingApi.h>
#include <windowsx.h>
#pragma comment(lib, "shcore.lib")
#pragma comment(lib, "dwmapi.lib")
extern void ESShowPreferences();
typedef void (*QuitCallback_t)();
extern void ESSetQuitCallback(QuitCallback_t);
#endif

namespace DisplayOutput {

namespace {

// Every live DX11 display, so that with several (the /s saver opens one per monitor, all
// drawn in turn from one thread) only one of them waits for a vblank (issue #749).
static std::mutex g_displaysMutex;
static std::vector<CDisplayDX11*> g_displays;

#ifdef WIN32
// Shared D3D11 device/context across all DX11 windows so decoded textures
// can be rendered into multiple swapchains (one per monitor window).
static std::mutex g_sharedD3DInitMutex;
static ComPtr<ID3D11Device> g_sharedDevice;
static ComPtr<ID3D11DeviceContext> g_sharedContext;

// Timer IDs used in WndProc (also used by popup-menu helpers).
constexpr UINT_PTR kPreviewTimerId    = 1; // 500 ms one-shot for screensaver preview init
constexpr UINT_PTR kMenuLoopTimerId   = 2; // ~60 fps keep-alive while menu bar/popup is open
constexpr UINT_PTR kSizeMoveTimerId   = 3; // ~60 fps keep-alive during modal move/resize loops

enum DX11MenuCmd : UINT
{
    ID_FILE_PREFERENCES = 0xE100,
    ID_FILE_EXIT,
    ID_VIEW_FULLSCREEN,
    ID_TOOLS_REMOTE,
    ID_TOOLS_PLAYLISTS,
    ID_HELP_ONLINE,
    ID_HELP_OSD,
    ID_HELP_CHECK_UPDATES,
    ID_HELP_ABOUT,
};

static void OpenInfinidreamWebUrl(int which);
static void AppendKeyEvent(CKeyEvent::eKeyCode code, bool dedupeF1);

// The process is per-monitor DPI aware (MSVC/dpi-aware.manifest), so chrome metrics come
// from the window's own DPI; plain GetSystemMetrics reports the primary monitor's at startup.
static UINT WindowDpi(HWND hWnd)
{
    const UINT dpi = hWnd ? GetDpiForWindow(hWnd) : 0u;
    return dpi ? dpi : GetDpiForSystem();
}

static int ScaleForDpi(int px, UINT dpi)
{
    return MulDiv(px, static_cast<int>(dpi), USER_DEFAULT_SCREEN_DPI);
}

static int GetSystemTitlebarHeightPx(UINT dpi)
{
    const int caption = GetSystemMetricsForDpi(SM_CYCAPTION, dpi);
    const int frame = GetSystemMetricsForDpi(SM_CYSIZEFRAME, dpi);
    const int padded = GetSystemMetricsForDpi(SM_CXPADDEDBORDER, dpi);
    const int h = caption + frame + padded;
    return (h > 0) ? h : 0;
}

static int GetResizeBorderThicknessPx(UINT dpi)
{
    const int frame = GetSystemMetricsForDpi(SM_CXSIZEFRAME, dpi);
    const int padded = GetSystemMetricsForDpi(SM_CXPADDEDBORDER, dpi);
    const int t = frame + padded;
    return (t > 0) ? t : 1;
}

static bool PtInRectClient(const RECT& rc, const POINT& ptClient)
{
    return ptClient.x >= rc.left && ptClient.x < rc.right && ptClient.y >= rc.top && ptClient.y < rc.bottom;
}

static DWORD GetDefaultWindowedStyle(bool useCustomChrome)
{
    return useCustomChrome ? (WS_POPUP | WS_THICKFRAME | WS_SYSMENU | WS_MINIMIZEBOX | WS_MAXIMIZEBOX)
                           : WS_OVERLAPPEDWINDOW;
}

// Outer window rect for a given client rect. Custom chrome (captionless WS_THICKFRAME) has no
// non-client frame: WM_NCCALCSIZE returns 0 so the whole window is client area, and the
// resize border is hit-tested inside it. AdjustWindowRect would still add the thick-frame
// border, making the window (and client) bigger than asked for (issue #750).
static void ClientToOuterRect(RECT& rc, DWORD style, bool hasMenu, bool customChrome)
{
    if (customChrome && (style & WS_CAPTION) == 0 && !hasMenu)
        return;
    AdjustWindowRect(&rc, style, hasMenu ? TRUE : FALSE);
}

static void ComputeCaptionButtonRects(HWND hWnd, int titlebarHeightPx, RECT& outMin, RECT& outMax, RECT& outClose)
{
    RECT client{};
    GetClientRect(hWnd, &client);
    const int w = client.right - client.left;

    // Must match the DX titlebar overlay in CRendererDX11::EndFrame.
    const UINT dpi = WindowDpi(hWnd);
    const int baseW = (std::max)(GetSystemMetricsForDpi(SM_CXSIZE, dpi), ScaleForDpi(30, dpi));
    const int baseH = (std::max)(GetSystemMetricsForDpi(SM_CYSIZE, dpi), ScaleForDpi(20, dpi));
    const int btnH = (titlebarHeightPx > 0) ? titlebarHeightPx : baseH;
    // Scale width proportionally so buttons stay "Explorer-like" when titlebar height changes.
    int btnW = (baseH > 0) ? MulDiv(baseW, btnH, baseH) : baseW;
    btnW = (std::max)(btnW, (std::max)(ScaleForDpi(40, dpi), baseW));
    const int topPad = 0;

    // Right-aligned: [min][max][close]
    outClose = {w - btnW, topPad, w, topPad + btnH};
    outMax = {w - (2 * btnW), topPad, w - btnW, topPad + btnH};
    outMin = {w - (3 * btnW), topPad, w - (2 * btnW), topPad + btnH};
}

static RECT ComputeTitlebarLogoRect(int titlebarHeightPx, UINT dpi)
{
    // Must match the DX titlebar overlay's logo placement.
    const int kLogoPx = ScaleForDpi(24, dpi);
    const int kLogoPadPx = ScaleForDpi(10, dpi);
    const int h = (titlebarHeightPx > 0) ? titlebarHeightPx : kLogoPx;
    const int y = (std::max)(0, (h - kLogoPx) / 2);
    RECT r{};
    r.left = kLogoPadPx;
    r.top = y;
    r.right = kLogoPadPx + kLogoPx;
    r.bottom = y + kLogoPx;
    return r;
}

static void ComputeTitlebarLeftButtonRects(int titlebarHeightPx, UINT dpi, const RECT& logoRect,
                                           RECT& outGear, RECT& outFullscreen, RECT& outMenu)
{
    // Must match the DX titlebar overlay's left-button placement.
    const int kLogoPadPx = ScaleForDpi(10, dpi); // right padding of logo (must equal left padding)
    constexpr int kSplitterPx = 1;               // vertical separator width (hairline at any DPI)
    const int kGapPx = ScaleForDpi(8, dpi);      // gap after splitter before first button
    const int btnH = (titlebarHeightPx > 0) ? titlebarHeightPx : ScaleForDpi(24, dpi);
    // Square hit targets (width matches titlebar strip height).
    const int btnW = btnH;
    int x = logoRect.right + kLogoPadPx + kSplitterPx + kGapPx;

    outGear = {x, 0, x + btnW, btnH};
    x += btnW;
    outFullscreen = {x, 0, x + btnW, btnH};
    x += btnW;
    outMenu = {x, 0, x + btnW, btnH};
}

static void ShowSystemMenuAtScreenPoint(HWND hWnd, POINT ptScreen)
{
    if (!hWnd || !IsWindow(hWnd))
        return;
    HMENU sys = GetSystemMenu(hWnd, FALSE);
    if (!sys)
        return;

    // Required quirk: make the window foreground before TrackPopupMenu, otherwise the menu can dismiss immediately.
    SetForegroundWindow(hWnd);
    // Keep rendering during the modal menu tracking loop (TrackPopupMenuEx may not emit WM_ENTERMENULOOP reliably).
    SetTimer(hWnd, kMenuLoopTimerId, 16, nullptr);
    const UINT cmd = TrackPopupMenuEx(sys,
                                     TPM_RIGHTBUTTON | TPM_RETURNCMD | TPM_NONOTIFY,
                                     ptScreen.x, ptScreen.y,
                                     hWnd, nullptr);
    KillTimer(hWnd, kMenuLoopTimerId);
    if (cmd != 0)
        SendMessageW(hWnd, WM_SYSCOMMAND, cmd, 0);
}

static void ShowTitlebarOverflowMenu(HWND hWnd, POINT ptScreen)
{
    if (!hWnd || !IsWindow(hWnd))
        return;

    HMENU popup = CreatePopupMenu();
    if (!popup)
        return;

    AppendMenuW(popup, MF_STRING, ID_HELP_ABOUT, L"&About infinidream");
    AppendMenuW(popup, MF_STRING, ID_TOOLS_REMOTE, L"&Remote Control\tCtrl+R");
    AppendMenuW(popup, MF_STRING, ID_TOOLS_PLAYLISTS, L"&Browse Playlists\tCtrl+B");
    AppendMenuW(popup, MF_STRING, ID_HELP_ONLINE, L"&Help");
    AppendMenuW(popup, MF_STRING, ID_HELP_OSD, L"Help &Overlay\tF1");
    AppendMenuW(popup, MF_STRING, ID_VIEW_FULLSCREEN, L"&Fullscreen\tF11");

    SetForegroundWindow(hWnd);
    // Keep rendering during the modal menu tracking loop.
    SetTimer(hWnd, kMenuLoopTimerId, 16, nullptr);
    const UINT cmd = TrackPopupMenuEx(popup,
                                     TPM_RIGHTBUTTON | TPM_RETURNCMD | TPM_NONOTIFY,
                                     ptScreen.x, ptScreen.y,
                                     hWnd, nullptr);
    KillTimer(hWnd, kMenuLoopTimerId);
    DestroyMenu(popup);
    if (cmd != 0)
        SendMessageW(hWnd, WM_COMMAND, MAKEWPARAM(cmd, 0), 0);
}

static bool HandleAppCommand(HWND hWnd, CDisplayDX11* self, UINT cmd)
{
    (void)self;
    switch (cmd)
    {
    case ID_FILE_PREFERENCES:
        SettingsDialogWin32_Toggle();
        return true;
    case ID_FILE_EXIT:
        DestroyWindow(hWnd);
        return true;
    case ID_VIEW_FULLSCREEN:
        // Keep behavior consistent with the existing hotkey path.
        AppendKeyEvent(CKeyEvent::KEY_F11, false);
        return true;
    case ID_TOOLS_REMOTE:
        OpenInfinidreamWebUrl(0);
        return true;
    case ID_TOOLS_PLAYLISTS:
        OpenInfinidreamWebUrl(1);
        return true;
    case ID_HELP_ONLINE:
        OpenInfinidreamWebUrl(2);
        return true;
    case ID_HELP_OSD:
        AppendKeyEvent(CKeyEvent::KEY_F1, false);
        return true;
    case ID_HELP_CHECK_UPDATES:
        return true;
    case ID_HELP_ABOUT:
        AboutDialogWin32_RequestShow();
        return true;
    default:
        return false;
    }
}

static void OpenInfinidreamWebUrl(int which)
{
    // 0 = remote, 1 = playlists, 2 = help (matches Mac ESWindow URLs)
#ifdef STAGE
    constexpr const char* kRemote = "https://stage.infinidream.ai/rc";
    constexpr const char* kPlaylists = "https://stage.infinidream.ai/playlists";
    constexpr const char* kHelp = "https://stage.infinidream.ai/help";
#else
    constexpr const char* kRemote = "https://alpha.infinidream.ai/rc";
    constexpr const char* kPlaylists = "https://alpha.infinidream.ai/playlists";
    constexpr const char* kHelp = "https://alpha.infinidream.ai/help";
#endif
    const char* url = kRemote;
    if (which == 1)
        url = kPlaylists;
    else if (which == 2)
        url = kHelp;
    PlatformUtils::OpenURLExternally(url);
}
#endif // WIN32

#ifdef WIN32
static bool SetDwmImmersiveDarkMode(HWND hWnd, bool enabled)
{
    if (!hWnd)
        return false;
    const BOOL use = enabled ? TRUE : FALSE;

    // Windows 10 has used both 19 and 20 across builds; try both.
    const DWORD DWMWA_USE_IMMERSIVE_DARK_MODE_20 = 20;
    const DWORD DWMWA_USE_IMMERSIVE_DARK_MODE_19 = 19;

    HRESULT hr = DwmSetWindowAttribute(hWnd, DWMWA_USE_IMMERSIVE_DARK_MODE_20, &use, sizeof(use));
    if (SUCCEEDED(hr))
        return true;
    hr = DwmSetWindowAttribute(hWnd, DWMWA_USE_IMMERSIVE_DARK_MODE_19, &use, sizeof(use));
    return SUCCEEDED(hr);
}
#endif

// Avoid duplicate F1 enqueue when WM_HELP and WM_KEYDOWN arrive for the same press.
static ULONGLONG g_lastF1EnqueueTickMs = 0;
constexpr ULONGLONG kF1DuplicateWindowMs = 250;

constexpr float kTargetClientAspect16By9 = 16.0f / 9.0f;

static void AppendMouseEvent(CMouseEvent::eMouseCode code, LPARAM lParam)
{
    if (code == CMouseEvent::Mouse_MOVE)
    {
        const POINTS pt = MAKEPOINTS(lParam);
        PlatformUtils::NotifyMouseMoved(static_cast<int>(pt.x),
                                        static_cast<int>(pt.y));
    }
    auto spEvent = std::make_shared<CMouseEvent>();
    spEvent->m_Code = code;
    spEvent->m_X = MAKEPOINTS(lParam).x;
    spEvent->m_Y = MAKEPOINTS(lParam).y;
    for (uint32_t i = 0, n = g_Player().GetDisplayCount(); i < n; ++i)
    {
        if (auto spD = g_Player().Display(i))
        {
            spD->AppendEvent(spEvent);
            return;
        }
    }
}

// Multi-monitor keyboard-focus recovery (issue #617).
//
// When the dream is fullscreen (borderless) on a secondary monitor and another
// process holds the foreground, Windows stops posting input (clicks, keys) to our
// window even though it's topmost and the cursor is over it, so keyboard hotkeys
// stop working. A bare SetForegroundWindow() is silently no-op'd by Windows when
// the calling thread isn't allowed to steal foreground, so use the AttachThreadInput
// dance: attach to the current foreground thread's input queue, claim
// foreground+focus, then detach.
static void ReclaimForegroundFocus(HWND hwnd)
{
    if (!hwnd || !IsWindow(hwnd))
        return;
    const HWND fg = GetForegroundWindow();
    if (fg == hwnd)
    {
        // Already foreground; just make sure keyboard focus is on us.
        SetFocus(hwnd);
        return;
    }

    const DWORD myThread = GetCurrentThreadId();
    const DWORD fgThread = fg ? GetWindowThreadProcessId(fg, nullptr) : 0;
    const bool attach = (fgThread != 0 && fgThread != myThread);
    BOOL attached = FALSE;
    if (attach)
        attached = AttachThreadInput(myThread, fgThread, TRUE);

    BringWindowToTop(hwnd);
    SetForegroundWindow(hwnd);
    SetFocus(hwnd);

    if (attach && attached)
        AttachThreadInput(myThread, fgThread, FALSE);
}

static void LayoutFullscreenSaverWindow(HWND hwnd)
{
    if (!hwnd)
        return;

    HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi = {};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfo(mon, &mi))
        return;

    LONG_PTR ex = GetWindowLongPtr(hwnd, GWL_EXSTYLE);
    if ((ex & WS_EX_TOPMOST) == 0)
        SetWindowLongPtr(hwnd, GWL_EXSTYLE, ex | WS_EX_TOPMOST | WS_EX_APPWINDOW);

    SetWindowPos(hwnd, HWND_TOPMOST, mi.rcMonitor.left, mi.rcMonitor.top,
                 mi.rcMonitor.right - mi.rcMonitor.left,
                 mi.rcMonitor.bottom - mi.rcMonitor.top,
                 SWP_FRAMECHANGED | SWP_SHOWWINDOW | SWP_NOOWNERZORDER);
}

struct MonitorInfoByIndex
{
    uint32_t idx = 0;
    uint32_t target = 0;
    bool found = false;
    RECT rc = {};
};

static BOOL CALLBACK EnumMonitorForIndex(HMONITOR hMon, HDC, LPRECT, LPARAM lp)
{
    auto* st = reinterpret_cast<MonitorInfoByIndex*>(lp);
    if (!st)
        return TRUE;

    MONITORINFO mi = {};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfo(hMon, &mi))
        return TRUE;

    if (st->idx == st->target)
    {
        st->found = true;
        st->rc = mi.rcMonitor;
        return FALSE; // stop enumeration
    }

    st->idx++;
    return TRUE;
}

static bool GetMonitorRectByIndex(uint32_t index, RECT& outRc)
{
    MonitorInfoByIndex st;
    st.target = index;
    EnumDisplayMonitors(nullptr, nullptr, EnumMonitorForIndex, reinterpret_cast<LPARAM>(&st));
    if (!st.found)
        return false;
    outRc = st.rc;
    return true;
}

static void AppendKeyEvent(CKeyEvent::eKeyCode code, bool dedupeF1)
{
    if (code == CKeyEvent::KEY_NONE)
        return;

    if (dedupeF1 && code == CKeyEvent::KEY_F1)
    {
        const ULONGLONG now = GetTickCount64();
        if (now - g_lastF1EnqueueTickMs <= kF1DuplicateWindowMs)
            return;
        g_lastF1EnqueueTickMs = now;
    }

    auto spEvent = std::make_shared<CKeyEvent>();
    spEvent->m_bPressed = true;
    spEvent->m_Code = code;
    if (auto spD = g_Player().Display())
        spD->AppendEvent(spEvent);
}

static bool IsPreserveAspectEnabled()
{
    if (!g_Settings())
        return false;
    return g_Settings()->Get("settings.player.preserve_AR", false);
}

static LONG ClientVideoTopInsetPx(HWND hWnd)
{
    auto* dx = reinterpret_cast<CDisplayDX11*>(GetWindowLongPtr(hWnd, GWLP_USERDATA));
    if (!dx)
        return 0;
    return static_cast<LONG>(dx->GetVideoViewportTopInsetPx());
}

static void EnforceSizingAspect16By9(HWND hWnd, WPARAM edge, RECT* rc)
{
    if (!rc)
        return;

    RECT currentWindow = {};
    RECT currentClient = {};
    if (!GetWindowRect(hWnd, &currentWindow) || !GetClientRect(hWnd, &currentClient))
        return;

    const LONG frameW = (currentWindow.right - currentWindow.left) -
                        (currentClient.right - currentClient.left);
    const LONG frameH = (currentWindow.bottom - currentWindow.top) -
                        (currentClient.bottom - currentClient.top);
    if (frameW < 0 || frameH < 0)
        return;

    LONG windowW = rc->right - rc->left;
    LONG windowH = rc->bottom - rc->top;
    LONG clientW = std::max<LONG>(1, windowW - frameW);
    LONG clientH = std::max<LONG>(1, windowH - frameH);

    const LONG topReserve = ClientVideoTopInsetPx(hWnd);
    const LONG drawableH = std::max<LONG>(1, clientH - topReserve);

    auto widthDrivenDrawableH = [&](LONG w) -> LONG {
        const LONG dh = static_cast<LONG>((static_cast<double>(w) / kTargetClientAspect16By9) + 0.5);
        return std::max<LONG>(1, dh);
    };
    auto heightDrivenClientW = [&](LONG dh) -> LONG {
        const LONG w = static_cast<LONG>((static_cast<double>(dh) * kTargetClientAspect16By9) + 0.5);
        return std::max<LONG>(1, w);
    };
    auto fullClientHFromDrawable = [&](LONG dh) -> LONG { return std::max<LONG>(1, dh + topReserve); };

    LONG targetClientW = clientW;
    LONG targetClientH = clientH;
    switch (edge)
    {
    case WMSZ_LEFT:
    case WMSZ_RIGHT:
        targetClientH = fullClientHFromDrawable(widthDrivenDrawableH(clientW));
        break;
    case WMSZ_TOP:
    case WMSZ_BOTTOM:
        targetClientW = heightDrivenClientW(drawableH);
        break;
    default:
    {
        const LONG byWidthFullH = fullClientHFromDrawable(widthDrivenDrawableH(clientW));
        const LONG byHeightW = heightDrivenClientW(drawableH);
        const LONG errWidth = std::abs(byWidthFullH - clientH);
        const LONG errHeight = std::abs(byHeightW - clientW);
        if (errWidth <= errHeight)
            targetClientH = byWidthFullH;
        else
            targetClientW = byHeightW;
        break;
    }
    }

    const LONG targetWindowW = targetClientW + frameW;
    const LONG targetWindowH = targetClientH + frameH;

    switch (edge)
    {
    case WMSZ_LEFT:
        rc->left = rc->right - targetWindowW;
        rc->bottom = rc->top + targetWindowH;
        break;
    case WMSZ_RIGHT:
        rc->right = rc->left + targetWindowW;
        rc->bottom = rc->top + targetWindowH;
        break;
    case WMSZ_TOP:
        rc->top = rc->bottom - targetWindowH;
        rc->right = rc->left + targetWindowW;
        break;
    case WMSZ_BOTTOM:
        rc->bottom = rc->top + targetWindowH;
        rc->right = rc->left + targetWindowW;
        break;
    case WMSZ_TOPLEFT:
        rc->left = rc->right - targetWindowW;
        rc->top = rc->bottom - targetWindowH;
        break;
    case WMSZ_TOPRIGHT:
        rc->right = rc->left + targetWindowW;
        rc->top = rc->bottom - targetWindowH;
        break;
    case WMSZ_BOTTOMLEFT:
        rc->left = rc->right - targetWindowW;
        rc->bottom = rc->top + targetWindowH;
        break;
    case WMSZ_BOTTOMRIGHT:
        rc->right = rc->left + targetWindowW;
        rc->bottom = rc->top + targetWindowH;
        break;
    default:
        rc->right = rc->left + targetWindowW;
        rc->bottom = rc->top + targetWindowH;
        break;
    }
}

#ifdef WIN32
// The test-only "quit" remote-control command (client#733) arrives on a network thread.
// Close the first window the way Ctrl+Q does: WM_CLOSE, then WM_DESTROY ends the message loop.
static void QuitFromRemoteControl()
{
    std::lock_guard<std::mutex> lock(g_displaysMutex);
    if (!g_displays.empty())
        g_displays.front()->WindowClose();
}
#endif

} // namespace

CDisplayDX11::CDisplayDX11()
    : CDisplayOutput(), m_WindowHandle(nullptr),
      m_windowedStyle(0), m_windowedExStyle(0), m_hasWindowedRect(false),
      m_bWaitForPreviewPump(false), m_bEmbeddedSaverPreview(false),
      m_bMenuRenderInProgress(false) {
    m_windowedRect = {0, 0, 0, 0};
    g_Log->Info("CDisplayDX11()");
    {
        std::lock_guard<std::mutex> lock(g_displaysMutex);
        g_displays.push_back(this);
    }
    if (const char* dir = getenv("INFINIDREAM_TEST_SCREENSHOT_DIR"); dir && *dir)
    {
        m_screenshotDir = dir;
        g_Log->Info("CDisplayDX11: test screenshots go to %s", dir);
    }

#ifdef WIN32
    m_customTitlebarHeightPx = GetSystemTitlebarHeightPx(GetDpiForSystem());
    ESSetQuitCallback(QuitFromRemoteControl);
#endif
}

#ifdef WIN32
UINT CDisplayDX11::GetDpi() const
{
    return WindowDpi(m_WindowHandle);
}

int CDisplayDX11::GetVideoViewportTopInsetPx() const
{
    if (!m_WindowHandle || m_bFullScreen || m_bEmbeddedSaverPreview)
        return 0;

    const LONG_PTR style = GetWindowLongPtr(m_WindowHandle, GWL_STYLE);
    const bool hasNativeCaption = (style & WS_CAPTION) != 0;
    const int titlebarPx = m_customTitlebarHeightPx;
    if (hasNativeCaption || titlebarPx <= 0)
        return 0;
    RECT client{};
    if (!GetClientRect(m_WindowHandle, &client))
        return 0;
    const LONG ch = client.bottom - client.top;
    if (ch <= 0 || titlebarPx >= ch)
        return 0;
    return titlebarPx;
}
#endif

bool CDisplayDX11::EnsureWindowClassRegistered(HINSTANCE hInstance)
{
    WNDCLASSEXW wcProbe = {};
    if (GetClassInfoExW(hInstance, L"EDreamDX11Class", &wcProbe))
        return true;

    HICON appIcon = LoadIcon(hInstance, MAKEINTRESOURCE(1));
    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(WNDCLASSEXW);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInstance;
    wc.hIcon = appIcon ? appIcon : LoadIcon(NULL, IDI_APPLICATION);
    wc.hIconSm = wc.hIcon;
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.lpszClassName = L"EDreamDX11Class";

    if (RegisterClassExW(&wc))
        return true;
    return GetLastError() == ERROR_CLASS_ALREADY_EXISTS;
}

CDisplayDX11::~CDisplayDX11() {
    g_Log->Info("~CDisplayDX11()");
    {
        std::lock_guard<std::mutex> lock(g_displaysMutex);
        g_displays.erase(std::remove(g_displays.begin(), g_displays.end(), this),
                         g_displays.end());
    }
    if (m_frameLatencyWaitable)
        CloseHandle(m_frameLatencyWaitable);
}

#ifdef WIN32
void CDisplayDX11::UpdateTitlebarChromeRects(CDisplayDX11* self, HWND hWnd)
{
    if (!self || !hWnd)
        return;

    const UINT dpi = WindowDpi(hWnd);
    const int titlebarH = (self->m_customTitlebarHeightPx > 0) ? self->m_customTitlebarHeightPx
                                                               : GetSystemTitlebarHeightPx(dpi);
    RECT minRc{}, maxRc{}, closeRc{};
    ComputeCaptionButtonRects(hWnd, titlebarH, minRc, maxRc, closeRc);
    self->m_captionBtnMinRect = minRc;
    self->m_captionBtnMaxRect = maxRc;
    self->m_captionBtnCloseRect = closeRc;
    self->m_titlebarLogoRect = ComputeTitlebarLogoRect(titlebarH, dpi);
    ComputeTitlebarLeftButtonRects(titlebarH, dpi, self->m_titlebarLogoRect,
                                   self->m_titlebarGearRect, self->m_titlebarFullscreenRect, self->m_titlebarMenuRect);
    self->m_customTitlebarHeightPx = titlebarH;
}
#endif

LRESULT CALLBACK CDisplayDX11::WndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    if (msg == WM_NCCREATE)
    {
        auto* cs = reinterpret_cast<LPCREATESTRUCT>(lParam);
        if (cs && cs->lpCreateParams)
            SetWindowLongPtr(hWnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        return TRUE;
    }

    CDisplayDX11* self = reinterpret_cast<CDisplayDX11*>(GetWindowLongPtr(hWnd, GWLP_USERDATA));

#ifdef WIN32
    const int captionPressedSnapshot = (self && msg == WM_LBUTTONUP) ? self->m_captionBtnPressed : 0;

    // The user switched light/dark. Handled ahead of the dialogs' WndProc hooks, which may consume messages.
    if (msg == WM_SETTINGCHANGE && lParam &&
        wcscmp(reinterpret_cast<const wchar_t*>(lParam), L"ImmersiveColorSet") == 0)
    {
        ThemeWin32::Refresh();
        if (self)
            self->ApplyThemeToTitlebar();
    }

    // When settings (ImGui) is visible, it can consume mouse input before our titlebar WM_* cases run.
    // Pre-handle only the gear rect so it still toggles settings; other chrome uses the normal path.
    if (self && SettingsDialogWin32_IsVisible() &&
        !self->m_bFullScreen && !self->m_bEmbeddedSaverPreview && self->m_useCustomWindowChrome)
    {
        const LONG_PTR style = GetWindowLongPtr(hWnd, GWL_STYLE);
        const bool hasNativeCaption = (style & WS_CAPTION) != 0;
        if (!hasNativeCaption)
        {
            if (msg == WM_LBUTTONDOWN)
            {
                UpdateTitlebarChromeRects(self, hWnd);
                const POINT ptClient{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
                if (PtInRectClient(self->m_titlebarGearRect, ptClient))
                {
                    self->m_captionBtnPressed = 4;
                    SetCapture(hWnd);
                    return 0;
                }
            }
            else if (msg == WM_LBUTTONUP)
            {
                const int pressed = (captionPressedSnapshot != 0) ? captionPressedSnapshot : self->m_captionBtnPressed;
                if (pressed == 4)
                {
                    UpdateTitlebarChromeRects(self, hWnd);
                    const POINT ptClient{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
                    self->m_captionBtnPressed = 0;
                    if (GetCapture() == hWnd)
                        ReleaseCapture();
                    if (PtInRectClient(self->m_titlebarGearRect, ptClient))
                        SendMessageW(hWnd, WM_COMMAND, MAKEWPARAM(ID_FILE_PREFERENCES, 0), 0);
                    return 0;
                }
            }
        }
    }

    LRESULT imguiHandled = 0;
    if (SettingsDialogWin32_TryConsumeWndProc(hWnd, msg, wParam, lParam, &imguiHandled))
        return imguiHandled;
    if (AboutDialogWin32_TryConsumeWndProc(hWnd, msg, wParam, lParam, &imguiHandled))
        return imguiHandled;
    if (FirstTimeSetupWin32_TryConsumeWndProc(hWnd, msg, wParam, lParam, &imguiHandled))
        return imguiHandled;
#endif

    switch (msg)
    {
#ifdef WIN32
    case WM_NCCALCSIZE:
    {
        // Eliminate the standard non-client frame so our custom titlebar strip can sit
        // flush at the very top of the window (no tiny gap from WS_THICKFRAME).
        if (!self || self->m_bFullScreen || self->m_bEmbeddedSaverPreview || !self->m_useCustomWindowChrome)
            break;

        const LONG_PTR style = GetWindowLongPtr(hWnd, GWL_STYLE);
        const bool hasNativeCaption = (style & WS_CAPTION) != 0;
        if (hasNativeCaption)
            break;

        if (wParam)
        {
            // When maximized, keep a small inset so the window doesn't overlap the monitor edges/taskbar.
            auto* params = reinterpret_cast<NCCALCSIZE_PARAMS*>(lParam);
            if (params && IsZoomed(hWnd))
            {
                const int inset = GetResizeBorderThicknessPx(WindowDpi(hWnd));
                params->rgrc[0].left += inset;
                params->rgrc[0].top += inset;
                params->rgrc[0].right -= inset;
                params->rgrc[0].bottom -= inset;
            }
            return 0;
        }

        return 0;
    }

    case WM_NCHITTEST:
    {
        // For our captionless windowed style we must provide:
        // - resize border hit tests
        // - draggable region hit test (HTCAPTION) excluding custom caption buttons
        if (!self || self->m_bFullScreen || self->m_bEmbeddedSaverPreview)
            break;

        const LONG_PTR style = GetWindowLongPtr(hWnd, GWL_STYLE);
        const bool hasNativeCaption = (style & WS_CAPTION) != 0;
        if (hasNativeCaption || !self->m_useCustomWindowChrome)
            break;

        const POINT ptScreen{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        POINT ptClient = ptScreen;
        ScreenToClient(hWnd, &ptClient);

        RECT rc{};
        GetClientRect(hWnd, &rc);
        const int w = rc.right - rc.left;
        const int h = rc.bottom - rc.top;
        // When maximized, the client rect may already be inset via WM_NCCALCSIZE. Treat the
        // top/edges as client so caption buttons remain clickable.
        const int border = IsZoomed(hWnd) ? 0 : GetResizeBorderThicknessPx(WindowDpi(hWnd));

        const bool left = ptClient.x < border;
        const bool right = ptClient.x >= (w - border);
        const bool top = ptClient.y < border;
        const bool bottom = ptClient.y >= (h - border);

        if (top && left) return HTTOPLEFT;
        if (top && right) return HTTOPRIGHT;
        if (bottom && left) return HTBOTTOMLEFT;
        if (bottom && right) return HTBOTTOMRIGHT;
        if (left) return HTLEFT;
        if (right) return HTRIGHT;
        if (top) return HTTOP;
        if (bottom) return HTBOTTOM;

        UpdateTitlebarChromeRects(self, hWnd);
        const int titlebarH = self->m_customTitlebarHeightPx;

        if (ptClient.y >= 0 && ptClient.y < titlebarH)
        {
            if (PtInRectClient(self->m_titlebarLogoRect, ptClient) ||
                PtInRectClient(self->m_titlebarGearRect, ptClient) ||
                PtInRectClient(self->m_titlebarFullscreenRect, ptClient) ||
                PtInRectClient(self->m_titlebarMenuRect, ptClient) ||
                PtInRectClient(self->m_captionBtnMinRect, ptClient) || PtInRectClient(self->m_captionBtnMaxRect, ptClient) ||
                PtInRectClient(self->m_captionBtnCloseRect, ptClient))
                return HTCLIENT;
            return HTCAPTION;
        }

        return HTCLIENT;
    }

    case WM_SETCURSOR:
        // As the screensaver, the OS may repeatedly reset the cursor to the class cursor
        // (IDC_ARROW). Keep it hidden deterministically: a mouse move ends the saver anyway.
        // The app in fullscreen keeps the arrow, so the mouse can be found and moved to
        // another screen; the idle timer in client.h hides it after 5 s without a move,
        // through ShowCursor, and shows it again on the next move.
        if (self && self->m_bFullScreen && !self->m_bEmbeddedSaverPreview &&
            ClientIdentity::Mode() == "screensaver")
        {
            SetCursor(nullptr);
            return TRUE;
        }
        // Windowed mode: defer to DefWindowProc so it picks the right cursor based on the
        // WM_NCHITTEST result — IDC_SIZEWE / IDC_SIZENS / etc. on the resize borders.
        // Returning 0 (the default switch fall-through) leaves the arrow cursor in place
        // and the resize handles become invisible, even though clicking the border still
        // initiates the resize via DefWindowProc's WM_NCLBUTTONDOWN handling.
        return DefWindowProc(hWnd, msg, wParam, lParam);

    case WM_PAINT:
    {
        // D3D11 presents continuously; custom titlebar is drawn as a DX overlay (not GDI)
        // to avoid compositor flashing. Keep WM_PAINT lightweight.
        PAINTSTRUCT ps{};
        BeginPaint(hWnd, &ps);
        EndPaint(hWnd, &ps);
        return 0;
    }

    case WM_ERASEBKGND:
        return 1;

    case WM_COMMAND:
    {
        if (HIWORD(wParam) != 0)
            break;
        if (HandleAppCommand(hWnd, self, static_cast<UINT>(LOWORD(wParam))))
            return 0;
        break;
    }

    case WM_SYSCOMMAND:
    {
        const UINT cmd = static_cast<UINT>(wParam & 0xFFFFu);
        if (HandleAppCommand(hWnd, self, cmd))
            return 0;
        return DefWindowProc(hWnd, msg, wParam, lParam);
    }
#endif

    case WM_HELP:
        // Fallback path: some Windows setups surface F1 as help message.
        AppendKeyEvent(CKeyEvent::KEY_F1, true);
        return 0;

    case WM_USER:
        // Let the screen-saver control panel finish painting; same pattern as
        // legacy D3D9 (DisplayDX).
        SetTimer(hWnd, kPreviewTimerId, 500, NULL);
        g_Log->Info("Starting 500ms preview timer");
        return 0;

    case WM_TIMER:
        if (wParam == kPreviewTimerId)
        {
            if (self)
                self->m_bWaitForPreviewPump = false;
            KillTimer(hWnd, kPreviewTimerId);
            g_Log->Info("500ms preview timer done");
            return 0;
        }
        if (wParam == kMenuLoopTimerId || wParam == kSizeMoveTimerId)
        {
            if (self && self->m_menuLoopRenderCb && !self->m_bMenuRenderInProgress)
            {
                self->m_bMenuRenderInProgress = true;
                self->m_menuLoopRenderCb();
                self->m_bMenuRenderInProgress = false;
            }
            return 0;
        }
        break;

    case WM_ENTERSIZEMOVE:
        // Like TrackPopupMenu, DefWindowProc's modal move/resize loop runs on this thread and
        // blocks the outer Run() pump — no Present until WM_EXITSIZEMOVE. Drive frames from WM_TIMER.
        if (self && !self->m_bFullScreen && !self->m_bEmbeddedSaverPreview && self->m_menuLoopRenderCb)
        {
            ++self->m_sizeMoveNested;
            if (self->m_sizeMoveNested == 1)
                SetTimer(hWnd, kSizeMoveTimerId, 16, nullptr);
        }
        return 0;

    case WM_EXITSIZEMOVE:
        if (self && self->m_sizeMoveNested > 0)
        {
            --self->m_sizeMoveNested;
            if (self->m_sizeMoveNested == 0)
                KillTimer(hWnd, kSizeMoveTimerId);
        }
        return 0;

    case WM_ENTERMENULOOP:
        SetTimer(hWnd, kMenuLoopTimerId, 16, nullptr);
        return 0;

    case WM_EXITMENULOOP:
        KillTimer(hWnd, kMenuLoopTimerId);
        return 0;

    case WM_DISPLAYCHANGE:
        // A mode change can change the refresh rate; re-detect it on the next frame.
        if (self)
            self->m_refreshDirty = true;
        return DefWindowProc(hWnd, msg, wParam, lParam);

    case WM_SIZE:
        if (self && wParam != SIZE_MINIMIZED)
        {
            const UINT nw = static_cast<UINT>(LOWORD(lParam));
            const UINT nh = static_cast<UINT>(HIWORD(lParam));
            const uint32_t prevW = self->m_Width;
            const uint32_t prevH = self->m_Height;
            const bool clientDimsChanged =
                nw > 0 && nh > 0 && (nw != prevW || nh != prevH);
            if (nw > 0 && nh > 0)
                self->ResizeSwapChain(nw, nh);
            // Some moves (PerMonitor DPI, shell quirks) synthesize WM_SIZE even when the client
            // size is unchanged. Re-running the deferred snap then used AdjustWindowRectEx on a
            // captionless WS_POPUP frame and could grow the outer window.
            if (clientDimsChanged && wParam != SIZE_MAXIMIZED && IsPreserveAspectEnabled())
                PostMessageW(hWnd, kSettingsDialogWin32SnapAfterCloseMsg, 0, 0);
        }
        return DefWindowProc(hWnd, msg, wParam, lParam);

    case WM_SIZING:
        if (self && IsPreserveAspectEnabled())
        {
            EnforceSizingAspect16By9(hWnd, wParam, reinterpret_cast<RECT*>(lParam));
            return TRUE;
        }
        return DefWindowProc(hWnd, msg, wParam, lParam);

    case WM_DPICHANGED:
        // Moved to a monitor with a different scale, or the scale changed. Re-derive the title
        // bar from the new DPI and take the rect Windows suggests; WM_SIZE resizes the swap chain.
        // The renderer re-rasterizes HUD text and title-bar art from GetDpi() on the next frame.
        if (self && !self->m_bFullScreen && !self->m_bEmbeddedSaverPreview)
        {
            if (self->m_customTitlebarHeightPx > 0)
                self->m_customTitlebarHeightPx = GetSystemTitlebarHeightPx(HIWORD(wParam));
            if (const auto* suggested = reinterpret_cast<const RECT*>(lParam))
                SetWindowPos(hWnd, nullptr, suggested->left, suggested->top,
                             suggested->right - suggested->left, suggested->bottom - suggested->top,
                             SWP_NOZORDER | SWP_NOACTIVATE);
            UpdateTitlebarChromeRects(self, hWnd);
            return 0;
        }
        return DefWindowProc(hWnd, msg, wParam, lParam);

    case WM_GETMINMAXINFO:
        if (self && !self->m_bFullScreen && !self->m_bEmbeddedSaverPreview)
        {
            if (auto* mmi = reinterpret_cast<MINMAXINFO*>(lParam))
            {
                // Hard floor: leaves room for the custom titlebar buttons and a usable client area.
                // Without this, drag-resize can pull the window down to ~0 or negative size and
                // collapse the titlebar chrome (issue #611).
                const UINT dpi = WindowDpi(hWnd);
                const LONG minW = ScaleForDpi(480, dpi);
                const LONG minH = ScaleForDpi(320, dpi);
                mmi->ptMinTrackSize.x = (std::max)(mmi->ptMinTrackSize.x, minW);
                mmi->ptMinTrackSize.y = (std::max)(mmi->ptMinTrackSize.y, minH);
                return 0;
            }
        }
        return DefWindowProc(hWnd, msg, wParam, lParam);

    case WM_KEYDOWN: {
        // Match macOS keyDown: handle hotkeys on press, not release (WM_KEYUP felt delayed).
        // lParam bit 30: previous key state (1 = autorepeat); ignore repeats.
        if ((lParam >> 30) & 1)
            break;

        const bool ctrlDown = (GetKeyState(VK_CONTROL) & 0x8000) != 0;

#ifdef WIN32
        // While Settings or the wizard is up, keys are theirs (ImGui has already seen this
        // one). Not queued for the client either: it drops key events while they're up, but
        // it checks when it gets to the event, by which time Escape may have closed Settings,
        // and the same Escape then also left fullscreen.
        if (SettingsDialogWin32_HasPendingOrVisible() || FirstTimeSetupWin32_IsWizardVisible())
            return 0;
#endif

        if (wParam == VK_OEM_COMMA && ctrlDown)
        {
            ESShowPreferences();
            return 0;
        }

        // Match Mac menu: Command-R / Command-B (help text: Control-R / Control-B on Windows).
        if (ctrlDown && (wParam == 'R' || wParam == 'B'))
        {
            OpenInfinidreamWebUrl(wParam == 'R' ? 0 : 1);
            return 0;
        }

        // Match Mac Quit (Cmd+Q): Ctrl+Q exits (same as File → Exit).
        if (ctrlDown && wParam == 'Q')
        {
            DestroyWindow(hWnd);
            return 0;
        }

        CKeyEvent::eKeyCode code = CKeyEvent::KEY_NONE;

        switch (wParam) {
            case VK_ESCAPE: code = CKeyEvent::KEY_Esc; break;
            case VK_SPACE: code = CKeyEvent::KEY_SPACE; break;
            case VK_TAB: code = CKeyEvent::KEY_TAB; break;
            case VK_LEFT: code = CKeyEvent::KEY_LEFT; break;
            case VK_RIGHT: code = CKeyEvent::KEY_RIGHT; break;
            case VK_UP: code = CKeyEvent::KEY_UP; break;
            case VK_DOWN: code = CKeyEvent::KEY_DOWN; break;
            case VK_MENU: code = CKeyEvent::KEY_MENU; break;
            case VK_LMENU: code = CKeyEvent::KEY_LALT; break;
            case VK_CONTROL:
            case VK_LCONTROL:
            case VK_RCONTROL:
                code = CKeyEvent::KEY_CTRL;
                break;
            case VK_SHIFT:
            case VK_LSHIFT:
            case VK_RSHIFT:
                code = CKeyEvent::KEY_SHIFT;
                break;
            case VK_BACK: code = CKeyEvent::KEY_BACKSPACE; break;
            case VK_RETURN: code = CKeyEvent::KEY_ENTER; break;
            case VK_CAPITAL: code = CKeyEvent::KEY_CAPSLOCK; break;
            case VK_DELETE: code = CKeyEvent::KEY_DELETE; break;
            case VK_END: code = CKeyEvent::KEY_END; break;
            case VK_HOME: code = CKeyEvent::KEY_HOME; break;
            case VK_INSERT: code = CKeyEvent::KEY_INSERT; break;
            case VK_PRIOR: code = CKeyEvent::KEY_PAGEUP; break;
            case VK_NEXT: code = CKeyEvent::KEY_PAGEDOWN; break;
            case VK_F1: code = CKeyEvent::KEY_F1; break;
            case VK_F2: code = CKeyEvent::KEY_F2; break;
            case VK_F3: code = CKeyEvent::KEY_F3; break;
            case VK_F4: code = CKeyEvent::KEY_F4; break;
            case VK_F5: code = CKeyEvent::KEY_F5; break;
            case VK_F6: code = CKeyEvent::KEY_F6; break;
            case VK_F7: code = CKeyEvent::KEY_F7; break;
            case VK_F8: code = CKeyEvent::KEY_F8; break;
            case VK_F9: code = CKeyEvent::KEY_F9; break;
            case VK_F10: code = CKeyEvent::KEY_F10; break;
            case VK_F11: code = CKeyEvent::KEY_F11; break;
            case VK_F12: code = CKeyEvent::KEY_F12; break;
            case VK_OEM_COMMA: code = CKeyEvent::KEY_Comma; break;
            case VK_OEM_PERIOD: code = CKeyEvent::KEY_Period; break;
            default:
                if (wParam >= 'A' && wParam <= 'Z') {
                    code = static_cast<CKeyEvent::eKeyCode>(wParam);
                } else if (wParam >= '0' && wParam <= '9') {
                    code = static_cast<CKeyEvent::eKeyCode>(wParam);
                }
                break;
        }

        AppendKeyEvent(code, true);
        break;
    }

    case WM_LBUTTONUP:
    {
        // If using custom chrome, map clicks on the top-right caption button rects to actions.
        if (self && !self->m_bFullScreen && !self->m_bEmbeddedSaverPreview && self->m_useCustomWindowChrome)
        {
            const LONG_PTR style = GetWindowLongPtr(hWnd, GWL_STYLE);
            const bool hasNativeCaption = (style & WS_CAPTION) != 0;
            if (!hasNativeCaption)
            {
                UpdateTitlebarChromeRects(self, hWnd);

                const POINT ptClient{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
                const int pressed = (captionPressedSnapshot != 0) ? captionPressedSnapshot
                                                                   : self->m_captionBtnPressed;
                self->m_captionBtnPressed = 0;
                if (GetCapture() == hWnd)
                    ReleaseCapture();

                if (PtInRectClient(self->m_titlebarLogoRect, ptClient))
                {
                    // Classic behavior: system menu appears anchored under the icon,
                    // aligned to the icon's bottom-left (not the click point).
                    POINT anchorClient{self->m_titlebarLogoRect.left, self->m_titlebarLogoRect.bottom};
                    POINT anchorScreen = anchorClient;
                    ClientToScreen(hWnd, &anchorScreen);
                    ShowSystemMenuAtScreenPoint(hWnd, anchorScreen);
                    return 0;
                }

                if (PtInRectClient(self->m_titlebarGearRect, ptClient))
                {
                    if (pressed == 4)
                        SendMessageW(hWnd, WM_COMMAND, MAKEWPARAM(ID_FILE_PREFERENCES, 0), 0);
                    return 0;
                }
                if (PtInRectClient(self->m_titlebarFullscreenRect, ptClient))
                {
                    if (pressed == 5)
                        SendMessageW(hWnd, WM_COMMAND, MAKEWPARAM(ID_VIEW_FULLSCREEN, 0), 0);
                    return 0;
                }
                if (PtInRectClient(self->m_titlebarMenuRect, ptClient))
                {
                    if (pressed == 6)
                    {
                        POINT anchorClient{self->m_titlebarMenuRect.left, self->m_titlebarMenuRect.bottom};
                        POINT anchorScreen = anchorClient;
                        ClientToScreen(hWnd, &anchorScreen);
                        ShowTitlebarOverflowMenu(hWnd, anchorScreen);
                    }
                    return 0;
                }

                if (PtInRectClient(self->m_captionBtnCloseRect, ptClient))
                {
                    if (pressed == 3)
                        self->WindowClose();
                    return 0;
                }
                if (PtInRectClient(self->m_captionBtnMaxRect, ptClient))
                {
                    if (pressed == 2)
                        self->WindowToggleMaximizeRestore();
                    return 0;
                }
                if (PtInRectClient(self->m_captionBtnMinRect, ptClient))
                {
                    if (pressed == 1)
                        self->WindowMinimize();
                    return 0;
                }
            }
        }

        AppendMouseEvent(CMouseEvent::Mouse_LEFT, lParam);
        return 0;
    }

    case WM_RBUTTONUP:
        AppendMouseEvent(CMouseEvent::Mouse_RIGHT, lParam);
        return 0;

    case WM_MOUSEMOVE:
    {
        if (self && self->m_bFullScreen && !self->m_bEmbeddedSaverPreview)
        {
            TRACKMOUSEEVENT tme{};
            tme.cbSize = sizeof(tme);
            tme.dwFlags = TME_LEAVE;
            tme.hwndTrack = hWnd;
            TrackMouseEvent(&tme);
        }

        if (self && !self->m_bFullScreen && !self->m_bEmbeddedSaverPreview && self->m_useCustomWindowChrome)
        {
            const LONG_PTR style = GetWindowLongPtr(hWnd, GWL_STYLE);
            const bool hasNativeCaption = (style & WS_CAPTION) != 0;
            if (!hasNativeCaption)
            {
                UpdateTitlebarChromeRects(self, hWnd);

                TRACKMOUSEEVENT tme{};
                tme.cbSize = sizeof(tme);
                tme.dwFlags = TME_LEAVE;
                tme.hwndTrack = hWnd;
                TrackMouseEvent(&tme);

                const POINT ptClient{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
                int hover = 0;
                if (PtInRectClient(self->m_titlebarGearRect, ptClient))
                    hover = 4;
                else if (PtInRectClient(self->m_titlebarFullscreenRect, ptClient))
                    hover = 5;
                else if (PtInRectClient(self->m_titlebarMenuRect, ptClient))
                    hover = 6;
                else if (PtInRectClient(self->m_captionBtnMinRect, ptClient))
                    hover = 1;
                else if (PtInRectClient(self->m_captionBtnMaxRect, ptClient))
                    hover = 2;
                else if (PtInRectClient(self->m_captionBtnCloseRect, ptClient))
                    hover = 3;

                if (hover != self->m_captionBtnHover)
                {
                    self->m_captionBtnHover = hover;
                }
            }
        }

        AppendMouseEvent(CMouseEvent::Mouse_MOVE, lParam);
        return 0;
    }

    case WM_LBUTTONDOWN:
    {
        if (self && self->m_bFullScreen && !self->m_bEmbeddedSaverPreview)
        {
            // Issue #617: a posted click reaching us here means we already have (or are
            // getting) activation; make sure keyboard focus comes with it.
            ReclaimForegroundFocus(hWnd);
            AppendMouseEvent(CMouseEvent::Mouse_LEFT, lParam);
            return 0;
        }

        if (self && !self->m_bFullScreen && !self->m_bEmbeddedSaverPreview && self->m_useCustomWindowChrome)
        {
            const LONG_PTR style = GetWindowLongPtr(hWnd, GWL_STYLE);
            const bool hasNativeCaption = (style & WS_CAPTION) != 0;
            if (!hasNativeCaption)
            {
                UpdateTitlebarChromeRects(self, hWnd);

                const POINT ptClient{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
                int pressed = 0;
                if (PtInRectClient(self->m_titlebarGearRect, ptClient))
                    pressed = 4;
                else if (PtInRectClient(self->m_titlebarFullscreenRect, ptClient))
                    pressed = 5;
                else if (PtInRectClient(self->m_titlebarMenuRect, ptClient))
                    pressed = 6;
                else if (PtInRectClient(self->m_captionBtnMinRect, ptClient))
                    pressed = 1;
                else if (PtInRectClient(self->m_captionBtnMaxRect, ptClient))
                    pressed = 2;
                else if (PtInRectClient(self->m_captionBtnCloseRect, ptClient))
                    pressed = 3;
                self->m_captionBtnPressed = pressed;
                if (pressed != 0)
                {
                    SetCapture(hWnd);
                    return 0;
                }
            }
        }
        break;
    }

    case WM_CAPTURECHANGED:
        if (self)
            self->m_captionBtnPressed = 0;
        break;

#ifdef WIN32
    case WM_MOUSELEAVE:
        if (self && self->m_useCustomWindowChrome && self->m_captionBtnHover != 0)
            self->m_captionBtnHover = 0;
        return 0;
#endif

    case WM_POWERBROADCAST:
        switch (LOWORD(wParam))
        {
        case PBT_APMBATTERYLOW:
        case PBT_APMSUSPEND:
        {
            auto spEvent = std::make_shared<CPowerEvent>();
            if (auto spD = g_Player().Display())
                spD->AppendEvent(spEvent);
        }
        break;
        default:
            break;
        }
        break;

    case WM_CLOSE:
        DestroyWindow(hWnd);
        return 0;

    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;

    default:
        if (msg == kSettingsDialogWin32SnapAfterCloseMsg)
        {
            SettingsDialogWin32_HandleDeferredSnap();
            return 0;
        }
        return DefWindowProc(hWnd, msg, wParam, lParam);
    }
    return 0;
}

#ifdef WIN32
HWND CDisplayDX11::CreateDisplayWindow(uint32_t w, uint32_t h, bool fullscreen,
                                       HMENU hMenu) {
    HMODULE hInstance = GetModuleHandle(NULL);
    if (!EnsureWindowClassRegistered(hInstance))
        return nullptr;

    DWORD style = fullscreen ? WS_POPUP : GetDefaultWindowedStyle(m_useCustomWindowChrome);
    int posX = CW_USEDEFAULT;
    int posY = CW_USEDEFAULT;
    UINT monitorDpi = GetDpiForSystem();

    if (!fullscreen)
    {
        // Manifest is per-monitor DPI aware (MSVC/dpi-aware.manifest), so CreateWindow takes
        // physical pixels and DX11 swap chains aren't bitmap-virtualized — meaning a
        // 1920x1080 window stays 1920 physical pixels even on a high-DPI external monitor
        // (1/4 of a 4K screen at 200%). Pick the cursor's monitor, query its effective DPI,
        // scale the requested size accordingly, and centre the window on that monitor so
        // CW_USEDEFAULT doesn't drop it onto the primary at a different scale.
        const bool customVideoTopInset =
            m_useCustomWindowChrome && ((style & WS_CAPTION) == 0);

        POINT pt{};
        HMONITOR mon = nullptr;
        if (GetCursorPos(&pt))
            mon = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
        if (!mon)
            mon = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);

        UINT dpiX = 96;
        UINT dpiY = 96;
        if (mon)
            GetDpiForMonitor(mon, MDT_EFFECTIVE_DPI, &dpiX, &dpiY);
        if (dpiX > 0 && dpiY > 0)
        {
            monitorDpi = dpiY;
            w = MulDiv(w, dpiX, 96);
            h = MulDiv(h, dpiY, 96);
        }

        // w x h is the video area. With custom chrome the title strip is drawn inside the
        // client area above the video (GetVideoViewportTopInsetPx), so the client gets taller
        // by the strip rather than squeezing the video under it. That keeps the video an exact
        // 1:1 pixel map at the natural window size (issue #750).
        const uint32_t titleStripPx =
            customVideoTopInset ? static_cast<uint32_t>(GetSystemTitlebarHeightPx(monitorDpi)) : 0u;

        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        const bool haveWorkArea = mon && GetMonitorInfo(mon, &mi);
        const LONG waW = mi.rcWork.right - mi.rcWork.left;
        const LONG waH = mi.rcWork.bottom - mi.rcWork.top;
        if (haveWorkArea)
        {
            // Frame thickness around the client (zero for custom chrome; see
            // ClientToOuterRect). Uniform-scale the video size so the design aspect ratio
            // (16:9) is preserved when the work area can't fit it. Independent per-axis
            // shrinking would skew the window — and since SettingsDialogWin32 snaps back to
            // 16:9 on close (preserve_AR), a non-16:9 startup window triggers a SetWindowPos
            // at close time, with subtle re-entrancy hazards.
            RECT chrome = {0, 0, 0, 0};
            ClientToOuterRect(chrome, style, hMenu != nullptr, m_useCustomWindowChrome);
            const LONG chromeW = chrome.right - chrome.left;
            const LONG chromeH = (chrome.bottom - chrome.top) + static_cast<LONG>(titleStripPx);
            const LONG maxVideoW = (waW > chromeW) ? (waW - chromeW) : 1;
            const LONG maxVideoH = (waH > chromeH) ? (waH - chromeH) : 1;
            double scale = 1.0;
            if (static_cast<LONG>(w) > maxVideoW)
                scale = (std::min)(scale, static_cast<double>(maxVideoW) / static_cast<double>(w));
            if (static_cast<LONG>(h) > maxVideoH)
                scale = (std::min)(scale, static_cast<double>(maxVideoH) / static_cast<double>(h));
            if (scale < 1.0)
            {
                const double aspect = static_cast<double>(w) / static_cast<double>(h);
                w = (std::max)(1u, static_cast<uint32_t>(static_cast<double>(w) * scale));
                h = (std::max)(1u, static_cast<uint32_t>(llround(static_cast<double>(w) / aspect)));
            }
        }

        h += titleStripPx;

        if (haveWorkArea)
        {
            RECT outer = {0, 0, (LONG)w, (LONG)h};
            ClientToOuterRect(outer, style, hMenu != nullptr, m_useCustomWindowChrome);
            posX = mi.rcWork.left + (waW - (outer.right - outer.left)) / 2;
            posY = mi.rcWork.top + (waH - (outer.bottom - outer.top)) / 2;
        }
    }

    // Reflect the (possibly scaled and clamped) client size so the swap chain matches.
    m_Width = w;
    m_Height = h;

    if (!fullscreen)
        m_customTitlebarHeightPx = GetSystemTitlebarHeightPx(monitorDpi);

    RECT rc = {0, 0, (LONG)w, (LONG)h};
    ClientToOuterRect(rc, style, hMenu != nullptr, m_useCustomWindowChrome);

    const DWORD exStyle =
        fullscreen ? (WS_EX_APPWINDOW | WS_EX_TOPMOST) : 0UL;

    int x = posX;
    int y = posY;
    if (fullscreen && m_hasTargetMonitorRect)
    {
        x = m_targetMonitorRect.left;
        y = m_targetMonitorRect.top;
    }

    return CreateWindowExW(exStyle, L"EDreamDX11Class", L"infinidream", style,
                           x, y, rc.right - rc.left,
                           rc.bottom - rc.top, nullptr, hMenu, hInstance, this);
}

void CDisplayDX11::ApplyThemeToTitlebar()
{
    if (!m_WindowHandle || !IsWindow(m_WindowHandle))
        return;
    SetDwmImmersiveDarkMode(m_WindowHandle, ThemeWin32::IsDark());
}
#endif

bool CDisplayDX11::ResizeSwapChain(uint32_t width, uint32_t height)
{
    if (!m_swapChain || !m_device || !m_context || width == 0 || height == 0)
        return false;
    if (width == m_Width && height == m_Height)
        return true;

    m_context->ClearState();
    m_context->Flush();

    if (auto spR = g_Player().Renderer())
    {
        if (auto* r11 = dynamic_cast<CRendererDX11*>(spR.get()))
            r11->PrepareForSwapChainResize();
    }

    m_renderTargetView.Reset();

    HRESULT hr = m_swapChain->ResizeBuffers(0, width, height, DXGI_FORMAT_UNKNOWN, m_swapChainFlags);
    if (FAILED(hr))
    {
        g_Log->Error("ResizeBuffers failed: %08X", hr);
        return false;
    }

    m_Width = width;
    m_Height = height;

    ComPtr<ID3D11Texture2D> backBuffer;
    hr = m_swapChain->GetBuffer(0, IID_PPV_ARGS(&backBuffer));
    if (FAILED(hr))
    {
        g_Log->Error("GetBuffer after resize failed: %08X", hr);
        return false;
    }

    hr = m_device->CreateRenderTargetView(backBuffer.Get(), nullptr, &m_renderTargetView);
    if (FAILED(hr))
    {
        g_Log->Error("CreateRenderTargetView after resize failed: %08X", hr);
        return false;
    }

    m_context->OMSetRenderTargets(1, m_renderTargetView.GetAddressOf(), nullptr);
    D3D11_VIEWPORT vp = {};
    vp.Width = static_cast<float>(m_Width);
    vp.Height = static_cast<float>(m_Height);
    vp.MinDepth = 0.f;
    vp.MaxDepth = 1.f;
    m_context->RSSetViewports(1, &vp);

    if (auto spR = g_Player().Renderer())
    {
        if (auto* r11 = dynamic_cast<CRendererDX11*>(spR.get()))
        {
            if (!r11->RecreateRenderTargetsAfterResize())
                g_Log->Warning("Renderer RTs failed to recreate after resize");
        }
    }

    return true;
}

bool CDisplayDX11::CreateDeviceAndSwapChain() {
    // D3D11_CREATE_DEVICE_VIDEO_SUPPORT is REQUIRED because this same ID3D11Device
    // is shared with FFmpeg's D3D11VA decoder (see CContentDecoder::Open).  Without
    // it, the driver's ID3D11VideoDevice/ID3D11VideoContext interfaces sit on
    // partially-initialized state and the decode command ring eventually corrupts,
    // causing DXGI_ERROR_DEVICE_RESET (0x887A0006) after minutes of sustained use.
    //
    // D3D11_CREATE_DEVICE_BGRA_SUPPORT is harmless and commonly paired with video.
    UINT createDeviceFlags =
        D3D11_CREATE_DEVICE_VIDEO_SUPPORT |
        D3D11_CREATE_DEVICE_BGRA_SUPPORT;
#ifdef _DEBUG
    createDeviceFlags |= D3D11_CREATE_DEVICE_DEBUG;
#endif

    D3D_FEATURE_LEVEL featureLevels[] = { D3D_FEATURE_LEVEL_11_0 };

    HRESULT hr = S_OK;

    {
        std::lock_guard<std::mutex> lock(g_sharedD3DInitMutex);
        if (!g_sharedDevice || !g_sharedContext)
        {
            hr = D3D11CreateDevice(
                nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                createDeviceFlags, featureLevels, 1,
                D3D11_SDK_VERSION, &g_sharedDevice, nullptr, &g_sharedContext);

            // Debug builds request D3D11_CREATE_DEVICE_DEBUG, which requires the
            // Graphics Tools / SDK Layers optional feature. Without it, CreateDevice
            // fails and every monitor falls through — retry without the debug flag.
            if (FAILED(hr) && (createDeviceFlags & D3D11_CREATE_DEVICE_DEBUG))
            {
                createDeviceFlags &= ~D3D11_CREATE_DEVICE_DEBUG;
                g_Log->Warning(
                    "D3D11 debug layer unavailable (hr=%08X); creating device without "
                    "D3D11_CREATE_DEVICE_DEBUG",
                    hr);
                g_sharedDevice.Reset();
                g_sharedContext.Reset();
                hr = D3D11CreateDevice(
                    nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                    createDeviceFlags, featureLevels, 1,
                    D3D11_SDK_VERSION, &g_sharedDevice, nullptr, &g_sharedContext);
            }

            if (FAILED(hr) || !g_sharedDevice || !g_sharedContext)
            {
                g_Log->Error("Failed to create shared D3D11 device/context");
                return false;
            }

#if defined(WIN32) || defined(_WIN32) || defined(_WIN64)
            // Enable device-level multithread protection once on the shared context.
            {
                ComPtr<ID3D11Multithread> mt;
                if (SUCCEEDED(g_sharedContext.As(&mt)) && mt)
                {
                    mt->SetMultithreadProtected(TRUE);
                }
                else
                {
                    g_Log->Warning("ID3D11Multithread unavailable; decode/render races possible");
                }
            }
#endif
        }
    }

    m_device = g_sharedDevice;
    m_context = g_sharedContext;

    // Create a swapchain for this window using the shared device.
    {
        ComPtr<IDXGIDevice> dxgiDevice;
        hr = m_device.As(&dxgiDevice);
        if (FAILED(hr) || !dxgiDevice)
        {
            g_Log->Error("Failed to query IDXGIDevice from D3D11 device: %08X", hr);
            return false;
        }

        ComPtr<IDXGIAdapter> adapter;
        hr = dxgiDevice->GetAdapter(&adapter);
        if (FAILED(hr) || !adapter)
        {
            g_Log->Error("Failed to get DXGI adapter: %08X", hr);
            return false;
        }
        {
            // Machines with two GPUs: which one renders and decodes.
            DXGI_ADAPTER_DESC adapterDesc = {};
            if (SUCCEEDED(adapter->GetDesc(&adapterDesc)))
            {
                char name[128] = {};
                WideCharToMultiByte(CP_UTF8, 0, adapterDesc.Description, -1, name,
                                    sizeof(name) - 1, nullptr, nullptr);
                g_Log->Info("D3D11 adapter: %s (%llu MB video memory)", name,
                            (unsigned long long)(adapterDesc.DedicatedVideoMemory >> 20));
            }
        }

        ComPtr<IDXGIFactory> factory;
        hr = adapter->GetParent(IID_PPV_ARGS(&factory));
        if (FAILED(hr) || !factory)
        {
            g_Log->Error("Failed to get DXGI factory: %08X", hr);
            return false;
        }

        // Issue #749: flip model with a frame-latency waitable object. The old bitblt model
        // (DXGI_SWAP_EFFECT_DISCARD) doesn't give one present per refresh in a window: on a
        // 30 Hz display the loop ran 43-60 times a second. WaitForNextFrame() holds the loop
        // to one frame per refresh of the window's monitor (its vblank, falling back to the
        // waitable object). This is the only swap chain: fullscreen is a borderless
        // window (issue #617), since the waitable object doesn't support exclusive mode.
        m_swapChain.Reset();
        if (m_frameLatencyWaitable)
        {
            CloseHandle(m_frameLatencyWaitable);
            m_frameLatencyWaitable = nullptr;
        }
        ComPtr<IDXGIFactory2> factory2;
        hr = factory.As(&factory2);
        if (FAILED(hr) || !factory2)
        {
            g_Log->Error("IDXGIFactory2 unavailable: %08X", hr);
            return false;
        }

        DXGI_SWAP_CHAIN_DESC1 sd = {};
        sd.Width = m_Width;
        sd.Height = m_Height;
        sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        sd.SampleDesc.Count = 1;
        sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd.BufferCount = 2;
        sd.Scaling = DXGI_SCALING_STRETCH;
        sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        sd.AlphaMode = DXGI_ALPHA_MODE_UNSPECIFIED;
        sd.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;

        ComPtr<IDXGISwapChain1> swapChain1;
        hr = factory2->CreateSwapChainForHwnd(m_device.Get(), m_WindowHandle, &sd, nullptr,
                                              nullptr, &swapChain1);
        ComPtr<IDXGISwapChain2> swapChain2;
        if (FAILED(hr) || !swapChain1 || FAILED(swapChain1.As(&swapChain2)) || !swapChain2)
        {
            g_Log->Error("Failed to create swap chain for window: %08X", hr);
            return false;
        }
        swapChain2->SetMaximumFrameLatency(1);
        m_frameLatencyWaitable = swapChain2->GetFrameLatencyWaitableObject();
        m_swapChainFlags = sd.Flags;
        m_frameWaitOwed = true; // wait once before the first frame
        m_vblankOutput.Reset(); // re-query the output for the new swap chain
        m_pacedOnVblank = false;
        m_swapChain = swapChain1;
        // DXGI's own Alt+Enter would switch to exclusive fullscreen, which this swap chain
        // doesn't support.
        factory2->MakeWindowAssociation(m_WindowHandle, DXGI_MWA_NO_ALT_ENTER);
    }

    // Create render target view
    ComPtr<ID3D11Texture2D> backBuffer;
    hr = m_swapChain->GetBuffer(0, IID_PPV_ARGS(&backBuffer));
    if (FAILED(hr)) return false;

    hr = m_device->CreateRenderTargetView(backBuffer.Get(), nullptr, &m_renderTargetView);
    if (FAILED(hr)) return false;

    m_context->OMSetRenderTargets(1, m_renderTargetView.GetAddressOf(), nullptr);

    D3D11_VIEWPORT vp = {};
    vp.Width = (float)m_Width;
    vp.Height = (float)m_Height;
    vp.MinDepth = 0.0f;
    vp.MaxDepth = 1.0f;
    m_context->RSSetViewports(1, &vp);

    return true;
}

HWND CDisplayDX11::Initialize(uint32_t width, uint32_t height, bool fullscreen) {
    m_bEmbeddedSaverPreview = false;
    m_bFullScreen = fullscreen;

    m_WindowHandle = nullptr;
#ifdef WIN32
    m_hasTargetMonitorRect = false;
    if (fullscreen && m_hasTargetMonitorIndex)
    {
        RECT rc = {};
        if (GetMonitorRectByIndex(m_targetMonitorIndex, rc))
        {
            m_targetMonitorRect = rc;
            m_hasTargetMonitorRect = true;
            width = static_cast<uint32_t>(rc.right - rc.left);
            height = static_cast<uint32_t>(rc.bottom - rc.top);
        }
        else
        {
            g_Log->Warning("Failed to resolve monitor rect for index %u; falling back to default placement",
                           static_cast<unsigned>(m_targetMonitorIndex));
        }
    }

    m_Width = width;
    m_Height = height;

    m_WindowHandle = CreateDisplayWindow(width, height, fullscreen, nullptr);
    // Restore the default system menu (no custom app commands).
    if (m_WindowHandle)
        GetSystemMenu(m_WindowHandle, TRUE);
#endif
    if (!m_WindowHandle) return nullptr;

#ifdef WIN32
    ApplyThemeToTitlebar();

    // Size the swap chain from the window's real client area, not the size we asked for.
    // The WM_SIZE sent during CreateWindowExW arrives before the swap chain exists, so
    // ResizeSwapChain can't pick it up; a mismatched back buffer gets point-stretched by
    // DXGI on every Present (issue #750).
    {
        RECT client{};
        if (GetClientRect(m_WindowHandle, &client) && client.right > client.left &&
            client.bottom > client.top)
        {
            m_Width = static_cast<uint32_t>(client.right - client.left);
            m_Height = static_cast<uint32_t>(client.bottom - client.top);
        }
    }
#endif

    if (!CreateDeviceAndSwapChain()) {
        return nullptr;
    }
    g_Log->Info("Swap chain created at %ux%u (client area)", m_Width, m_Height);

    ShowWindow(m_WindowHandle, SW_SHOW);
    // Hidden at once only as the screensaver. The app in fullscreen leaves it to the idle
    // timer in client.h, which hides it after 5 s without a move.
    if (!fullscreen)
        ShowCursor(TRUE);
    else if (ClientIdentity::Mode() == "screensaver")
        ShowCursor(FALSE);

#ifdef WIN32
    // Showing the window can still change its size (e.g. a DPI or shell adjustment) without
    // a WM_SIZE we acted on; re-check once and resize the buffers to match.
    {
        RECT client{};
        if (GetClientRect(m_WindowHandle, &client) && client.right > client.left &&
            client.bottom > client.top)
        {
            const auto cw = static_cast<uint32_t>(client.right - client.left);
            const auto ch = static_cast<uint32_t>(client.bottom - client.top);
            if (cw != m_Width || ch != m_Height)
            {
                g_Log->Info("Client area %ux%u differs from back buffer %ux%u after show; resizing",
                            cw, ch, m_Width, m_Height);
                ResizeSwapChain(cw, ch);
            }
        }
    }
#endif

#ifdef WIN32
    // Ensure the custom titlebar strip is painted at least once on show.
    if (m_WindowHandle && !fullscreen && m_useCustomWindowChrome)
    {
        const LONG_PTR style = GetWindowLongPtr(m_WindowHandle, GWL_STYLE);
        const bool hasNativeCaption = (style & WS_CAPTION) != 0;
        if (!hasNativeCaption)
        {
            RECT client{};
            GetClientRect(m_WindowHandle, &client);
            RECT strip = client;
            const int titlebarH = (m_customTitlebarHeightPx > 0) ? m_customTitlebarHeightPx
                                                                 : GetSystemTitlebarHeightPx(WindowDpi(m_WindowHandle));
            strip.bottom = (std::min)(strip.bottom, strip.top + titlebarH);
            InvalidateRect(m_WindowHandle, &strip, FALSE);
        }
    }
#endif

    if (fullscreen)
    {
        // Screensaver mode prefers borderless windowed fullscreen to avoid
        // DXGI exclusive fullscreen issues on multi-monitor setups.
        LayoutFullscreenSaverWindow(m_WindowHandle);
        SetForegroundWindow(m_WindowHandle);
        SetFocus(m_WindowHandle);

        if (!m_bEmbeddedSaverPreview)
        {
            TRACKMOUSEEVENT tme{};
            tme.cbSize = sizeof(tme);
            tme.dwFlags = TME_LEAVE;
            tme.hwndTrack = m_WindowHandle;
            TrackMouseEvent(&tme);
        }
    }

    return m_WindowHandle;
}

HWND CDisplayDX11::Initialize(HWND parentHwnd, bool preview)
{
    if (!parentHwnd || !preview)
        return nullptr;

    m_bEmbeddedSaverPreview = true;
    m_customTitlebarHeightPx = 0;

    HMODULE hInstance = GetModuleHandleW(NULL);
    if (!EnsureWindowClassRegistered(hInstance))
        return nullptr;

    RECT rc = {};
    if (!GetClientRect(parentHwnd, &rc))
        return nullptr;

    const LONG cx = rc.right - rc.left;
    const LONG cy = rc.bottom - rc.top;
    if (cx <= 0 || cy <= 0)
        return nullptr;

    g_Log->Info("CDisplayDX11::Initialize preview client %ldx%ld", cx, cy);

    DWORD dwStyle = WS_VISIBLE | WS_CHILD;
    AdjustWindowRect(&rc, dwStyle, FALSE);

    m_WindowHandle = CreateWindowW(L"EDreamDX11Class", L"Preview", dwStyle, rc.left,
                                   rc.top, rc.right - rc.left, rc.bottom - rc.top,
                                   parentHwnd, nullptr, hInstance, this);
    if (!m_WindowHandle)
    {
        g_Log->Error("CDisplayDX11::Initialize preview CreateWindow failed");
        return nullptr;
    }

    m_Width = static_cast<uint32_t>(cx);
    m_Height = static_cast<uint32_t>(cy);
    m_bFullScreen = false;

    g_Log->Info("Screensaver preview D3D11 (%ux%u)", m_Width, m_Height);

    m_bWaitForPreviewPump = true;
    PostMessageW(m_WindowHandle, WM_USER, 0, 0);
    InvalidateRect(GetParent(m_WindowHandle), nullptr, FALSE);
    UpdateWindow(GetParent(m_WindowHandle));
    UpdateWindow(GetParent(m_WindowHandle));

    MSG msg = {};
    while (m_bWaitForPreviewPump)
    {
        // 0 is WM_QUIT; -1 is an error, such as the preview window already destroyed,
        // and would come back forever.
        if (GetMessageW(&msg, m_WindowHandle, 0, 0) <= 0)
        {
            PostQuitMessage(0);
            break;
        }

        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    if (!CreateDeviceAndSwapChain())
    {
        DestroyWindow(m_WindowHandle);
        m_WindowHandle = nullptr;
        return nullptr;
    }

    ShowWindow(m_WindowHandle, SW_SHOW);
    ShowCursor(TRUE);
    SetFocus(parentHwnd);

    return m_WindowHandle;
}

bool CDisplayDX11::Initialize() {
    return true;
}

void CDisplayDX11::Title(const std::string& title) {
    SetWindowTextA(m_WindowHandle, title.c_str());
}

void CDisplayDX11::Update() {
    MSG msg = {};
    // During a modal loop (popup menu, window move/resize), frames are driven from WM_TIMER
    // and this runs inside that loop. Pumping here would take the loop's own messages: the
    // popup menu never saw the click on an item, so no menu item worked. The modal loop
    // dispatches our window's messages itself.
    while (!m_bMenuRenderInProgress && PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
        if (msg.message == WM_QUIT) {
            m_bClosed = true;
            return;
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

#ifdef WIN32
    // Issue #617: when the dream is fullscreen on a secondary monitor and another
    // process holds the foreground, Windows stops *posting* input (clicks, keys) to
    // our window even though the cursor is over it — so the usual click-to-focus
    // path never fires (the WM_LBUTTONDOWN is never delivered). The render loop poll
    // is the only place that can observe the user's intent. So: if the cursor is
    // over our fullscreen window, we don't have the foreground, and the user is
    // pressing the left mouse button, reclaim the foreground here. This keeps the
    // "click the dream to take control" UX without relying on a posted click.
    if (m_bFullScreen && m_WindowHandle && !m_bEmbeddedSaverPreview)
    {
        POINT cur{};
        GetCursorPos(&cur);
        const HWND under = WindowFromPoint(cur);
        const HWND underTop = under ? GetAncestor(under, GA_ROOT) : nullptr;
        const bool cursorOverUs = (underTop == m_WindowHandle);
        const bool weAreForeground = (GetForegroundWindow() == m_WindowHandle);
        const bool lbtnDown = (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;

        // Click the dream to take control. We only see the click via this poll
        // (avoid stealing focus on mere hover, and don't re-grab once we already
        // hold the foreground).
        if (cursorOverUs && !weAreForeground && lbtnDown)
        {
            g_Log->Info("Issue #617: reclaiming foreground after click on fullscreen dream");
            ReclaimForegroundFocus(m_WindowHandle);
        }
    }
#endif
}

void CDisplayDX11::SwapBuffers()
{
    if (m_deviceLost)
        return;

    if (!m_screenshotDir.empty())
    {
        if (m_screenshotPending)
            SaveScreenshot();
        RecordScreenshot();
    }

    // When WaitForNextFrame() already waited for this monitor's vblank, don't also wait on
    // the compositor; flip-model presents through the compositor don't tear at interval 0.
    HRESULT hr = m_swapChain->Present(m_pacedOnVblank ? 0 : 1, 0);
    if (FAILED(hr))
    {
        g_Log->Error("Present failed: %08X", hr);
        if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_HUNG)
        {
            HRESULT reason = m_device ? m_device->GetDeviceRemovedReason() : hr;
            g_Log->Warning("Device lost during present (removal reason: %08X); "
                           "halting rendering until device is recreated", reason);
            m_deviceLost = true;
        }
        return;
    }
    m_frameWaitOwed = true;

    // Custom titlebar is drawn in the DX11 renderer overlay (stable, no GDI flashing).
}

// ---------------------------------------------------------------------------
// Test screenshots (INFINIDREAM_TEST_SCREENSHOT_DIR)
// ---------------------------------------------------------------------------
// Copies the finished back buffer into a staging texture, about once a second, just before
// Present. A later SwapBuffers maps it once the GPU is done (without waiting) and writes it.
void CDisplayDX11::RecordScreenshot()
{
    if (m_screenshotPending || !m_swapChain || !m_device || !m_context ||
        GetTickCount64() < m_nextScreenshotTick)
        return;
    m_nextScreenshotTick = GetTickCount64() + 1000;

    ComPtr<ID3D11Texture2D> backBuffer;
    if (FAILED(m_swapChain->GetBuffer(0, IID_PPV_ARGS(&backBuffer))) || !backBuffer)
        return;
    D3D11_TEXTURE2D_DESC desc;
    backBuffer->GetDesc(&desc);

    if (m_screenshotStaging && m_screenshotDevice == m_device.Get())
    {
        D3D11_TEXTURE2D_DESC have;
        m_screenshotStaging->GetDesc(&have);
        if (have.Width != desc.Width || have.Height != desc.Height || have.Format != desc.Format)
            m_screenshotStaging.Reset();
    }
    else
        m_screenshotStaging.Reset();

    if (!m_screenshotStaging)
    {
        D3D11_TEXTURE2D_DESC staging = desc;
        staging.MipLevels = 1;
        staging.ArraySize = 1;
        staging.SampleDesc = {1, 0};
        staging.Usage = D3D11_USAGE_STAGING;
        staging.BindFlags = 0;
        staging.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        staging.MiscFlags = 0;
        HRESULT hr = m_device->CreateTexture2D(&staging, nullptr, &m_screenshotStaging);
        if (FAILED(hr))
        {
            g_Log->Warning("CDisplayDX11: can't take test screenshots: %08X", hr);
            m_screenshotDir.clear();
            return;
        }
        m_screenshotDevice = m_device.Get();
    }

    {
        std::lock_guard<std::recursive_mutex> d3dLock(GetD3D11ImmediateContextMutex());
        m_context->CopyResource(m_screenshotStaging.Get(), backBuffer.Get());
    }
    m_screenshotPending = true;
    m_screenshotTime = std::chrono::duration<double>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

// Maps the copy if the GPU has finished it, and hands the pixels to a thread that writes
// them as a binary PPM, under a temporary name renamed into place, so the test never reads
// half a file. If the copy isn't done yet, the next frame tries again.
void CDisplayDX11::SaveScreenshot()
{
    if (!m_screenshotStaging || m_screenshotDevice != m_device.Get())
    {
        m_screenshotPending = false;
        m_screenshotStaging.Reset();
        return;
    }

    D3D11_TEXTURE2D_DESC desc;
    m_screenshotStaging->GetDesc(&desc);
    const uint32_t w = desc.Width, h = desc.Height;
    const bool bgra = desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM;
    std::vector<uint8_t> rgb;
    {
        std::lock_guard<std::recursive_mutex> d3dLock(GetD3D11ImmediateContextMutex());
        D3D11_MAPPED_SUBRESOURCE mapped = {};
        HRESULT hr = m_context->Map(m_screenshotStaging.Get(), 0, D3D11_MAP_READ,
                                    D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
        if (hr == DXGI_ERROR_WAS_STILL_DRAWING)
            return;
        m_screenshotPending = false;
        if (FAILED(hr))
            return;
        rgb.resize(size_t(w) * h * 3);
        for (uint32_t y = 0; y < h; ++y)
        {
            const uint8_t* src = static_cast<const uint8_t*>(mapped.pData) + size_t(y) * mapped.RowPitch;
            uint8_t* dst = rgb.data() + size_t(y) * w * 3;
            for (uint32_t x = 0; x < w; ++x, src += 4, dst += 3)
            {
                dst[0] = bgra ? src[2] : src[0];
                dst[1] = src[1];
                dst[2] = bgra ? src[0] : src[2];
            }
        }
        m_context->Unmap(m_screenshotStaging.Get(), 0);
    }

    char name[64];
    snprintf(name, sizeof name, "%.3f.ppm", m_screenshotTime);
    std::thread([path = std::filesystem::path(m_screenshotDir) / name, rgb = std::move(rgb), w,
                 h]() {
        std::filesystem::path tmp = path;
        tmp += ".tmp";
        if (FILE* f = _wfopen(tmp.c_str(), L"wb"))
        {
            fprintf(f, "P6\n%u %u\n255\n", w, h);
            const bool ok = fwrite(rgb.data(), 1, rgb.size(), f) == rgb.size();
            std::error_code ec;
            if (fclose(f) == 0 && ok)
                std::filesystem::rename(tmp, path, ec);
            else
                std::filesystem::remove(tmp, ec);
        }
    }).detach();
}

bool CDisplayDX11::IsPacingDisplay()
{
    std::lock_guard<std::mutex> lock(g_displaysMutex);
    if (g_displays.size() <= 1)
        return true;
    // The display on the monitor with the highest refresh rate; the first one on a tie.
    CDisplayDX11* best = nullptr;
    double bestHz = -1.0;
    for (CDisplayDX11* d : g_displays)
    {
        const double hz = d->RefreshRateHz();
        if (hz > bestHz)
        {
            best = d;
            bestHz = hz;
        }
    }
    return best == this;
}

bool CDisplayDX11::WaitForNextFrame()
{
    // Wait only once per Present: the waitable object is a semaphore released once per
    // retired frame, so waiting on a frame that was never presented would block until the
    // timeout.
    if (!m_frameLatencyWaitable || !m_frameWaitOwed || m_deviceLost)
        return true;

    // Pace on the vblank of the monitor the window is on. With monitors at different rates
    // the compositor's clock hops between them, and the waitable object follows that clock:
    // on a 29.97 Hz screen next to a 60 Hz one the loop ran ~60/s and PresentMon showed 45%
    // of frames never displayed; with this wait it runs at 30 and 3% (issue #749).
    m_pacedOnVblank = false;

    // With several displays drawn in turn from one loop, waiting for each one's vblank would
    // miss beats: one pass waits for every monitor's refresh in a row, and the /s saver on a
    // 60 Hz + 29.97 Hz pair ran at 30. Only the display on the fastest monitor waits. The
    // others draw only when their swap chain can take a frame and skip the pass otherwise:
    // drawing every pass into a slower monitor's swap chain backs up the GPU and stalls the
    // whole loop (the saver dropped to 10-30 ticks/s with 200 ms stalls).
    if (!IsPacingDisplay())
    {
        if (WaitForSingleObjectEx(m_frameLatencyWaitable, 0, FALSE) != WAIT_OBJECT_0)
            return false; // still owed; try again next pass
        m_frameWaitOwed = false;
        m_pacedOnVblank = true;
        return true;
    }
    m_frameWaitOwed = false;

    // WM_CLOSE destroys the window before the loop's last pass; there is nothing left to
    // pace, and querying its output would fail (DXGI_ERROR_UNSUPPORTED).
    if (!IsWindow(m_WindowHandle))
        return true;

    if (m_swapChain)
    {
        const HMONITOR monitor = MonitorFromWindow(m_WindowHandle, MONITOR_DEFAULTTONEAREST);
        if (!m_vblankOutput || monitor != m_vblankMonitor)
        {
            m_vblankOutput.Reset();
            m_vblankMonitor = monitor;
            HRESULT hr = m_swapChain->GetContainingOutput(&m_vblankOutput);
            DXGI_OUTPUT_DESC od = {};
            if (SUCCEEDED(hr) && m_vblankOutput)
            {
                m_vblankOutput->GetDesc(&od);
                g_Log->Info("Pacing on vblank of %ls", od.DeviceName);
            }
            else
            {
                m_vblankOutput.Reset();
                static bool s_loggedNoOutput = false;
                if (!s_loggedNoOutput)
                {
                    g_Log->Warning("No output to pace on (%08X); using the frame-latency wait",
                                   hr);
                    s_loggedNoOutput = true;
                }
            }
        }
        if (m_vblankOutput && SUCCEEDED(m_vblankOutput->WaitForVBlank()))
        {
            // Frames presented at interval 0 still release the latency semaphore; drain it
            // without blocking so a later fallback wait doesn't return early.
            while (WaitForSingleObjectEx(m_frameLatencyWaitable, 0, FALSE) == WAIT_OBJECT_0)
            {
            }
            m_pacedOnVblank = true;
            return true;
        }
    }
    // Fallback: the compositor-driven wait, with Present at interval 1.
    // A refresh is at most ~42 ms (24 Hz); the timeout only guards against a stuck queue.
    const DWORD result = WaitForSingleObjectEx(m_frameLatencyWaitable, 250, FALSE);
    if (result != WAIT_OBJECT_0)
    {
        static bool s_logged = false;
        if (!s_logged)
        {
            g_Log->Warning("Frame-latency wait returned %lu", static_cast<unsigned long>(result));
            s_logged = true;
        }
    }
    return true;
}

// The refresh rate of the monitor's current mode, as an exact rational where possible
// (29.97 Hz rather than 29). DwmGetCompositionTimingInfo failed on some machines (#749).
static double QueryMonitorRefreshHz(HMONITOR monitor)
{
    MONITORINFOEXW mi = {};
    mi.cbSize = sizeof(mi);
    if (!monitor || !GetMonitorInfoW(monitor, &mi))
        return 0.0;

    std::vector<DISPLAYCONFIG_PATH_INFO> paths;
    std::vector<DISPLAYCONFIG_MODE_INFO> modes;
    LONG rc = ERROR_SUCCESS;
    do
    {
        UINT32 numPaths = 0, numModes = 0;
        rc = GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &numPaths, &numModes);
        if (rc != ERROR_SUCCESS)
            break;
        paths.resize(numPaths);
        modes.resize(numModes);
        rc = QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &numPaths, paths.data(), &numModes,
                                modes.data(), nullptr);
        paths.resize(numPaths);
        modes.resize(numModes);
    } while (rc == ERROR_INSUFFICIENT_BUFFER);

    if (rc == ERROR_SUCCESS)
    {
        for (const auto& path : paths)
        {
            DISPLAYCONFIG_SOURCE_DEVICE_NAME source = {};
            source.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
            source.header.size = sizeof(source);
            source.header.adapterId = path.sourceInfo.adapterId;
            source.header.id = path.sourceInfo.id;
            if (DisplayConfigGetDeviceInfo(&source.header) != ERROR_SUCCESS ||
                wcscmp(source.viewGdiDeviceName, mi.szDevice) != 0)
                continue;

            const UINT32 modeIdx = path.targetInfo.modeInfoIdx;
            if (modeIdx != DISPLAYCONFIG_PATH_MODE_IDX_INVALID && modeIdx < modes.size() &&
                modes[modeIdx].infoType == DISPLAYCONFIG_MODE_INFO_TYPE_TARGET)
            {
                const auto& vsync = modes[modeIdx].targetMode.targetVideoSignalInfo.vSyncFreq;
                if (vsync.Numerator && vsync.Denominator)
                    return static_cast<double>(vsync.Numerator) / vsync.Denominator;
            }
            const auto& rate = path.targetInfo.refreshRate;
            if (rate.Numerator && rate.Denominator)
                return static_cast<double>(rate.Numerator) / rate.Denominator;
        }
    }

    DEVMODEW dm = {};
    dm.dmSize = sizeof(dm);
    if (EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm) && dm.dmDisplayFrequency > 1)
        return static_cast<double>(dm.dmDisplayFrequency);
    return 0.0;
}

double CDisplayDX11::RefreshRateHz()
{
    if (!m_WindowHandle)
        return 0.0;
    // Cheap enough to call every frame; re-query only when the window has moved to another
    // monitor or the display mode changed.
    const HMONITOR monitor = MonitorFromWindow(m_WindowHandle, MONITOR_DEFAULTTONEAREST);
    if (monitor != m_refreshMonitor || m_refreshDirty)
    {
        const double hz = QueryMonitorRefreshHz(monitor);
        if (monitor != m_refreshMonitor || hz != m_refreshHz)
            g_Log->Info("Display refresh rate %.3f Hz", hz);
        m_refreshMonitor = monitor;
        m_refreshHz = hz;
        m_refreshDirty = false;
    }
    return m_refreshHz;
}

bool CDisplayDX11::SetFullscreen(const bool fullscreen)
{
    if (!m_WindowHandle || !m_swapChain)
        return false;
    if (m_bFullScreen == fullscreen)
        return true;

    if (fullscreen)
    {
        m_windowedStyle = static_cast<DWORD>(GetWindowLongPtr(m_WindowHandle, GWL_STYLE));
        m_windowedExStyle = static_cast<DWORD>(GetWindowLongPtr(m_WindowHandle, GWL_EXSTYLE));
        if (GetWindowRect(m_WindowHandle, &m_windowedRect))
            m_hasWindowedRect = true;


        HMONITOR monitor = MonitorFromWindow(m_WindowHandle, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi = {};
        mi.cbSize = sizeof(mi);
        if (GetMonitorInfo(monitor, &mi))
        {
            SetWindowLongPtr(m_WindowHandle, GWL_STYLE, static_cast<LONG_PTR>(WS_POPUP | WS_VISIBLE));
            // Issue #617: keep the borderless fullscreen window TOPMOST (like the
            // screensaver path) so that after it loses activation it stays on top of
            // its monitor and still receives mouse clicks (which can then reactivate
            // it). A plain HWND_TOP window can drop behind and stop getting input.
            LONG_PTR ex = GetWindowLongPtr(m_WindowHandle, GWL_EXSTYLE);
            SetWindowLongPtr(m_WindowHandle, GWL_EXSTYLE, ex | WS_EX_TOPMOST | WS_EX_APPWINDOW);
            SetWindowPos(m_WindowHandle, HWND_TOPMOST, mi.rcMonitor.left, mi.rcMonitor.top,
                         mi.rcMonitor.right - mi.rcMonitor.left,
                         mi.rcMonitor.bottom - mi.rcMonitor.top,
                         SWP_FRAMECHANGED | SWP_SHOWWINDOW | SWP_NOOWNERZORDER);
        }
        if (ClientIdentity::Mode() == "screensaver")  // see the ShowCursor at creation
            ShowCursor(FALSE);
        m_bFullScreen = true;
        ReclaimForegroundFocus(m_WindowHandle);
        return true;
    }

    DWORD restoreStyle = m_windowedStyle ? m_windowedStyle : GetDefaultWindowedStyle(m_useCustomWindowChrome);
    SetWindowLongPtr(m_WindowHandle, GWL_STYLE, static_cast<LONG_PTR>(restoreStyle));
    SetWindowLongPtr(m_WindowHandle, GWL_EXSTYLE, static_cast<LONG_PTR>(m_windowedExStyle));

    RECT windowRect = m_windowedRect;
    if (!m_hasWindowedRect)
    {
        windowRect.left = CW_USEDEFAULT;
        windowRect.top = CW_USEDEFAULT;
        windowRect.right = windowRect.left + static_cast<LONG>(m_Width);
        windowRect.bottom = windowRect.top + static_cast<LONG>(m_Height);
    }
    SetWindowPos(m_WindowHandle, HWND_NOTOPMOST, windowRect.left, windowRect.top,
                 windowRect.right - windowRect.left, windowRect.bottom - windowRect.top,
                 SWP_FRAMECHANGED | SWP_SHOWWINDOW | SWP_NOOWNERZORDER);
    ShowCursor(TRUE);
    m_bFullScreen = false;
    return true;
}

void CDisplayDX11::ToggleFullscreen()
{
    SetFullscreen(!m_bFullScreen);
}

#ifdef WIN32
void CDisplayDX11::WindowMinimize()
{
    if (m_WindowHandle && IsWindow(m_WindowHandle))
        ShowWindow(m_WindowHandle, SW_MINIMIZE);
}

void CDisplayDX11::WindowToggleMaximizeRestore()
{
    if (!m_WindowHandle || !IsWindow(m_WindowHandle))
        return;
    if (IsZoomed(m_WindowHandle))
        ShowWindow(m_WindowHandle, SW_RESTORE);
    else
        ShowWindow(m_WindowHandle, SW_MAXIMIZE);
}

void CDisplayDX11::WindowClose()
{
    if (m_WindowHandle && IsWindow(m_WindowHandle))
        PostMessageW(m_WindowHandle, WM_CLOSE, 0, 0);
}
#endif


} // namespace DisplayOutput
