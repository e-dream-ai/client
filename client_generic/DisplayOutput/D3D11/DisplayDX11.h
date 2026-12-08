// DisplayDX11.h
#pragma once

#include "DisplayOutput.h"
#include <d3d11.h>
#include <wrl/client.h>
#include <dxgi.h>
#include <functional>
#include <string>

#ifdef WIN32
#include <Windows.h>
#endif

using Microsoft::WRL::ComPtr;

namespace DisplayOutput {

class CDisplayDX11 : public CDisplayOutput {
private:
    HWND m_WindowHandle;
    ComPtr<ID3D11Device> m_device;
    ComPtr<ID3D11DeviceContext> m_context;
    ComPtr<IDXGISwapChain> m_swapChain;
    ComPtr<ID3D11RenderTargetView> m_renderTargetView;
    // Flip-model pacing (issue #749). The waitable object is signaled when the swap chain
    // can take another frame; it's the fallback when the monitor's vblank can't be waited on.
    UINT m_swapChainFlags = 0;
    HANDLE m_frameLatencyWaitable = nullptr;
    bool m_frameWaitOwed = false; // a Present happened since the last wait
    // The loop waits for the vblank of the monitor the window is on (m_vblankOutput, cached
    // per monitor) rather than on the waitable, which follows the compositor's clock; see
    // WaitForNextFrame(). m_pacedOnVblank says the last wait did, so Present needn't.
    ComPtr<IDXGIOutput> m_vblankOutput;
    bool m_pacedOnVblank = false;
    HMONITOR m_vblankMonitor = nullptr;
    // Detected refresh rate, cached per monitor; m_refreshDirty forces a re-query.
    HMONITOR m_refreshMonitor = nullptr;
    double m_refreshHz = 0.0;
    bool m_refreshDirty = true;
    RECT m_windowedRect;
    DWORD m_windowedStyle;
    DWORD m_windowedExStyle;
    bool m_hasWindowedRect;

#ifdef WIN32
    // When enabled (windowed mode), we remove the native caption buttons and handle
    // dragging / resizing / caption buttons in the client area.
    bool m_useCustomWindowChrome = true;
    int m_customTitlebarHeightPx = 0;
    RECT m_titlebarLogoRect = {};
    RECT m_titlebarGearRect = {};
    RECT m_titlebarFullscreenRect = {};
    RECT m_titlebarMenuRect = {};
    RECT m_captionBtnMinRect = {};
    RECT m_captionBtnMaxRect = {};
    RECT m_captionBtnCloseRect = {};
    int m_captionBtnHover = 0; // 0 none, 1 min, 2 max, 3 close
    int m_captionBtnPressed = 0; // 0 none, 1 min, 2 max, 3 close
#endif
    
#ifdef WIN32
    HWND CreateDisplayWindow(uint32_t w, uint32_t h, bool fullscreen, HMENU hMenu);
    void ApplyThemeToTitlebar();
    static void UpdateTitlebarChromeRects(CDisplayDX11* self, HWND hWnd);
#endif
    static LRESULT CALLBACK WndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);
    bool CreateDeviceAndSwapChain();
    bool ResizeSwapChain(uint32_t width, uint32_t height);
    void ResetDevice(); // Handle device lost scenarios
    bool m_bWaitForPreviewPump;
    bool m_bEmbeddedSaverPreview;
    static bool EnsureWindowClassRegistered(HINSTANCE hInstance);

    std::function<void()> m_menuLoopRenderCb;
    bool m_bMenuRenderInProgress;
    int m_sizeMoveNested = 0;
    bool m_deviceLost = false;

    // Test screenshots: with INFINIDREAM_TEST_SCREENSHOT_DIR set, about once a second the
    // back buffer is copied to a staging texture just before Present, mapped a frame or more
    // later, and written there as <unix time>.ppm, for the mock-server tests.
    std::string m_screenshotDir;
    ComPtr<ID3D11Texture2D> m_screenshotStaging;
    ID3D11Device* m_screenshotDevice = nullptr; // The device the staging texture belongs to
    bool m_screenshotPending = false;           // The staging texture holds an unsaved copy
    double m_screenshotTime = 0.0;              // Wall-clock time of the pending copy
    ULONGLONG m_nextScreenshotTick = 0;
    void RecordScreenshot();
    void SaveScreenshot();


    // Optional target monitor placement for fullscreen windows.
    bool m_hasTargetMonitorIndex = false;
    uint32_t m_targetMonitorIndex = 0;
    bool m_hasTargetMonitorRect = false;
    RECT m_targetMonitorRect = {};

  public:
    CDisplayDX11();
    virtual ~CDisplayDX11();

    static const char* Description() { return "Direct3D 11 display"; }

    virtual bool Initialize() /* override */;
    virtual HWND Initialize(uint32_t width, uint32_t height, bool fullscreen) override;
    virtual HWND Initialize(HWND parentHwnd, bool preview) override;
    virtual HWND GetWindowHandle() override { return m_WindowHandle; }

    virtual void Title(const std::string& title) override;
    virtual void Update() override;
    virtual bool HasShaders() override { return true; }
    virtual void SwapBuffers() override;
    virtual void ToggleFullscreen() override;
    virtual bool SetFullscreen(const bool fullscreen) override;
    virtual bool IsFullscreen() const override { return m_bFullScreen; }
    double RefreshRateHz() override;
    // Block until the swap chain can take another frame (flip model only). Call before
    // rendering each frame, without holding the D3D11 context lock.
    // Returns false when this display should skip the frame (not the pacing display, and
    // its swap chain can't take another frame yet).
    bool WaitForNextFrame();
    // True for the one display that should wait for a vblank: the only display, or with
    // several, the one on the monitor with the highest refresh rate.
    bool IsPacingDisplay();
    bool IsEmbeddedSaverPreview() const { return m_bEmbeddedSaverPreview; }

#ifdef WIN32
    // Height in physical pixels to reserve at the top of the client area for a custom title bar.
    // Use this as the "spacer under titlebar" when laying out your UI.
    int GetCustomTitlebarHeightPx() const { return m_customTitlebarHeightPx; }

    // The window's current DPI (96 = 100%). Per-monitor: changes when it moves between monitors.
    UINT GetDpi() const;
    float TextScale() const override { return static_cast<float>(GetDpi()) / USER_DEFAULT_SCREEN_DPI; }

    /// Client-area height (px) excluded from the D3D video viewport (custom title strip when there is no WS_CAPTION).
    /// Matches `BuildBaseViewportForDisplay` / preserve-AR letterboxing; 0 when the full client is used for video.
    int GetVideoViewportTopInsetPx() const;
    int VideoTopInsetPx() const override { return GetVideoViewportTopInsetPx(); }

    // Caption button hit rects in *client* coordinates (only valid when custom chrome is enabled).
    const RECT& GetCaptionButtonMinRectPx() const { return m_captionBtnMinRect; }
    const RECT& GetCaptionButtonMaxRectPx() const { return m_captionBtnMaxRect; }
    const RECT& GetCaptionButtonCloseRectPx() const { return m_captionBtnCloseRect; }
    int GetCaptionButtonHoverId() const { return m_captionBtnHover; }
    int GetCaptionButtonPressedId() const { return m_captionBtnPressed; }

    const RECT& GetTitlebarGearRectPx() const { return m_titlebarGearRect; }
    const RECT& GetTitlebarFullscreenRectPx() const { return m_titlebarFullscreenRect; }
    const RECT& GetTitlebarMenuRectPx() const { return m_titlebarMenuRect; }

    // Window chrome action helpers for custom buttons.
    void WindowMinimize();
    void WindowToggleMaximizeRestore();
    void WindowClose();
#endif

    // Choose which monitor this display window should occupy when fullscreen.
    // Index is based on EnumDisplayMonitors ordering.
    void SetTargetMonitorIndex(uint32_t index) { m_hasTargetMonitorIndex = true; m_targetMonitorIndex = index; }
    void ClearTargetMonitor() { m_hasTargetMonitorIndex = false; m_hasTargetMonitorRect = false; }


    void SetMenuLoopRenderCallback(std::function<void()> cb) { m_menuLoopRenderCb = std::move(cb); }

    IDXGISwapChain* GetSwapChain() const { return m_swapChain.Get(); }

    ID3D11Device* GetDevice() const { return m_device.Get(); }
    ID3D11DeviceContext* GetContext() const { return m_context.Get(); }

    // Returns true after DXGI_ERROR_DEVICE_REMOVED/HUNG is received from Present.
    // All D3D11 operations will fail until the device is recreated.
    bool IsDeviceLost() const { return m_deviceLost; }
};

}