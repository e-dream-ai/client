#ifndef _DISPLAYVULKAN_H_
#define _DISPLAYVULKAN_H_

#ifndef LINUX_GNU
#error "DisplayVulkan.h is Linux-only"
#endif

#include <X11/Xlib.h>
#include <X11/Xatom.h>
#include <vulkan/vulkan.h>
#include <vulkan/vulkan_xlib.h>

#ifdef HAVE_WAYLAND
#include <wayland-client.h>
#include <wayland-cursor.h>
#include <vulkan/vulkan_wayland.h>
#include <xkbcommon/xkbcommon.h>
#include "xdg-shell-client-protocol.h"
#include "xdg-decoration-unstable-v1-client-protocol.h"
#ifdef HAVE_WLR_LAYER_SHELL
#include "wlr-layer-shell-unstable-v1-client-protocol.h"
#endif
#ifdef HAVE_WP_FRACTIONAL_SCALE
#include "fractional-scale-v1-client-protocol.h"
#include "viewporter-client-protocol.h"
#endif
#ifdef HAVE_LIBDECOR
#include <libdecor.h>
#endif
#endif

#include <atomic>
#include <chrono>
#include <memory>
#include <string>
#include <vector>
#include "DisplayOutput.h"

namespace DisplayOutput
{

/*
    CDisplayVulkan.

    Creates a window and a VkSurfaceKHR for Linux. At runtime:
      - Native Wayland (VK_KHR_wayland_surface) when WAYLAND_DISPLAY is set
        and XSCREENSAVER_WINDOW is not — requires HAVE_WAYLAND at build time.
      - X11 (VK_KHR_xlib_surface) otherwise, including XWayland sessions and
        XScreensaver embed mode (which is inherently X11).

    CRendererVulkan owns the device, swapchain, and pipelines; this class
    owns only the window and VkSurfaceKHR.
*/
class CDisplayVulkan : public CDisplayOutput
{
    // -----------------------------------------------------------------------
    // X11 state
    // -----------------------------------------------------------------------
    Display*  m_pDisplay       = nullptr;
    Window    m_Window         = 0;
    Atom      m_wmDeleteWindow = 0;
    Atom      m_netWmState     = 0;
    Atom      m_netWmFullscreen= 0;
    // CLIPBOARD selection: atoms, the text we own, and the last key press's time,
    // which XSetSelectionOwner takes (ICCCM: not CurrentTime).
    Atom      m_atomClipboard  = 0;
    Atom      m_atomUtf8String = 0;
    Atom      m_atomTargets    = 0;
    Atom      m_atomText       = 0;
    Atom      m_atomPasteProp  = 0;
    Time      m_lastX11KeyTime = CurrentTime;
    std::string m_x11ClipboardText;
    void        initX11Clipboard();
    std::string readX11Clipboard();
    void        writeX11Clipboard(const std::string& text);
    void        answerX11SelectionRequest(const XSelectionRequestEvent& request);

#ifdef HAVE_WAYLAND
    // -----------------------------------------------------------------------
    // Wayland state (populated only when m_bWayland == true)
    // -----------------------------------------------------------------------
    struct wl_display*    m_pWlDisplay    = nullptr;
    struct wl_surface*    m_pWlSurface    = nullptr;
    struct wl_surface*    m_pCursorSurface= nullptr;
    struct wl_compositor* m_pWlCompositor = nullptr;
    struct wl_shm*        m_pWlShm        = nullptr;
    struct xdg_wm_base*   m_pXdgWmBase    = nullptr;
    struct xdg_surface*   m_pXdgSurface   = nullptr;
    struct xdg_toplevel*  m_pXdgToplevel  = nullptr;
#ifdef HAVE_WLR_LAYER_SHELL
    struct zwlr_layer_shell_v1*   m_pLayerShell   = nullptr;
    struct zwlr_layer_surface_v1* m_pLayerSurface = nullptr;
#endif
    struct wl_output*     m_pLayerOutput  = nullptr;
    struct wl_seat*       m_pWlSeat       = nullptr;
    struct wl_keyboard*   m_pWlKeyboard   = nullptr;
    struct wl_pointer*    m_pWlPointer    = nullptr;
    struct wl_data_device_manager* m_pDataDeviceManager = nullptr;
    struct wl_data_device* m_pDataDevice    = nullptr;
    struct wl_data_offer* m_pSelectionOffer = nullptr; // current clipboard contents
    struct wl_data_source* m_pDataSource    = nullptr; // our copied text, while we own it
    std::string           m_wlClipboardText;            // what m_pDataSource offers
    uint32_t              m_lastKeySerial   = 0;        // set_selection needs an input serial
    struct zxdg_decoration_manager_v1*   m_pDecorationManager = nullptr;
    struct zxdg_toplevel_decoration_v1*  m_pToplevelDecoration = nullptr;
#ifdef HAVE_WP_FRACTIONAL_SCALE
    struct wp_fractional_scale_manager_v1* m_pFractionalScaleManager = nullptr;
    struct wp_fractional_scale_v1*         m_pFractionalScale        = nullptr;
    struct wp_viewporter*                  m_pViewporter             = nullptr;
    struct wp_viewport*                    m_pViewport               = nullptr;
#endif

    // Fractional scaling. Wayland sizes (configure events, libdecor, pointer
    // coordinates) are logical: the desktop scale isn't applied. m_Width/m_Height,
    // which the renderer, HUD and ImGui use, are the buffer's pixels: the logical
    // size times m_wlScale. With fractional-scale-v1 + viewporter, m_wlScale is the
    // compositor's preferred scale and the viewport maps the buffer back onto the
    // logical size; without them it stays 1 and the compositor enlarges the window.
    uint32_t m_logicalWidth  = 0;
    uint32_t m_logicalHeight = 0;
    double   m_wlScale       = 1.0;
    void setWaylandLogicalSize(uint32_t w, uint32_t h);
    // Preserve Aspect Ratio while an edge is dragged (#973): the compositor's last
    // proposed size, and which dimension the drag moves.
    int  m_proposedWidth   = 0;
    int  m_proposedHeight  = 0;
    bool m_bAspectByHeight = false;
    void snapToPreservedAspect(int& width, int& height);
    // Wayland: the logical size the window had before it went fullscreen, to go back to
    // (code review L10); 0 if it started fullscreen.
    uint32_t m_windowedWidth  = 0;
    uint32_t m_windowedHeight = 0;
    void rememberWindowedSize();
    void restoreWindowedSize();
    // Wayland without libdecor: we asked to enter or leave fullscreen, and no configure has
    // come since. One that disagrees then is from before the request (code review L9).
    bool m_bFullscreenRequestPending = false;
    int32_t toBufferPx(wl_fixed_t logical) const;
#ifdef HAVE_LIBDECOR
    struct libdecor*      m_pLibdecorContext = nullptr;
    struct libdecor_frame* m_pLibdecorFrame  = nullptr;
    bool                  m_bUsingLibdecor   = false;
#endif

    struct xkb_context*   m_pXkbContext   = nullptr;
    struct xkb_keymap*    m_pXkbKeymap    = nullptr;
    struct xkb_state*     m_pXkbState     = nullptr;
    // Key repeat, which a Wayland client does itself (code review L2): the compositor's
    // rate (keys a second, 0 = off) and delay (ms), and the key held, 0 for none.
    int32_t               m_repeatRate    = 25;
    int32_t               m_repeatDelay   = 600;
    uint32_t              m_repeatKey     = 0;
    std::chrono::steady_clock::time_point m_nextRepeat;
    void handleWaylandKey(uint32_t keycode, bool pressed);
    void repeatHeldKey();
    struct wl_cursor_theme* m_pCursorTheme = nullptr;
    struct wl_cursor*     m_pArrowCursor  = nullptr;
#ifdef HAVE_LIBDECOR
    struct wl_cursor*     m_pResizeTopCursor = nullptr;
    struct wl_cursor*     m_pResizeBottomCursor = nullptr;
    struct wl_cursor*     m_pResizeLeftCursor = nullptr;
    struct wl_cursor*     m_pResizeRightCursor = nullptr;
    struct wl_cursor*     m_pResizeTopLeftCursor = nullptr;
    struct wl_cursor*     m_pResizeTopRightCursor = nullptr;
    struct wl_cursor*     m_pResizeBottomLeftCursor = nullptr;
    struct wl_cursor*     m_pResizeBottomRightCursor = nullptr;
    uint32_t              m_lastPointerSerial = 0;
    bool                  m_bPointerInsideContent = false;
    bool                  m_bWaylandCursorHiddenApplied = false;
    int32_t               m_lastPointerX = 0;
    int32_t               m_lastPointerY = 0;
    enum libdecor_resize_edge m_hoverResizeEdge = LIBDECOR_RESIZE_EDGE_NONE;
#endif

    // One per wl_output global. The current mode's refresh rate comes from the
    // mode event and takes effect on done (issue #749).
    struct WaylandOutput
    {
        CDisplayVulkan* self = nullptr;
        wl_output* output = nullptr;
        uint32_t registryName = 0;
        int32_t physWidthMm = 0;
        int32_t pixelWidth = 0;
        int32_t refreshMhz = 0;
        int32_t pendingRefreshMhz = 0;
        std::string label; // "make model" from the geometry event
        std::string name;  // wl_output.name (v4)
        std::string description;
    };
    std::vector<std::unique_ptr<WaylandOutput>> m_wlOutputs;
    std::vector<wl_output*> m_wlEnteredOutputs; // outputs our surface is on

    bool initWayland(uint32_t w, uint32_t h, bool bFullscreen);
    void updateWaylandRefreshRate();
    void destroyWayland();
    void createDataDevice();
    std::string readClipboardText();
    void writeClipboardText(const std::string& text);
    static void onDataSourceSend(void*, wl_data_source*, const char*, int32_t);
    static void onDataSourceCancelled(void*, wl_data_source*);
    void updateWaylandCursor();
#ifdef HAVE_LIBDECOR
    enum libdecor_resize_edge getWaylandResizeEdge(int32_t x, int32_t y) const;
    struct wl_cursor* getWaylandCursorForEdge(enum libdecor_resize_edge edge) const;
#endif

    // Wayland listener callbacks (static so they match C function-pointer ABI)
    static void onRegistryGlobal(void*, wl_registry*, uint32_t, const char*, uint32_t);
    static void onRegistryGlobalRemove(void*, wl_registry*, uint32_t);
    static void onWlOutputGeometry(void*, wl_output*, int32_t, int32_t, int32_t,
                                   int32_t, int32_t, const char*, const char*, int32_t);
    static void onWlOutputMode(void*, wl_output*, uint32_t, int32_t, int32_t, int32_t);
    static void onWlOutputDone(void*, wl_output*);
    static void onWlOutputScale(void*, wl_output*, int32_t);
#ifdef WL_OUTPUT_NAME_SINCE_VERSION
    static void onWlOutputName(void*, wl_output*, const char*);
    static void onWlOutputDescription(void*, wl_output*, const char*);
#endif
    static void onSurfaceEnter(void*, wl_surface*, wl_output*);
    static void onSurfaceLeave(void*, wl_surface*, wl_output*);
#ifdef HAVE_WLR_LAYER_SHELL
    static void onLayerSurfaceConfigure(void*, zwlr_layer_surface_v1*, uint32_t, uint32_t, uint32_t);
    static void onLayerSurfaceClosed(void*, zwlr_layer_surface_v1*);
#endif
    static void onXdgWmBasePing(void*, xdg_wm_base*, uint32_t);
    static void onXdgSurfaceConfigure(void*, xdg_surface*, uint32_t);
    static void onXdgToplevelConfigure(void*, xdg_toplevel*, int32_t, int32_t, wl_array*);
    static void onXdgToplevelClose(void*, xdg_toplevel*);
    static void onSeatCapabilities(void*, wl_seat*, uint32_t);
    static void onSeatName(void*, wl_seat*, const char*);
    static void onDataDeviceSelection(void*, wl_data_device*, wl_data_offer*);
    static void onKeyboardKeymap(void*, wl_keyboard*, uint32_t, int32_t, uint32_t);
    static void onKeyboardEnter(void*, wl_keyboard*, uint32_t, wl_surface*, wl_array*);
    static void onKeyboardLeave(void*, wl_keyboard*, uint32_t, wl_surface*);
    static void onKeyboardKey(void*, wl_keyboard*, uint32_t, uint32_t, uint32_t, uint32_t);
    static void onKeyboardModifiers(void*, wl_keyboard*, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);
    static void onKeyboardRepeatInfo(void*, wl_keyboard*, int32_t, int32_t);
    static void onPointerEnter(void*, wl_pointer*, uint32_t, wl_surface*, wl_fixed_t, wl_fixed_t);
    static void onPointerLeave(void*, wl_pointer*, uint32_t, wl_surface*);
    static void onPointerMotion(void*, wl_pointer*, uint32_t, wl_fixed_t, wl_fixed_t);
    static void onPointerButton(void*, wl_pointer*, uint32_t, uint32_t, uint32_t, uint32_t);
    static void onPointerAxis(void*, wl_pointer*, uint32_t, uint32_t, wl_fixed_t);
#ifdef HAVE_WP_FRACTIONAL_SCALE
    static void onPreferredScale(void*, wp_fractional_scale_v1*, uint32_t);
#endif
#ifdef HAVE_LIBDECOR
    static void onLibdecorError(struct libdecor*, enum libdecor_error, const char*);
    static void onLibdecorConfigure(struct libdecor_frame*, struct libdecor_configuration*, void*);
    static void onLibdecorClose(struct libdecor_frame*, void*);
    static void onLibdecorCommit(struct libdecor_frame*, void*);
#endif
#endif

    bool      m_bWayland      = false;
    bool      m_bFullScreen   = false;
    // Wayland: false while the compositor picks the size (fullscreen, maximized, tiled).
    bool      m_bFloating     = true;
    // Preserve Aspect Ratio as last applied: 0 off, 16 for 16:9, 9 for 9:16 (#973).
    uint32_t  m_aspectMode    = 0;
    void applyPreservedAspect();
    uint32_t  m_WidthFS       = 0;
    uint32_t  m_HeightFS      = 0;
    bool      m_bScreensaver  = false;

    // Vulkan
    VkInstance   m_instance = VK_NULL_HANDLE;
    VkSurfaceKHR m_surface  = VK_NULL_HANDLE;

    // Layer-shell/background mode (wallpaper/screensaver integration).
    static inline bool s_wantLayerShell = false;
    static inline std::string s_wantOutputName;
    bool m_bLayerShell = false;
    bool m_bLayerSurfaceConfigured = false;

    // Detected refresh rate of the monitor the window is on; 0 = unknown.
    // Written on the event thread, read by the player (issue #749).
    std::atomic<double> m_RefreshRateHz{0.0};
    void setRefreshRateHz(double hz, const char* source);

    // X11: XRandR, loaded with dlopen so the build needs no libXrandr headers.
    int  m_xrrEventBase = -1;      // -1 = XRandR unavailable
    bool m_xRefreshDirty = false;  // window moved or the screen configuration changed
    void initXRandR();
    void updateX11RefreshRate();

    bool createVulkanInstance();
    void setFullScreen(bool enabled);
    void setWindowDecorations(bool enabled);
    void checkEvents();
    void applyInvisibleCursor();
    void applyDefaultCursor();

  public:
    CDisplayVulkan();
    virtual ~CDisplayVulkan();

    static void ConfigureWaylandLayerShell(bool enabled, const std::string& outputName = {})
    {
        s_wantLayerShell = enabled;
        s_wantOutputName = outputName;
    }
    static bool WantsWaylandLayerShell() { return s_wantLayerShell; }
    static const std::string& WantedWaylandOutputName() { return s_wantOutputName; }

    static const char* Description() { return "Linux Vulkan display"; }

    virtual bool Initialize(const uint32_t _width, const uint32_t _height,
                            const bool _bFullscreen) override;

    virtual void Title(const std::string& _title) override;
    virtual void Update() override;
    virtual void ToggleFullscreen() override { setFullScreen(!m_bFullScreen); }
    virtual bool IsFullscreen() const override { return m_bFullScreen; }
    virtual void SwapBuffers() override {} // presentation managed by RendererVulkan
    virtual bool HasShaders() override { return true; }
    double RefreshRateHz() override { return m_RefreshRateHz.load(); }

    // Accessors for CRendererVulkan
    VkInstance   GetInstance()  const { return m_instance; }
    VkSurfaceKHR GetSurface()   const { return m_surface; }
    Display*     GetXDisplay()  const { return m_pDisplay; }
    Window       GetXWindow()   const { return m_Window; }
    bool         IsWayland()    const { return m_bWayland; }
};

} // namespace DisplayOutput

#endif
