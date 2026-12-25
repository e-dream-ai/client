#ifndef WIN32

#include "DisplayVulkan.h"
#include "PlatformUtils_Internal.h"
#include "PlatformUtils.h"
#include "Log.h"
#include "Settings.h"
#include "FirstTimeSetupVulkan.h"
#include "SettingsDialogVulkan.h"

#include <X11/Xresource.h>
#include <X11/Xutil.h>
#include <X11/extensions/randr.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cerrno>
#include <dlfcn.h>
#include <type_traits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sys/select.h>
#ifdef HAVE_WAYLAND
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <unordered_map>
#include <sys/mman.h>
#include <unistd.h>
#endif

namespace DisplayOutput
{

namespace
{
constexpr uint32_t kWaylandButtonLeft = 0x110;

// The text an X11 keysym types, as NUL-terminated UTF-8 ("" for none). X11 and
// xkb keysyms are the same values, so xkbcommon does it when the build has it;
// otherwise Latin-1 and Unicode keysyms (0x01xxxxxx) cover typing an email,
// a login code and most Latin text.
void keysymToUtf8(KeySym ks, char (&out)[8])
{
    out[0] = '\0';
#ifdef HAVE_WAYLAND
    if (xkb_keysym_to_utf8(static_cast<xkb_keysym_t>(ks), out, sizeof out) <= 0)
        out[0] = '\0';
#else
    uint32_t cp = 0;
    if ((ks >= 0x20 && ks <= 0x7e) || (ks >= 0xa0 && ks <= 0xff))
        cp = static_cast<uint32_t>(ks);
    else if ((ks & 0xff000000UL) == 0x01000000UL)
        cp = static_cast<uint32_t>(ks & 0x00ffffffUL);
    if (cp == 0 || cp > 0x10ffff)
        return;
    int n = 0;
    if (cp < 0x80)        { out[n++] = static_cast<char>(cp); }
    else if (cp < 0x800)  { out[n++] = static_cast<char>(0xc0 | (cp >> 6)); }
    else if (cp < 0x10000){ out[n++] = static_cast<char>(0xe0 | (cp >> 12)); }
    else                  { out[n++] = static_cast<char>(0xf0 | (cp >> 18)); }
    if (cp >= 0x10000) out[n++] = static_cast<char>(0x80 | ((cp >> 12) & 0x3f));
    if (cp >= 0x800)   out[n++] = static_cast<char>(0x80 | ((cp >> 6) & 0x3f));
    if (cp >= 0x80)    out[n++] = static_cast<char>(0x80 | (cp & 0x3f));
    out[n] = '\0';
#endif
}

// The shape Preserve Aspect Ratio holds a w x h window to (#973): 16:9, or 9:16
// when the window is portrait and Rotate On Portrait Displays turns the video.
// False when the option is off.
bool preservedAspect(uint32_t w, uint32_t h, uint32_t& num, uint32_t& den)
{
    if (!g_Settings() || !g_Settings()->Get("settings.player.preserve_AR", false))
        return false;
    const bool portrait =
        h > w && g_Settings()->Get("settings.player.rotate_portrait", false);
    num = portrait ? 9 : 16;
    den = portrait ? 16 : 9;
    return true;
}

// Xft.dpi from the X resource database (0 if unset). Desktops set it to their
// scale x 96: GNOME at 200% on X11, and GNOME's xwayland-native-scaling on
// Wayland, where XWayland reports a fake 96 DPI screen size (issue #851).
float readXftDpi(Display* dpy)
{
    const char* rms = XResourceManagerString(dpy);
    if (!rms)
        return 0.f;
    XrmInitialize();
    XrmDatabase db = XrmGetStringDatabase(rms);
    if (!db)
        return 0.f;
    float dpi = 0.f;
    char* type = nullptr;
    XrmValue value{};
    if (XrmGetResource(db, "Xft.dpi", "Xft.Dpi", &type, &value) && value.addr)
        dpi = static_cast<float>(std::atof(value.addr));
    XrmDestroyDatabase(db);
    return dpi;
}
}

// ---------------------------------------------------------------------------
// Motif window-decoration hints (borderless windows, X11 only)
// ---------------------------------------------------------------------------
typedef struct {
    unsigned long flags, functions, decorations;
    long          input_mode;
    unsigned long status;
} MotifWmHints;
#define MWM_HINTS_DECORATIONS (1L << 1)

// ===========================================================================
// Wayland listener callbacks
// ===========================================================================
#ifdef HAVE_WAYLAND

#ifdef HAVE_LIBDECOR
namespace
{
wl_cursor* loadCursorWithFallbacks(wl_cursor_theme* theme,
                                   std::initializer_list<const char*> names)
{
    if (!theme)
        return nullptr;
    for (const char* name : names)
    {
        if (wl_cursor* cursor = wl_cursor_theme_get_cursor(theme, name))
            return cursor;
    }
    return nullptr;
}
}

void CDisplayVulkan::onLibdecorError(struct libdecor*,
                                     enum libdecor_error error,
                                     const char* message)
{
    g_Log->Warning("CDisplayVulkan: libdecor error %d: %s",
                   static_cast<int>(error), message ? message : "(unknown)");
}

void CDisplayVulkan::onLibdecorConfigure(struct libdecor_frame* frame,
                                         struct libdecor_configuration* configuration,
                                         void* data)
{
    auto* self = static_cast<CDisplayVulkan*>(data);
    int width = static_cast<int>(self->m_logicalWidth);
    int height = static_cast<int>(self->m_logicalHeight);

    const bool proposed =
        libdecor_configuration_get_content_size(configuration, frame, &width, &height);
    if (width <= 0) width = static_cast<int>(self->m_logicalWidth);
    if (height <= 0) height = static_cast<int>(self->m_logicalHeight);

    enum libdecor_window_state windowState = LIBDECOR_WINDOW_STATE_NONE;
    if (libdecor_configuration_get_window_state(configuration, &windowState))
    {
        const bool fullscreen = (windowState & LIBDECOR_WINDOW_STATE_FULLSCREEN) != 0;
        // The compositor can go fullscreen and back by itself (a shortcut, the window
        // menu): keep the windowed size to return to (code review L10).
        if (fullscreen && !self->m_bFullScreen)
            self->rememberWindowedSize();
        else if (!fullscreen && self->m_bFullScreen && !proposed)
        {
            self->restoreWindowedSize();
            width = static_cast<int>(self->m_logicalWidth);
            height = static_cast<int>(self->m_logicalHeight);
        }
        self->m_bFullScreen = fullscreen;
        self->m_bFloating =
            (windowState & (LIBDECOR_WINDOW_STATE_FULLSCREEN | LIBDECOR_WINDOW_STATE_MAXIMIZED |
                            LIBDECOR_WINDOW_STATE_TILED_LEFT | LIBDECOR_WINDOW_STATE_TILED_RIGHT |
                            LIBDECOR_WINDOW_STATE_TILED_TOP | LIBDECOR_WINDOW_STATE_TILED_BOTTOM)) == 0;
    }

    if (proposed && self->m_bFloating)
        self->snapToPreservedAspect(width, height);

    self->setWaylandLogicalSize(static_cast<uint32_t>(width), static_cast<uint32_t>(height));

    libdecor_state* state = libdecor_state_new(width, height);
    libdecor_frame_commit(frame, state, configuration);
    wl_surface_commit(self->m_pWlSurface);
    libdecor_state_free(state);
}

void CDisplayVulkan::onLibdecorClose(struct libdecor_frame*, void* data)
{
    // Each way the window can close is logged, so a quit nobody asked for can be traced
    // (code review L11).
    g_Log->Info("CDisplayVulkan: window closed (libdecor close)");
    static_cast<CDisplayVulkan*>(data)->m_bClosed = true;
}

void CDisplayVulkan::onLibdecorCommit(struct libdecor_frame*, void* data)
{
    auto* self = static_cast<CDisplayVulkan*>(data);
    if (self->m_pWlSurface)
        wl_surface_commit(self->m_pWlSurface);
}
#endif

// wl_output listener. Each output records its current mode's refresh rate for
// RefreshRateHz (issue #749), and logs its DPI for diagnostics only. uiScale
// comes only from the fractional-scale-v1 preferred scale (onPreferredScale),
// which also sizes the buffer, so the compositor no longer enlarges the window.
// Without that protocol the compositor does enlarge it, as for GTK/Qt apps, and
// uiScale stays put. Deriving uiScale from DPI or wl_output.scale on top of the
// compositor's enlargement double-scaled the UI, e.g. 1.67 x 1.25 on a 27" 4K
// display at 125%, which made the sign-in wizard overflow its window.
void CDisplayVulkan::onWlOutputGeometry(void* data, wl_output*, int32_t, int32_t,
                                        int32_t physical_width_mm, int32_t,
                                        int32_t, const char* make, const char* model,
                                        int32_t)
{
    auto* out = static_cast<WaylandOutput*>(data);
    out->physWidthMm = physical_width_mm;
    out->label = std::string(make ? make : "") + " " + (model ? model : "");
}
void CDisplayVulkan::onWlOutputMode(void* data, wl_output*, uint32_t flags,
                                    int32_t width, int32_t, int32_t refresh)
{
    auto* out = static_cast<WaylandOutput*>(data);
    if (flags & WL_OUTPUT_MODE_CURRENT)
    {
        out->pixelWidth = width;
        out->pendingRefreshMhz = refresh; // mHz
    }
}
void CDisplayVulkan::onWlOutputDone(void* data, wl_output*)
{
    auto* out = static_cast<WaylandOutput*>(data);
    g_Log->Info("CDisplayVulkan: wl_output done — %s physWidthMm=%d pixelWidth=%d refresh=%.3f Hz",
                out->label.c_str(), out->physWidthMm, out->pixelWidth,
                out->pendingRefreshMhz / 1000.0);
    if (out->physWidthMm > 0 && out->pixelWidth > 0)
    {
        float dpi = static_cast<float>(out->pixelWidth) * 25.4f
                    / static_cast<float>(out->physWidthMm);
        g_Log->Info("CDisplayVulkan: wl_output DPI=%.1f (uiScale %.3f, Wayland scale %.3f)",
                    dpi, PlatformUtils_GetUIScale(), out->self->m_wlScale);
    }
    out->refreshMhz = out->pendingRefreshMhz;
    out->self->updateWaylandRefreshRate();
}
void CDisplayVulkan::onWlOutputScale(void*, wl_output*, int32_t)
{
}

#ifdef WL_OUTPUT_NAME_SINCE_VERSION
void CDisplayVulkan::onWlOutputName(void* data, wl_output*, const char* name)
{
    auto* out = static_cast<WaylandOutput*>(data);
    if (name) out->name = name;
}

void CDisplayVulkan::onWlOutputDescription(void* data, wl_output*, const char* desc)
{
    auto* out = static_cast<WaylandOutput*>(data);
    if (desc) out->description = desc;
}
#endif

void CDisplayVulkan::onSurfaceEnter(void* data, wl_surface*, wl_output* output)
{
    auto* self = static_cast<CDisplayVulkan*>(data);
    // The compositor also sends enter for wl_output proxies other code on this
    // connection bound (libdecor's GTK plugin binds its own); count only ours.
    const auto& outs = self->m_wlOutputs;
    if (std::none_of(outs.begin(), outs.end(),
                     [output](const auto& o) { return o->output == output; }))
        return;
    auto& entered = self->m_wlEnteredOutputs;
    if (std::find(entered.begin(), entered.end(), output) == entered.end())
        entered.push_back(output);
    self->updateWaylandRefreshRate();
}
void CDisplayVulkan::onSurfaceLeave(void* data, wl_surface*, wl_output* output)
{
    auto* self = static_cast<CDisplayVulkan*>(data);
    auto& entered = self->m_wlEnteredOutputs;
    entered.erase(std::remove(entered.begin(), entered.end(), output), entered.end());
    self->updateWaylandRefreshRate();
}

// The refresh rate of the output the window is on. When it spans several, the
// fastest one, as on Windows. Before the surface has entered any output (it
// isn't mapped yet), the only output if there is just one, else unknown.
// Between a leave and the next enter (the compositor sends both when a window
// moves, and sometimes on a stall), the last rate stays.
void CDisplayVulkan::updateWaylandRefreshRate()
{
    if (m_wlEnteredOutputs.empty() && m_wlOutputs.size() > 1 && m_RefreshRateHz.load() > 0.0)
        return;

    const WaylandOutput* best = nullptr;
    for (const auto& out : m_wlOutputs)
    {
        const bool entered = std::find(m_wlEnteredOutputs.begin(), m_wlEnteredOutputs.end(),
                                       out->output) != m_wlEnteredOutputs.end();
        if (!entered && !(m_wlEnteredOutputs.empty() && m_wlOutputs.size() == 1))
            continue;
        if (out->refreshMhz > 0 && (!best || out->refreshMhz > best->refreshMhz))
            best = out.get();
    }
    setRefreshRateHz(best ? best->refreshMhz / 1000.0 : 0.0,
                     best ? best->label.c_str() : "no output");
}

// Clipboard (wl_data_device) — the wizard's and Settings' cut, copy and paste, with no
// helper programs (wl-copy, wl-paste), which a stock desktop doesn't have.
namespace {
// The text types we offer when we copy, best first.
const char* const kTextMimes[] = {
    "text/plain;charset=utf-8", "UTF8_STRING", "text/plain", "STRING", "TEXT",
};

// Best text MIME type each live offer advertised.
std::unordered_map<wl_data_offer*, std::string> s_offerTextMime;

int textMimeRank(const char* mime)
{
    for (int i = 0; i < 5; ++i)
        if (strcmp(mime, kTextMimes[i]) == 0) return i;
    return -1;
}

void onDataOfferOffer(void*, wl_data_offer* offer, const char* mime)
{
    const int rank = textMimeRank(mime);
    if (rank < 0) return;
    std::string& best = s_offerTextMime[offer];
    if (best.empty() || rank < textMimeRank(best.c_str()))
        best = mime;
}
void onDataOfferSourceActions(void*, wl_data_offer*, uint32_t) {}
void onDataOfferAction(void*, wl_data_offer*, uint32_t) {}
const wl_data_offer_listener s_dataOfferListener = {
    onDataOfferOffer, onDataOfferSourceActions, onDataOfferAction,
};

void destroyOffer(wl_data_offer* offer)
{
    if (!offer) return;
    s_offerTextMime.erase(offer);
    wl_data_offer_destroy(offer);
}

void onDataDeviceDataOffer(void*, wl_data_device*, wl_data_offer* offer)
{
    wl_data_offer_add_listener(offer, &s_dataOfferListener, nullptr);
}
// Drag-and-drop isn't supported; release the offer straight away.
void onDataDeviceEnter(void*, wl_data_device*, uint32_t, wl_surface*,
                       wl_fixed_t, wl_fixed_t, wl_data_offer* offer)
{
    destroyOffer(offer);
}
void onDataDeviceLeave(void*, wl_data_device*) {}
void onDataDeviceMotion(void*, wl_data_device*, uint32_t, wl_fixed_t, wl_fixed_t) {}
void onDataDeviceDrop(void*, wl_data_device*) {}
} // namespace

void CDisplayVulkan::onDataDeviceSelection(void* data, wl_data_device*, wl_data_offer* offer)
{
    auto* self = static_cast<CDisplayVulkan*>(data);
    if (self->m_pSelectionOffer != offer)
        destroyOffer(self->m_pSelectionOffer);
    self->m_pSelectionOffer = offer;
}

// Needs both the seat and the data device manager, whichever is bound last.
void CDisplayVulkan::createDataDevice()
{
    if (m_pDataDevice || !m_pDataDeviceManager || !m_pWlSeat)
        return;
    m_pDataDevice = wl_data_device_manager_get_data_device(m_pDataDeviceManager, m_pWlSeat);
    static const wl_data_device_listener s_dataDeviceListener = {
        onDataDeviceDataOffer, onDataDeviceEnter, onDataDeviceLeave,
        onDataDeviceMotion, onDataDeviceDrop, onDataDeviceSelection,
    };
    wl_data_device_add_listener(m_pDataDevice, &s_dataDeviceListener, this);
    PlatformUtils_SetClipboardReader([this]() { return readClipboardText(); });
    PlatformUtils_SetClipboardWriter([this](const std::string& text) { writeClipboardText(text); });
}

// Copy: offer the text as a data source and make it the selection. The compositor asks
// for it (send) when another app pastes, until someone else copies (cancelled).
void CDisplayVulkan::writeClipboardText(const std::string& text)
{
    if (!m_pDataDevice || !m_pDataDeviceManager)
        return;
    if (m_pDataSource)
        wl_data_source_destroy(m_pDataSource);
    m_wlClipboardText = text;
    m_pDataSource = wl_data_device_manager_create_data_source(m_pDataDeviceManager);
    static const wl_data_source_listener s_sourceListener = {
        [](void*, wl_data_source*, const char*) {},            // target (drag-and-drop)
        onDataSourceSend,
        onDataSourceCancelled,
        [](void*, wl_data_source*) {},                         // dnd_drop_performed
        [](void*, wl_data_source*) {},                         // dnd_finished
        [](void*, wl_data_source*, uint32_t) {},               // action
    };
    wl_data_source_add_listener(m_pDataSource, &s_sourceListener, this);
    for (const char* mime : kTextMimes)
        wl_data_source_offer(m_pDataSource, mime);
    // The serial of the key press that copied (Ctrl+C); the compositor refuses a stale one.
    wl_data_device_set_selection(m_pDataDevice, m_pDataSource, m_lastKeySerial);
    wl_display_flush(m_pWlDisplay);
}

void CDisplayVulkan::onDataSourceSend(void* data, wl_data_source*, const char*, int32_t fd)
{
    auto* self = static_cast<CDisplayVulkan*>(data);
    // A pipe holds 64 KB, so short text goes at once; don't let a reader that never
    // reads hang the UI.
    const std::string& text = self->m_wlClipboardText;
    // A reader that closes early would raise SIGPIPE, which kills the process: block it
    // on this thread while writing, and drop one that came.
    sigset_t pipeSet, oldSet;
    sigemptyset(&pipeSet);
    sigaddset(&pipeSet, SIGPIPE);
    pthread_sigmask(SIG_BLOCK, &pipeSet, &oldSet);
    size_t done = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
    while (done < text.size())
    {
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - std::chrono::steady_clock::now()).count();
        pollfd pfd{fd, POLLOUT, 0};
        if (left <= 0 || poll(&pfd, 1, static_cast<int>(left)) <= 0)
            break;
        const ssize_t n = write(fd, text.data() + done, text.size() - done);
        if (n <= 0)
            break;
        done += static_cast<size_t>(n);
    }
    close(fd);
    const timespec noWait{0, 0};
    while (sigtimedwait(&pipeSet, nullptr, &noWait) > 0) {}
    pthread_sigmask(SIG_SETMASK, &oldSet, nullptr);
}

void CDisplayVulkan::onDataSourceCancelled(void* data, wl_data_source* source)
{
    auto* self = static_cast<CDisplayVulkan*>(data);
    if (self->m_pDataSource == source)
    {
        self->m_pDataSource = nullptr;
        self->m_wlClipboardText.clear();
    }
    wl_data_source_destroy(source);
}

std::string CDisplayVulkan::readClipboardText()
{
    // Our own copy: reading it through the offer would wait on ourselves to send it.
    if (m_pDataSource)
        return m_wlClipboardText;
    auto it = s_offerTextMime.find(m_pSelectionOffer);
    if (!m_pSelectionOffer || it == s_offerTextMime.end())
        return {};

    int fds[2];
    if (pipe2(fds, O_CLOEXEC) != 0)
        return {};
    wl_data_offer_receive(m_pSelectionOffer, it->second.c_str(), fds[1]);
    close(fds[1]);
    wl_display_flush(m_pWlDisplay);

    // The source app writes asynchronously; don't let a stuck one hang the UI.
    std::string text;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
    char buf[4096];
    while (text.size() < 64 * 1024)
    {
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - std::chrono::steady_clock::now()).count();
        pollfd pfd{fds[0], POLLIN, 0};
        if (left <= 0 || poll(&pfd, 1, static_cast<int>(left)) <= 0)
            break;
        const ssize_t n = read(fds[0], buf, sizeof buf);
        if (n <= 0)
            break;
        text.append(buf, static_cast<size_t>(n));
    }
    close(fds[0]);
    return text;
}

void CDisplayVulkan::onRegistryGlobal(void* data, wl_registry* registry,
                                       uint32_t name, const char* interface,
                                       uint32_t version)
{
    auto* self = static_cast<CDisplayVulkan*>(data);
    g_Log->Info("CDisplayVulkan: Wayland global: %s (v%u)", interface, version);
    if (strcmp(interface, wl_compositor_interface.name) == 0)
    {
        self->m_pWlCompositor = static_cast<wl_compositor*>(
            wl_registry_bind(registry, name, &wl_compositor_interface, 4));
    }
    else if (strcmp(interface, wl_shm_interface.name) == 0)
    {
        self->m_pWlShm = static_cast<wl_shm*>(
            wl_registry_bind(registry, name, &wl_shm_interface, 1));
    }
    else if (strcmp(interface, xdg_wm_base_interface.name) == 0)
    {
        self->m_pXdgWmBase = static_cast<xdg_wm_base*>(
            wl_registry_bind(registry, name, &xdg_wm_base_interface, 1));
        static const xdg_wm_base_listener s_wmbListener = { onXdgWmBasePing };
        xdg_wm_base_add_listener(self->m_pXdgWmBase, &s_wmbListener, nullptr);
    }
    else if (strcmp(interface, wl_seat_interface.name) == 0)
    {
        self->m_pWlSeat = static_cast<wl_seat*>(
            wl_registry_bind(registry, name, &wl_seat_interface, 4));
        static const wl_seat_listener s_seatListener = {
            onSeatCapabilities,
            onSeatName,
        };
        wl_seat_add_listener(self->m_pWlSeat, &s_seatListener, self);
        self->createDataDevice();
    }
    else if (strcmp(interface, wl_data_device_manager_interface.name) == 0)
    {
        self->m_pDataDeviceManager = static_cast<wl_data_device_manager*>(
            wl_registry_bind(registry, name, &wl_data_device_manager_interface,
                             version < 3 ? version : 3));
        self->createDataDevice();
    }
    else if (strcmp(interface, zxdg_decoration_manager_v1_interface.name) == 0)
    {
        self->m_pDecorationManager = static_cast<zxdg_decoration_manager_v1*>(
            wl_registry_bind(registry, name, &zxdg_decoration_manager_v1_interface, 1));
    }
#ifdef HAVE_WP_FRACTIONAL_SCALE
    else if (strcmp(interface, wp_fractional_scale_manager_v1_interface.name) == 0)
    {
        self->m_pFractionalScaleManager = static_cast<wp_fractional_scale_manager_v1*>(
            wl_registry_bind(registry, name, &wp_fractional_scale_manager_v1_interface, 1));
    }
    else if (strcmp(interface, wp_viewporter_interface.name) == 0)
    {
        self->m_pViewporter = static_cast<wp_viewporter*>(
            wl_registry_bind(registry, name, &wp_viewporter_interface, 1));
    }
#endif
#ifdef HAVE_WLR_LAYER_SHELL
    else if (strcmp(interface, zwlr_layer_shell_v1_interface.name) == 0)
    {
        // The bundled protocol XML defines version 1, and we only use v1 requests.
        self->m_pLayerShell = static_cast<zwlr_layer_shell_v1*>(
            wl_registry_bind(registry, name, &zwlr_layer_shell_v1_interface, 1));
    }
#endif
    else if (strcmp(interface, "wl_output") == 0 && version >= 2)
    {
        // Every output: its current mode gives the refresh rate, and the
        // surface's enter/leave events say which one the window is on.
        // Bind v4 when available so we get name/description for --output selection.
        static const wl_output_listener s_wlOutputListener = {
            onWlOutputGeometry, onWlOutputMode, onWlOutputDone, onWlOutputScale,
#ifdef WL_OUTPUT_NAME_SINCE_VERSION
            onWlOutputName, onWlOutputDescription,
#endif
        };
        auto out = std::make_unique<WaylandOutput>();
        out->self = self;
        out->registryName = name;
#ifdef WL_OUTPUT_NAME_SINCE_VERSION
        const uint32_t bindVersion = version >= 4 ? 4 : 2;
#else
        const uint32_t bindVersion = 2;
#endif
        out->output = static_cast<wl_output*>(
            wl_registry_bind(registry, name, &wl_output_interface, bindVersion));
        wl_output_add_listener(out->output, &s_wlOutputListener, out.get());
        self->m_wlOutputs.push_back(std::move(out));
    }
}

void CDisplayVulkan::onRegistryGlobalRemove(void* data, wl_registry*, uint32_t name)
{
    // An output was unplugged.
    auto* self = static_cast<CDisplayVulkan*>(data);
    auto& outputs = self->m_wlOutputs;
    for (auto it = outputs.begin(); it != outputs.end(); ++it)
    {
        if ((*it)->registryName != name)
            continue;
        wl_output* output = (*it)->output;
        if (self->m_pLayerOutput == output)
            self->m_pLayerOutput = nullptr;
        auto& entered = self->m_wlEnteredOutputs;
        entered.erase(std::remove(entered.begin(), entered.end(), output), entered.end());
        wl_output_destroy(output);
        outputs.erase(it);
        self->updateWaylandRefreshRate();
        return;
    }
}

void CDisplayVulkan::onXdgWmBasePing(void*, xdg_wm_base* base, uint32_t serial)
{
    xdg_wm_base_pong(base, serial);
}

void CDisplayVulkan::onXdgSurfaceConfigure(void* data, xdg_surface* surface,
                                            uint32_t serial)
{
    xdg_surface_ack_configure(surface, serial);
    wl_surface_commit(static_cast<CDisplayVulkan*>(data)->m_pWlSurface);
}

void CDisplayVulkan::onXdgToplevelConfigure(void* data, xdg_toplevel*,
                                             int32_t width, int32_t height,
                                             wl_array* states)
{
    auto* self = static_cast<CDisplayVulkan*>(data);

    // Check whether the compositor considers us fullscreen right now, and whether
    // it, not us, picks the size (fullscreen, maximized or tiled).
    bool compositorFullscreen = false;
    bool floating = true;
    {
        const uint32_t* end = static_cast<uint32_t*>(
            static_cast<void*>(static_cast<char*>(states->data) + states->size));
        for (uint32_t* s = static_cast<uint32_t*>(states->data); s < end; ++s)
        {
            if (*s == XDG_TOPLEVEL_STATE_FULLSCREEN)
                compositorFullscreen = true;
            if (*s == XDG_TOPLEVEL_STATE_FULLSCREEN || *s == XDG_TOPLEVEL_STATE_MAXIMIZED ||
                *s == XDG_TOPLEVEL_STATE_TILED_LEFT || *s == XDG_TOPLEVEL_STATE_TILED_RIGHT ||
                *s == XDG_TOPLEVEL_STATE_TILED_TOP || *s == XDG_TOPLEVEL_STATE_TILED_BOTTOM)
                floating = false;
        }
    }

    g_Log->Info("CDisplayVulkan: onXdgToplevelConfigure %dx%d fullscreen=%d (want=%d)",
                width, height, (int)compositorFullscreen, (int)self->m_bFullScreen);

    const bool requestPending = self->m_bFullscreenRequestPending;
    self->m_bFullscreenRequestPending = false;
    if (compositorFullscreen != self->m_bFullScreen)
    {
        // Sent before the compositor saw our request to enter or leave fullscreen: stale.
        if (requestPending)
            return;
        // The compositor entered or left fullscreen by itself, from a shortcut or the
        // window menu (KDE, Sway). It used to be dropped as stale, so the window showed
        // fullscreen while we kept the old size and thought it windowed (code review L9).
        g_Log->Info("CDisplayVulkan: the compositor %s fullscreen",
                    compositorFullscreen ? "entered" : "left");
        if (compositorFullscreen)
            self->rememberWindowedSize();
        self->m_bFullScreen = compositorFullscreen;
        // Leaving with 0x0 (the client picks): go back to the windowed size.
        if (!compositorFullscreen && (width <= 0 || height <= 0))
            self->restoreWindowedSize();
    }

    self->m_bFloating = floating;

    // width/height == 0 means "compositor defers to us — keep requested size"
    if (width > 0 && height > 0)
    {
        if (floating)
            self->snapToPreservedAspect(width, height);
        self->setWaylandLogicalSize(static_cast<uint32_t>(width), static_cast<uint32_t>(height));
    }
}

// Wayland: keeps the floating window's size on the way into fullscreen, and goes back to it
// on the way out (code review L10). Leaving fullscreen used to always give 1280x720.
void CDisplayVulkan::rememberWindowedSize()
{
    if (m_bFullScreen || !m_bFloating || m_logicalWidth == 0 || m_logicalHeight == 0)
        return;
    m_windowedWidth  = m_logicalWidth;
    m_windowedHeight = m_logicalHeight;
}

void CDisplayVulkan::restoreWindowedSize()
{
    if (m_windowedWidth > 0 && m_windowedHeight > 0)
        setWaylandLogicalSize(m_windowedWidth, m_windowedHeight);
    else
        setWaylandLogicalSize(1280, 720);  // it started fullscreen
}

// Preserve Aspect Ratio (#973): turns the size the compositor proposes for a
// floating window into the nearest one of the preserved shape. On Wayland the
// client has the last word on its size, and isn't told which edge is dragged. A
// drag's proposals are the size at its start plus the pointer's travel, so the
// dimension that differs from the previous proposal is the one being dragged,
// and the other follows it. A corner drag goes by width, as on macOS.
void CDisplayVulkan::snapToPreservedAspect(int& width, int& height)
{
    if (width != m_proposedWidth)
        m_bAspectByHeight = false;
    else if (height != m_proposedHeight)
        m_bAspectByHeight = true;
    m_proposedWidth  = width;
    m_proposedHeight = height;

    // Our own size back again (a focus change, say): nothing to snap.
    if (width == static_cast<int>(m_logicalWidth) && height == static_cast<int>(m_logicalHeight))
        return;

    uint32_t num = 0, den = 0;
    if (!preservedAspect(static_cast<uint32_t>(width), static_cast<uint32_t>(height), num, den))
        return;
    if (m_bAspectByHeight)
        width = std::max(1, static_cast<int>(std::lround(height * double(num) / den)));
    else
        height = std::max(1, static_cast<int>(std::lround(width * double(den) / num)));
}

// Records the logical (unscaled) window size and sets the buffer size, in
// m_Width/m_Height, to it times the Wayland scale. The renderer recreates the
// swapchain when m_Width/m_Height change. The viewport shows the buffer at the
// logical size; its destination takes effect at the next commit, before or with
// the first buffer of the new size, so the window doesn't jump in size.
void CDisplayVulkan::setWaylandLogicalSize(uint32_t w, uint32_t h)
{
    if (w == 0 || h == 0)
        return;
    m_logicalWidth  = w;
    m_logicalHeight = h;
    // Rounded half away from zero, as fractional-scale-v1 specifies.
    m_Width  = static_cast<uint32_t>(std::lround(w * m_wlScale));
    m_Height = static_cast<uint32_t>(std::lround(h * m_wlScale));
#ifdef HAVE_WP_FRACTIONAL_SCALE
    if (m_pViewport)
        wp_viewport_set_destination(m_pViewport, static_cast<int32_t>(w), static_cast<int32_t>(h));
#endif
}

// A pointer coordinate (logical, surface-local) in buffer pixels, the space the
// renderer, ImGui and the HUD work in.
int32_t CDisplayVulkan::toBufferPx(wl_fixed_t logical) const
{
    return static_cast<int32_t>(std::floor(wl_fixed_to_double(logical) * m_wlScale));
}

#ifdef HAVE_WP_FRACTIONAL_SCALE
// The compositor's preferred scale for our surface, in 120ths (160 = 133%). Sent
// when the surface is created or moves to an output with a different scale.
void CDisplayVulkan::onPreferredScale(void* data, wp_fractional_scale_v1*, uint32_t scale120)
{
    auto* self = static_cast<CDisplayVulkan*>(data);
    const double scale = scale120 / 120.0;
    if (scale <= 0.0 || scale == self->m_wlScale)
        return;
    self->m_wlScale = scale;
    // The UI is drawn this much larger into a buffer this much larger, which the
    // compositor shows without enlarging, so it looks the same size, but sharp.
    PlatformUtils_SetUIScale(static_cast<float>(scale));
    self->setWaylandLogicalSize(self->m_logicalWidth, self->m_logicalHeight);
    g_Log->Info("CDisplayVulkan: Wayland preferred scale %.3f: logical %ux%u, buffer %ux%u",
                scale, self->m_logicalWidth, self->m_logicalHeight, self->m_Width, self->m_Height);
}
#endif

void CDisplayVulkan::onXdgToplevelClose(void* data, xdg_toplevel*)
{
    g_Log->Info("CDisplayVulkan: window closed (xdg_toplevel close)");
    static_cast<CDisplayVulkan*>(data)->m_bClosed = true;
}

#ifdef HAVE_WLR_LAYER_SHELL
void CDisplayVulkan::onLayerSurfaceConfigure(void* data, zwlr_layer_surface_v1* surface,
                                             uint32_t serial, uint32_t width, uint32_t height)
{
    auto* self = static_cast<CDisplayVulkan*>(data);
    zwlr_layer_surface_v1_ack_configure(surface, serial);
    if (width == 0 || height == 0)
    {
        g_Log->Error("CDisplayVulkan: layer-surface configure gave invalid size %ux%u",
                     width, height);
        return;
    }
    self->setWaylandLogicalSize(width, height);
    self->m_bLayerSurfaceConfigured = true;
    if (self->m_pWlSurface)
        wl_surface_commit(self->m_pWlSurface);
}

void CDisplayVulkan::onLayerSurfaceClosed(void* data, zwlr_layer_surface_v1*)
{
    auto* self = static_cast<CDisplayVulkan*>(data);
    g_Log->Info("CDisplayVulkan: layer surface closed");
    self->m_bClosed = true;
}
#endif

bool CDisplayVulkan::initWayland(uint32_t w, uint32_t h, bool bFullscreen)
{
    m_logicalWidth  = w;
    m_logicalHeight = h;
    // libwayland handles WAYLAND_SOCKET itself (with WAYLAND_SOCKET taking
    // precedence over WAYLAND_DISPLAY) and takes ownership of the fd.
    m_pWlDisplay = wl_display_connect(nullptr);
    if (!m_pWlDisplay)
    {
        g_Log->Error("CDisplayVulkan: wl_display_connect failed");
        return false;
    }

    wl_registry* registry = wl_display_get_registry(m_pWlDisplay);
    static const wl_registry_listener s_regListener = {
        onRegistryGlobal,
        onRegistryGlobalRemove,
    };
    wl_registry_add_listener(registry, &s_regListener, this);
    wl_display_roundtrip(m_pWlDisplay);  // bind globals
    wl_display_roundtrip(m_pWlDisplay);  // receive seat/output details

    if (!m_pWlCompositor || !m_pWlShm)
    {
        g_Log->Error("CDisplayVulkan: Wayland compositor or shm unavailable");
        return false;
    }

    const char* envOut = getenv("WLR_LAYER_SHELL_OUTPUT_NAME");
    const bool wantLayer = s_wantLayerShell || (envOut && *envOut);
    std::string wantOutput = s_wantOutputName;
    if (wantOutput.empty())
    {
        if (envOut && *envOut) wantOutput = envOut;
    }
    if (wantLayer)
    {
#ifdef HAVE_WLR_LAYER_SHELL
        if (!m_pLayerShell)
        {
            g_Log->Error("CDisplayVulkan: --wlr-layer-shell requested but zwlr_layer_shell_v1 is unavailable");
            return false;
        }
        m_bLayerShell = true;
        m_bFullScreen = true;
        m_bFloating = false;
#else
        g_Log->Error("CDisplayVulkan: layer-shell mode requested but this build was compiled without -DENABLE_WLR_LAYER_SHELL=ON");
        return false;
#endif
    }
    else if (!m_pXdgWmBase)
    {
        g_Log->Error("CDisplayVulkan: Wayland xdg_wm_base unavailable");
        return false;
    }

    m_pWlSurface = wl_compositor_create_surface(m_pWlCompositor);
    static const wl_surface_listener s_surfaceListener = {
        // preferred_buffer_scale/transform (v6) stay null: the compositor is
        // bound at v4, and older headers don't have those fields.
        onSurfaceEnter, onSurfaceLeave,
    };
    wl_surface_add_listener(m_pWlSurface, &s_surfaceListener, this);
#ifdef HAVE_WP_FRACTIONAL_SCALE
    // Fractional scaling needs both: the preferred scale, and a viewport to show
    // the larger buffer at the logical size (buffer_scale only takes integers).
    if (m_pFractionalScaleManager && m_pViewporter)
    {
        m_pViewport = wp_viewporter_get_viewport(m_pViewporter, m_pWlSurface);
        m_pFractionalScale = wp_fractional_scale_manager_v1_get_fractional_scale(
            m_pFractionalScaleManager, m_pWlSurface);
        static const wp_fractional_scale_v1_listener s_fractionalScaleListener = {
            onPreferredScale,
        };
        wp_fractional_scale_v1_add_listener(m_pFractionalScale, &s_fractionalScaleListener, this);
        setWaylandLogicalSize(w, h);
        g_Log->Info("CDisplayVulkan: fractional scaling enabled (fractional-scale-v1 + viewporter)");
    }
    else
    {
        g_Log->Info("CDisplayVulkan: no fractional-scale-v1/viewporter; the compositor scales the window");
    }
#endif

#ifdef HAVE_WLR_LAYER_SHELL
    if (m_bLayerShell)
    {
        // Select target output by wl_output.name / description / make+model.
        for (const auto& out : m_wlOutputs)
        {
            if (!out || !out->output) continue;
            if (!wantOutput.empty() &&
                (out->name == wantOutput || out->description == wantOutput || out->label == wantOutput))
            {
                m_pLayerOutput = out->output;
                g_Log->Info("CDisplayVulkan: layer-shell output selected: %s", wantOutput.c_str());
                break;
            }
        }
        if (!wantOutput.empty() && !m_pLayerOutput)
        {
            std::string avail;
            for (const auto& out : m_wlOutputs)
            {
                if (!out || !out->output) continue;
                if (!avail.empty()) avail += ", ";
                avail += out->name.empty() ? "(unnamed)" : out->name;
                if (!out->description.empty()) avail += " [" + out->description + "]";
                else if (!out->label.empty() && out->label != out->name) avail += " [" + out->label + "]";
            }
            g_Log->Error("CDisplayVulkan: requested Wayland output '%s' not found. Available: %s",
                         wantOutput.c_str(), avail.empty() ? "(none)" : avail.c_str());
            return false;
        }

        static const zwlr_layer_surface_v1_listener s_layerListener = {
            onLayerSurfaceConfigure,
            onLayerSurfaceClosed,
        };
        m_pLayerSurface = zwlr_layer_shell_v1_get_layer_surface(
            m_pLayerShell, m_pWlSurface, m_pLayerOutput,
            ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND, "infinidream");
        if (!m_pLayerSurface)
        {
            g_Log->Error("CDisplayVulkan: zwlr_layer_shell_v1_get_layer_surface failed");
            return false;
        }
        zwlr_layer_surface_v1_add_listener(m_pLayerSurface, &s_layerListener, this);
        zwlr_layer_surface_v1_set_anchor(m_pLayerSurface,
            ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM |
            ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
        zwlr_layer_surface_v1_set_exclusive_zone(m_pLayerSurface, -1);
        zwlr_layer_surface_v1_set_keyboard_interactivity(m_pLayerSurface, 0);
        zwlr_layer_surface_v1_set_size(m_pLayerSurface, 0, 0);
        // Wallpaper surfaces must never take pointer input from the desktop.
        if (wl_region* emptyRegion = wl_compositor_create_region(m_pWlCompositor))
        {
            wl_surface_set_input_region(m_pWlSurface, emptyRegion);
            wl_region_destroy(emptyRegion);
        }
        wl_surface_commit(m_pWlSurface);
        wl_display_roundtrip(m_pWlDisplay);
        if (!m_bLayerSurfaceConfigured)
        {
            // Some compositors need another dispatch cycle.
            wl_display_flush(m_pWlDisplay);
            wl_display_roundtrip(m_pWlDisplay);
        }
        if (!m_bLayerSurfaceConfigured)
        {
            g_Log->Error("CDisplayVulkan: layer-surface never received a valid configure event");
            return false;
        }
        g_Log->Info("CDisplayVulkan: Wayland layer-shell initialized %ux%u (output=%s)",
                    m_Width, m_Height, wantOutput.empty() ? "(default)" : wantOutput.c_str());
        return true;
    }
#endif // HAVE_WLR_LAYER_SHELL

    m_pCursorSurface = wl_compositor_create_surface(m_pWlCompositor);

    const char* cursorTheme = getenv("XCURSOR_THEME");
    int cursorSize = 24;
    if (const char* xcursorSize = getenv("XCURSOR_SIZE"))
    {
        const int parsedSize = atoi(xcursorSize);
        if (parsedSize > 0)
            cursorSize = parsedSize;
    }
    m_pCursorTheme = wl_cursor_theme_load(cursorTheme, cursorSize, m_pWlShm);
    if (m_pCursorTheme)
    {
        m_pArrowCursor = loadCursorWithFallbacks(
            m_pCursorTheme, {"left_ptr", "default"});
        m_pResizeTopCursor = loadCursorWithFallbacks(
            m_pCursorTheme, {"top_side", "n-resize"});
        m_pResizeBottomCursor = loadCursorWithFallbacks(
            m_pCursorTheme, {"bottom_side", "s-resize"});
        m_pResizeLeftCursor = loadCursorWithFallbacks(
            m_pCursorTheme, {"left_side", "w-resize"});
        m_pResizeRightCursor = loadCursorWithFallbacks(
            m_pCursorTheme, {"right_side", "e-resize"});
        m_pResizeTopLeftCursor = loadCursorWithFallbacks(
            m_pCursorTheme, {"top_left_corner", "nw-resize"});
        m_pResizeTopRightCursor = loadCursorWithFallbacks(
            m_pCursorTheme, {"top_right_corner", "ne-resize"});
        m_pResizeBottomLeftCursor = loadCursorWithFallbacks(
            m_pCursorTheme, {"bottom_left_corner", "sw-resize"});
        m_pResizeBottomRightCursor = loadCursorWithFallbacks(
            m_pCursorTheme, {"bottom_right_corner", "se-resize"});
    }
    if (!m_pArrowCursor)
        g_Log->Warning("CDisplayVulkan: failed to load Wayland arrow cursor");

#ifdef HAVE_LIBDECOR
    const bool useLibdecor = (m_pDecorationManager == nullptr);
    if (useLibdecor)
    {
        static libdecor_interface s_libdecorInterface = {
            onLibdecorError,
            nullptr, nullptr, nullptr, nullptr,
            nullptr, nullptr, nullptr, nullptr, nullptr
        };
        static libdecor_frame_interface s_libdecorFrameInterface = {
            onLibdecorConfigure,
            onLibdecorClose,
            onLibdecorCommit,
            nullptr,
            nullptr, nullptr, nullptr, nullptr, nullptr,
            nullptr, nullptr, nullptr, nullptr, nullptr
        };

        m_pLibdecorContext = libdecor_new(m_pWlDisplay, &s_libdecorInterface);
        if (m_pLibdecorContext)
        {
            m_pLibdecorFrame = libdecor_decorate(
                m_pLibdecorContext, m_pWlSurface, &s_libdecorFrameInterface, this);
            if (m_pLibdecorFrame)
            {
                m_bUsingLibdecor = true;
                m_bFullScreen = bFullscreen;
                libdecor_frame_set_app_id(m_pLibdecorFrame, "infinidream");
                libdecor_frame_set_title(m_pLibdecorFrame, "infinidream");
                libdecor_frame_set_capabilities(
                    m_pLibdecorFrame,
                    static_cast<libdecor_capabilities>(
                        LIBDECOR_ACTION_MOVE |
                        LIBDECOR_ACTION_RESIZE |
                        LIBDECOR_ACTION_FULLSCREEN |
                        LIBDECOR_ACTION_CLOSE));
                if (bFullscreen)
                    libdecor_frame_set_fullscreen(m_pLibdecorFrame, nullptr);
                libdecor_frame_map(m_pLibdecorFrame);
                wl_display_roundtrip(m_pWlDisplay);

                g_Log->Info(
                    "CDisplayVulkan: Wayland initialized via libdecor %ux%u, buffer %ux%u (fullscreen=%d)",
                    m_logicalWidth, m_logicalHeight, m_Width, m_Height,
                    static_cast<int>(bFullscreen));
                return true;
            }

            g_Log->Warning(
                "CDisplayVulkan: libdecor decoration setup failed; continuing undecorated. "
                "Arch bundles libdecor backends in the libdecor package; Ubuntu typically "
                "needs libdecor-0-plugin-1-gtk installed.");
            libdecor_unref(m_pLibdecorContext);
            m_pLibdecorContext = nullptr;
        }
        else
        {
            g_Log->Warning(
                "CDisplayVulkan: libdecor unavailable at runtime; continuing undecorated");
        }
    }
#endif

    static const xdg_surface_listener s_xdgSurfaceListener = {
        onXdgSurfaceConfigure,
    };
    m_pXdgSurface = xdg_wm_base_get_xdg_surface(m_pXdgWmBase, m_pWlSurface);
    xdg_surface_add_listener(m_pXdgSurface, &s_xdgSurfaceListener, this);

    static const xdg_toplevel_listener s_xdgToplevelListener = {
        onXdgToplevelConfigure,
        onXdgToplevelClose,
    };
    m_pXdgToplevel = xdg_surface_get_toplevel(m_pXdgSurface);
    xdg_toplevel_add_listener(m_pXdgToplevel, &s_xdgToplevelListener, this);

    xdg_toplevel_set_title(m_pXdgToplevel, "infinidream");
    xdg_toplevel_set_app_id(m_pXdgToplevel, "infinidream");

    // Sync m_bFullScreen before the roundtrip so the configure filter works correctly
    m_bFullScreen = bFullscreen;

    // Request server-side decorations (borders + title bar) when available
    if (m_pDecorationManager)
    {
        g_Log->Info("CDisplayVulkan: xdg-decoration manager found — requesting server-side decorations");
        m_pToplevelDecoration = zxdg_decoration_manager_v1_get_toplevel_decoration(
            m_pDecorationManager, m_pXdgToplevel);
        zxdg_toplevel_decoration_v1_set_mode(m_pToplevelDecoration,
            ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
    }
    else
    {
        g_Log->Warning("CDisplayVulkan: xdg-decoration not supported by compositor — windowed mode will lack borders");
    }

    if (bFullscreen)
        xdg_toplevel_set_fullscreen(m_pXdgToplevel, nullptr);

    wl_surface_commit(m_pWlSurface);
    wl_display_roundtrip(m_pWlDisplay);  // receive initial xdg_surface::configure

    // If the compositor sent 0,0 it wants us to choose: the requested size stays.
    g_Log->Info("CDisplayVulkan: Wayland initialized %ux%u, buffer %ux%u (fullscreen=%d)",
                m_logicalWidth, m_logicalHeight, m_Width, m_Height, (int)bFullscreen);
    return true;
}

// ---------------------------------------------------------------------------
// Seat / keyboard callbacks
// ---------------------------------------------------------------------------

void CDisplayVulkan::onSeatName(void*, wl_seat*, const char*) {}

void CDisplayVulkan::onSeatCapabilities(void* data, wl_seat*, uint32_t caps)
{
    auto* self = static_cast<CDisplayVulkan*>(data);
    if ((caps & WL_SEAT_CAPABILITY_POINTER) && !self->m_pWlPointer)
    {
        self->m_pWlPointer = wl_seat_get_pointer(self->m_pWlSeat);
        static const wl_pointer_listener s_pointerListener = {
            onPointerEnter,
            onPointerLeave,
            onPointerMotion,
            onPointerButton,
            onPointerAxis,
        };
        wl_pointer_add_listener(self->m_pWlPointer, &s_pointerListener, self);
    }
    if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !self->m_pWlKeyboard)
    {
        self->m_pWlKeyboard = wl_seat_get_keyboard(self->m_pWlSeat);
        static const wl_keyboard_listener s_kbListener = {
            onKeyboardKeymap,
            onKeyboardEnter,
            onKeyboardLeave,
            onKeyboardKey,
            onKeyboardModifiers,
            onKeyboardRepeatInfo,
        };
        wl_keyboard_add_listener(self->m_pWlKeyboard, &s_kbListener, self);

        if (!self->m_pXkbContext)
            self->m_pXkbContext = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    }
}

void CDisplayVulkan::onKeyboardKeymap(void* data, wl_keyboard*,
                                       uint32_t format, int32_t fd, uint32_t size)
{
    auto* self = static_cast<CDisplayVulkan*>(data);
    if (!self->m_pXkbContext || format != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1)
    {
        close(fd);
        return;
    }

    void* map = mmap(nullptr, size, PROT_READ, MAP_SHARED, fd, 0);
    if (map == MAP_FAILED) { close(fd); return; }

    xkb_keymap* keymap = xkb_keymap_new_from_string(
        self->m_pXkbContext,
        static_cast<const char*>(map),
        XKB_KEYMAP_FORMAT_TEXT_V1,
        XKB_KEYMAP_COMPILE_NO_FLAGS);
    munmap(map, size);
    close(fd);

    if (!keymap) return;

    xkb_state* state = xkb_state_new(keymap);
    if (!state) { xkb_keymap_unref(keymap); return; }

    if (self->m_pXkbState)  { xkb_state_unref(self->m_pXkbState);   self->m_pXkbState  = nullptr; }
    if (self->m_pXkbKeymap) { xkb_keymap_unref(self->m_pXkbKeymap); self->m_pXkbKeymap = nullptr; }
    self->m_pXkbKeymap = keymap;
    self->m_pXkbState  = state;
}

void CDisplayVulkan::onKeyboardEnter(void*, wl_keyboard*, uint32_t,
                                      wl_surface*, wl_array*) {}

void CDisplayVulkan::onKeyboardLeave(void* data, wl_keyboard*, uint32_t,
                                      wl_surface*)
{
    // No more key events come until the next enter, the release included.
    static_cast<CDisplayVulkan*>(data)->m_repeatKey = 0;
}

void CDisplayVulkan::onKeyboardKey(void* data, wl_keyboard*, uint32_t serial,
                                    uint32_t /*time*/, uint32_t key, uint32_t state)
{
    auto* self = static_cast<CDisplayVulkan*>(data);
    self->m_lastKeySerial = serial;
    if (!self->m_pXkbState) return;

    // Wayland evdev keycodes are offset by 8 from xkb keycodes.
    const xkb_keycode_t keycode = key + 8;
    const bool pressed = (state == WL_KEYBOARD_KEY_STATE_PRESSED);
    if (pressed && self->m_repeatRate > 0 && self->m_pXkbKeymap &&
        xkb_keymap_key_repeats(self->m_pXkbKeymap, keycode))
    {
        self->m_repeatKey  = keycode;
        self->m_nextRepeat = std::chrono::steady_clock::now() +
                             std::chrono::milliseconds(self->m_repeatDelay);
    }
    else if (!pressed && keycode == self->m_repeatKey)
    {
        self->m_repeatKey = 0;
    }
    self->handleWaylandKey(keycode, pressed);
}

// Sends the held key again, at the compositor's rate after its delay, as an X server does
// (code review L2). Called once per checkEvents, so a slow frame sends one repeat, not a burst.
void CDisplayVulkan::repeatHeldKey()
{
    if (m_repeatKey == 0 || m_repeatRate <= 0 || !m_pXkbState)
        return;
    const auto now = std::chrono::steady_clock::now();
    if (now < m_nextRepeat)
        return;
    const auto interval = std::chrono::microseconds(1000000 / m_repeatRate);
    m_nextRepeat += interval;
    if (m_nextRepeat < now)
        m_nextRepeat = now + interval;
    handleWaylandKey(m_repeatKey, true);
}

void CDisplayVulkan::handleWaylandKey(uint32_t keycode, bool pressed)
{
    // The overlays get the keysym with Shift, Caps Lock and the layout applied, for typing.
    const xkb_keysym_t  keysym  = xkb_state_key_get_one_sym(m_pXkbState, keycode);
    // The bindings go by the key's base keysym (level 0 of the first layout), as on X11,
    // where they use syms[0]: with Caps Lock or Shift on, the typed keysym of F is
    // XKB_KEY_F, which matched no binding (code review L1).
    xkb_keysym_t bindingSym = XKB_KEY_NoSymbol;
    {
        const xkb_keysym_t* syms = nullptr;
        if (m_pXkbKeymap &&
            xkb_keymap_key_get_syms_by_level(m_pXkbKeymap, keycode, 0, 0, &syms) > 0)
            bindingSym = syms[0];
        if (bindingSym == XKB_KEY_NoSymbol)
            bindingSym = keysym;
    }

    auto spEvent         = std::make_shared<CKeyEvent>();
    spEvent->m_bPressed  = pressed;
    spEvent->m_bCtrl     = xkb_state_mod_name_is_active(m_pXkbState,
                                                        XKB_MOD_NAME_CTRL,
                                                        XKB_STATE_MODS_EFFECTIVE) > 0;

    switch (bindingSym)
    {
    case XKB_KEY_F1:     spEvent->m_Code = CKeyEvent::KEY_F1;    break;
    case XKB_KEY_F2:     spEvent->m_Code = CKeyEvent::KEY_F2;    break;
    case XKB_KEY_F3:     spEvent->m_Code = CKeyEvent::KEY_F3;    break;
    case XKB_KEY_F4:     spEvent->m_Code = CKeyEvent::KEY_F4;    break;
    case XKB_KEY_F8:     spEvent->m_Code = CKeyEvent::KEY_F8;    break;
    case XKB_KEY_0:      spEvent->m_Code = CKeyEvent::KEY_0;     break;
    case XKB_KEY_1:      spEvent->m_Code = CKeyEvent::KEY_1;     break;
    case XKB_KEY_2:      spEvent->m_Code = CKeyEvent::KEY_2;     break;
    case XKB_KEY_3:      spEvent->m_Code = CKeyEvent::KEY_3;     break;
    case XKB_KEY_4:      spEvent->m_Code = CKeyEvent::KEY_4;     break;
    case XKB_KEY_5:      spEvent->m_Code = CKeyEvent::KEY_5;     break;
    case XKB_KEY_6:      spEvent->m_Code = CKeyEvent::KEY_6;     break;
    case XKB_KEY_7:      spEvent->m_Code = CKeyEvent::KEY_7;     break;
    case XKB_KEY_8:      spEvent->m_Code = CKeyEvent::KEY_8;     break;
    case XKB_KEY_9:      spEvent->m_Code = CKeyEvent::KEY_9;     break;
    case XKB_KEY_f:      spEvent->m_Code = CKeyEvent::KEY_F;     break;
    case XKB_KEY_s:      spEvent->m_Code = CKeyEvent::KEY_S;     break;
    case XKB_KEY_a:      spEvent->m_Code = CKeyEvent::KEY_A;     break;
    case XKB_KEY_d:      spEvent->m_Code = CKeyEvent::KEY_D;     break;
    case XKB_KEY_r:      spEvent->m_Code = CKeyEvent::KEY_R;     break;
    case XKB_KEY_h:      spEvent->m_Code = CKeyEvent::KEY_H;     break;
    case XKB_KEY_j:      spEvent->m_Code = CKeyEvent::KEY_J;     break;
    case XKB_KEY_k:      spEvent->m_Code = CKeyEvent::KEY_K;     break;
    case XKB_KEY_l:      spEvent->m_Code = CKeyEvent::KEY_L;     break;
    case XKB_KEY_c:      spEvent->m_Code = CKeyEvent::KEY_C;     break;
    case XKB_KEY_v:      spEvent->m_Code = CKeyEvent::KEY_V;     break;
    case XKB_KEY_w:      spEvent->m_Code = CKeyEvent::KEY_W;     break;
    case XKB_KEY_n:      spEvent->m_Code = CKeyEvent::KEY_N;     break;
    case XKB_KEY_b:      spEvent->m_Code = CKeyEvent::KEY_B;     break;
    case XKB_KEY_q:      spEvent->m_Code = CKeyEvent::KEY_Q;     break;
    case XKB_KEY_comma:  spEvent->m_Code = CKeyEvent::KEY_Comma; break;
    case XKB_KEY_space:  spEvent->m_Code = CKeyEvent::KEY_SPACE; break;
    case XKB_KEY_Left:   spEvent->m_Code = CKeyEvent::KEY_LEFT;  break;
    case XKB_KEY_Right:  spEvent->m_Code = CKeyEvent::KEY_RIGHT; break;
    case XKB_KEY_Up:     spEvent->m_Code = CKeyEvent::KEY_UP;    break;
    case XKB_KEY_Down:   spEvent->m_Code = CKeyEvent::KEY_DOWN;  break;
    case XKB_KEY_Escape: spEvent->m_Code = CKeyEvent::KEY_Esc;   break;
    default:             spEvent->m_Code = CKeyEvent::KEY_NONE;  break;
    }

    // Feed into ImGui overlays while they're visible; consume the event if accepted.
    // xkb_state_key_get_utf8 gives the typed text for the active layout.
    const bool shift = xkb_state_mod_name_is_active(m_pXkbState, XKB_MOD_NAME_SHIFT,
                                                    XKB_STATE_MODS_EFFECTIVE) > 0;
    char utf8[8] = {};
    if (spEvent->m_bPressed)
        xkb_state_key_get_utf8(m_pXkbState, keycode, utf8, sizeof utf8);
    if (FirstTimeSetupVulkan_FeedKey(keysym, spEvent->m_bPressed, spEvent->m_bCtrl, shift, utf8))
        return;
    if (SettingsDialogVulkan_FeedKey(keysym, spEvent->m_bPressed, spEvent->m_bCtrl, shift, utf8))
        return;

    m_EventQueue.push(std::static_pointer_cast<CEvent>(spEvent));
}

void CDisplayVulkan::onKeyboardModifiers(void* data, wl_keyboard*, uint32_t,
                                          uint32_t mods_depressed,
                                          uint32_t mods_latched,
                                          uint32_t mods_locked,
                                          uint32_t group)
{
    auto* self = static_cast<CDisplayVulkan*>(data);
    if (self->m_pXkbState)
        xkb_state_update_mask(self->m_pXkbState,
                              mods_depressed, mods_latched, mods_locked,
                              0, 0, group);
}

// Rate in keys a second (0 turns repeat off) and delay in ms, sent once the keyboard is
// bound and again when the user changes them.
void CDisplayVulkan::onKeyboardRepeatInfo(void* data, wl_keyboard*, int32_t rate, int32_t delay)
{
    auto* self = static_cast<CDisplayVulkan*>(data);
    self->m_repeatRate  = std::max(0, rate);
    self->m_repeatDelay = std::max(0, delay);
    if (self->m_repeatRate == 0)
        self->m_repeatKey = 0;
}

void CDisplayVulkan::onPointerEnter(void* data, wl_pointer*, uint32_t serial,
                                    wl_surface* surface, wl_fixed_t surface_x, wl_fixed_t surface_y)
{
    auto* self = static_cast<CDisplayVulkan*>(data);
    // wl_pointer.set_cursor takes the enter event's serial. Mutter ignores it with a later
    // one, such as a click's, so a click used to keep the cursor from ever hiding.
    self->m_lastPointerSerial = serial;
    // The wl_pointer also reports libdecor's decoration surfaces (title bar,
    // borders); libdecor handles those itself. Treating their coordinates and
    // clicks as ours put phantom presses into ImGui.
    self->m_bPointerInsideContent = (surface == self->m_pWlSurface);
    if (!self->m_bPointerInsideContent)
        return;
    self->m_lastPointerX = wl_fixed_to_int(surface_x);
    self->m_lastPointerY = wl_fixed_to_int(surface_y);
#ifdef HAVE_LIBDECOR
    self->m_hoverResizeEdge =
        self->getWaylandResizeEdge(self->m_lastPointerX, self->m_lastPointerY);
#endif
    self->updateWaylandCursor();

    // m_lastPointerX/Y stay logical, for the resize edges; the rest work in buffer pixels.
    const int32_t px = self->toBufferPx(surface_x);
    const int32_t py = self->toBufferPx(surface_y);
    FirstTimeSetupVulkan_FeedMousePos(px, py);
    SettingsDialogVulkan_FeedMousePos(px, py);

    auto& mouseCallback = PlatformUtils_GetMouseCallback();
    if (mouseCallback)
        mouseCallback(px, py);
}

void CDisplayVulkan::onPointerLeave(void* data, wl_pointer*, uint32_t, wl_surface* surface)
{
    auto* self = static_cast<CDisplayVulkan*>(data);
    if (surface != self->m_pWlSurface)
        return;
    self->m_bPointerInsideContent = false;
#ifdef HAVE_LIBDECOR
    self->m_hoverResizeEdge = LIBDECOR_RESIZE_EDGE_NONE;
#endif
    // A press that starts a compositor grab (window move or resize) never gets
    // its release; without this ImGui keeps the button held and swallows the
    // next click.
    for (uint32_t button : {kWaylandButtonLeft, kWaylandButtonLeft + 1, kWaylandButtonLeft + 2})
    {
        FirstTimeSetupVulkan_FeedMouseButton(button, false);
        SettingsDialogVulkan_FeedMouseButton(button, false);
    }
}

void CDisplayVulkan::onPointerMotion(void* data, wl_pointer*, uint32_t,
                                     wl_fixed_t surface_x, wl_fixed_t surface_y)
{
    auto* self = static_cast<CDisplayVulkan*>(data);
    if (!self->m_bPointerInsideContent)
        return;
    self->m_lastPointerX = wl_fixed_to_int(surface_x);
    self->m_lastPointerY = wl_fixed_to_int(surface_y);
#ifdef HAVE_LIBDECOR
    self->m_hoverResizeEdge =
        self->getWaylandResizeEdge(self->m_lastPointerX, self->m_lastPointerY);
#endif
    self->updateWaylandCursor();

    // m_lastPointerX/Y stay logical, for the resize edges; the rest work in buffer pixels.
    const int32_t px = self->toBufferPx(surface_x);
    const int32_t py = self->toBufferPx(surface_y);
    FirstTimeSetupVulkan_FeedMousePos(px, py);
    SettingsDialogVulkan_FeedMousePos(px, py);

    auto& mouseCallback = PlatformUtils_GetMouseCallback();
    if (mouseCallback)
        mouseCallback(px, py);
}

void CDisplayVulkan::onPointerButton(void* data, wl_pointer*, uint32_t serial,
                                     uint32_t, uint32_t button, uint32_t state)
{
    auto* self = static_cast<CDisplayVulkan*>(data);
    if (!self->m_bPointerInsideContent)
        return;
#ifdef HAVE_LIBDECOR
    if (button == kWaylandButtonLeft &&
        state == WL_POINTER_BUTTON_STATE_PRESSED &&
        self->m_bUsingLibdecor &&
        self->m_pLibdecorFrame &&
        self->m_pWlSeat &&
        self->m_hoverResizeEdge != LIBDECOR_RESIZE_EDGE_NONE &&
        !self->m_bFullScreen)
    {
        libdecor_frame_resize(self->m_pLibdecorFrame, self->m_pWlSeat,
                              serial, self->m_hoverResizeEdge);
    }
#endif

    FirstTimeSetupVulkan_FeedMouseButton(button, state == WL_POINTER_BUTTON_STATE_PRESSED);
    SettingsDialogVulkan_FeedMouseButton(button, state == WL_POINTER_BUTTON_STATE_PRESSED);
}

void CDisplayVulkan::onPointerAxis(void*, wl_pointer*, uint32_t, uint32_t, wl_fixed_t) {}

#ifdef HAVE_LIBDECOR
libdecor_resize_edge CDisplayVulkan::getWaylandResizeEdge(int32_t x, int32_t y) const
{
    if (!m_bUsingLibdecor || m_bFullScreen)
        return LIBDECOR_RESIZE_EDGE_NONE;

    constexpr int32_t kResizeMarginPx = 12;
    // Logical units, like the pointer coordinates it's given.
    const int32_t width = static_cast<int32_t>(m_logicalWidth);
    const int32_t height = static_cast<int32_t>(m_logicalHeight);

    if (x < 0 || y < 0 || x >= width || y >= height)
        return LIBDECOR_RESIZE_EDGE_NONE;

    const bool left = x < kResizeMarginPx;
    const bool right = x >= width - kResizeMarginPx;
    const bool top = y < kResizeMarginPx;
    const bool bottom = y >= height - kResizeMarginPx;

    if (top && left) return LIBDECOR_RESIZE_EDGE_TOP_LEFT;
    if (top && right) return LIBDECOR_RESIZE_EDGE_TOP_RIGHT;
    if (bottom && left) return LIBDECOR_RESIZE_EDGE_BOTTOM_LEFT;
    if (bottom && right) return LIBDECOR_RESIZE_EDGE_BOTTOM_RIGHT;
    if (top) return LIBDECOR_RESIZE_EDGE_TOP;
    if (bottom) return LIBDECOR_RESIZE_EDGE_BOTTOM;
    if (left) return LIBDECOR_RESIZE_EDGE_LEFT;
    if (right) return LIBDECOR_RESIZE_EDGE_RIGHT;
    return LIBDECOR_RESIZE_EDGE_NONE;
}

wl_cursor* CDisplayVulkan::getWaylandCursorForEdge(libdecor_resize_edge edge) const
{
    switch (edge)
    {
    case LIBDECOR_RESIZE_EDGE_TOP: return m_pResizeTopCursor;
    case LIBDECOR_RESIZE_EDGE_BOTTOM: return m_pResizeBottomCursor;
    case LIBDECOR_RESIZE_EDGE_LEFT: return m_pResizeLeftCursor;
    case LIBDECOR_RESIZE_EDGE_RIGHT: return m_pResizeRightCursor;
    case LIBDECOR_RESIZE_EDGE_TOP_LEFT: return m_pResizeTopLeftCursor;
    case LIBDECOR_RESIZE_EDGE_TOP_RIGHT: return m_pResizeTopRightCursor;
    case LIBDECOR_RESIZE_EDGE_BOTTOM_LEFT: return m_pResizeBottomLeftCursor;
    case LIBDECOR_RESIZE_EDGE_BOTTOM_RIGHT: return m_pResizeBottomRightCursor;
    default: return m_pArrowCursor;
    }
}
#endif

void CDisplayVulkan::updateWaylandCursor()
{
    if (!m_pWlPointer || !m_pCursorSurface || m_lastPointerSerial == 0 ||
        !m_bPointerInsideContent)
        return;

    const bool hidden = PlatformUtils_GetCursorHidden();
    if (hidden)
    {
        wl_pointer_set_cursor(m_pWlPointer, m_lastPointerSerial, nullptr, 0, 0);
        m_bWaylandCursorHiddenApplied = true;
        return;
    }

#ifdef HAVE_LIBDECOR
    wl_cursor* cursor = getWaylandCursorForEdge(m_hoverResizeEdge);
#else
    wl_cursor* cursor = m_pArrowCursor;
#endif
    if (!cursor || cursor->image_count == 0)
        cursor = m_pArrowCursor;
    if (!cursor || cursor->image_count == 0)
        return;

    wl_cursor_image* image = cursor->images[0];
    if (!image)
        return;

    wl_buffer* buffer = wl_cursor_image_get_buffer(image);
    if (!buffer)
        return;

    wl_pointer_set_cursor(m_pWlPointer, m_lastPointerSerial, m_pCursorSurface,
                          static_cast<int32_t>(image->hotspot_x),
                          static_cast<int32_t>(image->hotspot_y));
    wl_surface_attach(m_pCursorSurface, buffer, 0, 0);
    wl_surface_damage_buffer(m_pCursorSurface, 0, 0,
                             static_cast<int32_t>(image->width),
                             static_cast<int32_t>(image->height));
    wl_surface_commit(m_pCursorSurface);
    m_bWaylandCursorHiddenApplied = false;
}

// ---------------------------------------------------------------------------
// destroyWayland
// ---------------------------------------------------------------------------
void CDisplayVulkan::destroyWayland()
{
    if (m_pXkbState)          { xkb_state_unref(m_pXkbState);                              m_pXkbState          = nullptr; }
    if (m_pXkbKeymap)         { xkb_keymap_unref(m_pXkbKeymap);                            m_pXkbKeymap         = nullptr; }
    if (m_pXkbContext)        { xkb_context_unref(m_pXkbContext);                          m_pXkbContext        = nullptr; }
    if (m_pCursorTheme)       { wl_cursor_theme_destroy(m_pCursorTheme);                   m_pCursorTheme       = nullptr; }
    m_pArrowCursor = nullptr;
    if (m_pCursorSurface)     { wl_surface_destroy(m_pCursorSurface);                      m_pCursorSurface     = nullptr; }
    if (m_pWlPointer)         { wl_pointer_destroy(m_pWlPointer);                          m_pWlPointer         = nullptr; }
    if (m_pWlKeyboard)        { wl_keyboard_destroy(m_pWlKeyboard);                        m_pWlKeyboard        = nullptr; }
    PlatformUtils_SetClipboardReader(nullptr);
    PlatformUtils_SetClipboardWriter(nullptr);
    if (m_pDataSource)        { wl_data_source_destroy(m_pDataSource);                     m_pDataSource        = nullptr; }
    destroyOffer(m_pSelectionOffer);
    m_pSelectionOffer = nullptr;
    if (m_pDataDevice)        { wl_data_device_destroy(m_pDataDevice);                     m_pDataDevice        = nullptr; }
    if (m_pDataDeviceManager) { wl_data_device_manager_destroy(m_pDataDeviceManager);      m_pDataDeviceManager = nullptr; }
    if (m_pWlSeat)            { wl_seat_destroy(m_pWlSeat);                                m_pWlSeat            = nullptr; }
    if (m_pToplevelDecoration){ zxdg_toplevel_decoration_v1_destroy(m_pToplevelDecoration);m_pToplevelDecoration= nullptr; }
    if (m_pDecorationManager) { zxdg_decoration_manager_v1_destroy(m_pDecorationManager);  m_pDecorationManager = nullptr; }
#ifdef HAVE_LIBDECOR
    if (m_pLibdecorFrame)     { libdecor_frame_unref(m_pLibdecorFrame);                    m_pLibdecorFrame     = nullptr; }
    if (m_pLibdecorContext)   { libdecor_unref(m_pLibdecorContext);                        m_pLibdecorContext   = nullptr; }
#endif
#ifdef HAVE_WLR_LAYER_SHELL
    if (m_pLayerSurface)      { zwlr_layer_surface_v1_destroy(m_pLayerSurface);            m_pLayerSurface      = nullptr; }
    if (m_pLayerShell)        { zwlr_layer_shell_v1_destroy(m_pLayerShell);                m_pLayerShell        = nullptr; }
#endif
    if (!m_bUsingLibdecor && m_pXdgToplevel)
    {
        xdg_toplevel_destroy(m_pXdgToplevel);
    }
    m_pXdgToplevel = nullptr;
    if (!m_bUsingLibdecor && m_pXdgSurface)
    {
        xdg_surface_destroy(m_pXdgSurface);
    }
    m_pXdgSurface = nullptr;
#ifdef HAVE_WP_FRACTIONAL_SCALE
    if (m_pViewport)               { wp_viewport_destroy(m_pViewport);                                     m_pViewport               = nullptr; }
    if (m_pFractionalScale)        { wp_fractional_scale_v1_destroy(m_pFractionalScale);                   m_pFractionalScale        = nullptr; }
    if (m_pViewporter)             { wp_viewporter_destroy(m_pViewporter);                                 m_pViewporter             = nullptr; }
    if (m_pFractionalScaleManager) { wp_fractional_scale_manager_v1_destroy(m_pFractionalScaleManager);    m_pFractionalScaleManager = nullptr; }
#endif
    if (m_pWlSurface)         { wl_surface_destroy(m_pWlSurface);                          m_pWlSurface         = nullptr; }
    m_wlEnteredOutputs.clear();
    for (auto& out : m_wlOutputs)
        wl_output_destroy(out->output);
    m_wlOutputs.clear();
    if (m_pXdgWmBase)         { xdg_wm_base_destroy(m_pXdgWmBase);                         m_pXdgWmBase         = nullptr; }
    if (m_pWlShm)             { wl_shm_destroy(m_pWlShm);                                  m_pWlShm             = nullptr; }
    if (m_pWlCompositor)      { wl_compositor_destroy(m_pWlCompositor);                    m_pWlCompositor      = nullptr; }
    if (m_pWlDisplay)         { wl_display_disconnect(m_pWlDisplay);                       m_pWlDisplay         = nullptr; }
#ifdef HAVE_LIBDECOR
    m_bUsingLibdecor = false;
#endif
}

#endif // HAVE_WAYLAND

// ===========================================================================
// Constructor / Destructor
// ===========================================================================

CDisplayVulkan::CDisplayVulkan() : CDisplayOutput() {}

CDisplayVulkan::~CDisplayVulkan()
{
    // Vulkan objects must be destroyed before the underlying window/surface
    if (m_surface  != VK_NULL_HANDLE) vkDestroySurfaceKHR(m_instance, m_surface, nullptr);
    if (m_instance != VK_NULL_HANDLE) vkDestroyInstance(m_instance, nullptr);

#ifdef HAVE_WAYLAND
    if (m_bWayland)
    {
        destroyWayland();
        return;
    }
#endif

    PlatformUtils_SetClipboardReader(nullptr);
    PlatformUtils_SetClipboardWriter(nullptr);
    if (!m_bScreensaver && m_Window && m_pDisplay)
    {
        XUnmapWindow(m_pDisplay, m_Window);
        XDestroyWindow(m_pDisplay, m_Window);
    }
    if (m_pDisplay)
        XCloseDisplay(m_pDisplay);
}

// ===========================================================================
// X11 clipboard (ICCCM CLIPBOARD selection) — cut, copy and paste in the wizard and
// Settings with no helper programs (xclip, xsel). Text only, and no INCR transfers:
// those are for selections of hundreds of KB, far past anything typed here.
// ===========================================================================

void CDisplayVulkan::initX11Clipboard()
{
    m_atomClipboard  = XInternAtom(m_pDisplay, "CLIPBOARD",   False);
    m_atomUtf8String = XInternAtom(m_pDisplay, "UTF8_STRING", False);
    m_atomTargets    = XInternAtom(m_pDisplay, "TARGETS",     False);
    m_atomText       = XInternAtom(m_pDisplay, "TEXT",        False);
    m_atomPasteProp  = XInternAtom(m_pDisplay, "INFINIDREAM_PASTE", False);
    PlatformUtils_SetClipboardReader([this]() { return readX11Clipboard(); });
    PlatformUtils_SetClipboardWriter([this](const std::string& text) { writeX11Clipboard(text); });
}

void CDisplayVulkan::writeX11Clipboard(const std::string& text)
{
    if (!m_pDisplay || !m_Window)
        return;
    m_x11ClipboardText = text;
    XSetSelectionOwner(m_pDisplay, m_atomClipboard, m_Window, m_lastX11KeyTime);
    if (XGetSelectionOwner(m_pDisplay, m_atomClipboard) != m_Window)
    {
        g_Log->Warning("CDisplayVulkan: couldn't take the X11 clipboard");
        m_x11ClipboardText.clear();
    }
    XFlush(m_pDisplay);
}

// Another app pastes: put the text on the property it named, then tell it.
void CDisplayVulkan::answerX11SelectionRequest(const XSelectionRequestEvent& request)
{
    XSelectionEvent reply{};
    reply.type      = SelectionNotify;
    reply.display   = request.display;
    reply.requestor = request.requestor;
    reply.selection = request.selection;
    reply.target    = request.target;
    reply.time      = request.time;
    // A property of None is from a client older than ICCCM 2: use the target's name.
    const Atom property = request.property != None ? request.property : request.target;
    reply.property  = None;  // refused, unless set below

    if (request.selection == m_atomClipboard && !m_x11ClipboardText.empty())
    {
        if (request.target == m_atomTargets)
        {
            const Atom targets[] = {m_atomTargets, m_atomUtf8String, XA_STRING, m_atomText};
            XChangeProperty(m_pDisplay, request.requestor, property, XA_ATOM, 32,
                            PropModeReplace, reinterpret_cast<const unsigned char*>(targets),
                            static_cast<int>(sizeof targets / sizeof targets[0]));
            reply.property = property;
        }
        else if (request.target == m_atomUtf8String || request.target == m_atomText ||
                 request.target == XA_STRING)
        {
            // STRING is Latin-1; the UTF-8 bytes are the same for the ASCII typed here.
            const Atom type = request.target == XA_STRING ? XA_STRING : m_atomUtf8String;
            XChangeProperty(m_pDisplay, request.requestor, property, type, 8, PropModeReplace,
                            reinterpret_cast<const unsigned char*>(m_x11ClipboardText.data()),
                            static_cast<int>(m_x11ClipboardText.size()));
            reply.property = property;
        }
    }
    XSendEvent(m_pDisplay, request.requestor, False, NoEventMask,
               reinterpret_cast<XEvent*>(&reply));
    XFlush(m_pDisplay);
}

// Paste: ask the owner to convert the selection to UTF-8 text onto a property of our
// window, and wait for its answer, up to 500 ms so a stuck owner can't hang the UI.
std::string CDisplayVulkan::readX11Clipboard()
{
    if (!m_pDisplay || !m_Window)
        return {};
    const Window owner = XGetSelectionOwner(m_pDisplay, m_atomClipboard);
    if (owner == None)
        return {};
    if (owner == m_Window)
        return m_x11ClipboardText;

    for (const Atom target : {m_atomUtf8String, XA_STRING})
    {
        XDeleteProperty(m_pDisplay, m_Window, m_atomPasteProp);
        XConvertSelection(m_pDisplay, m_atomClipboard, target, m_atomPasteProp, m_Window,
                          m_lastX11KeyTime);
        XFlush(m_pDisplay);

        XEvent ev{};
        bool answered = false;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
        while (!(answered = XCheckTypedWindowEvent(m_pDisplay, m_Window, SelectionNotify, &ev)))
        {
            const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
                deadline - std::chrono::steady_clock::now()).count();
            if (left <= 0)
                break;
            pollfd pfd{ConnectionNumber(m_pDisplay), POLLIN, 0};
            poll(&pfd, 1, static_cast<int>(std::min<long long>(left, 20)));
        }
        if (!answered)
            return {};
        if (ev.xselection.property == None)
            continue;  // the owner can't give this type: try the next

        Atom type = None;
        int format = 0;
        unsigned long count = 0, after = 0;
        unsigned char* data = nullptr;
        std::string text;
        if (XGetWindowProperty(m_pDisplay, m_Window, m_atomPasteProp, 0, 64 * 1024 / 4, True,
                               AnyPropertyType, &type, &format, &count, &after,
                               &data) == Success &&
            data && format == 8 && (type == m_atomUtf8String || type == XA_STRING))
        {
            text.assign(reinterpret_cast<const char*>(data), count);
        }
        if (data)
            XFree(data);
        return text;  // an INCR answer (a huge selection) gives ""
    }
    return {};
}

// ===========================================================================
// Refresh rate (issue #749)
// ===========================================================================

void CDisplayVulkan::setRefreshRateHz(double hz, const char* source)
{
    if (m_RefreshRateHz.exchange(hz) != hz)
        g_Log->Info("Display refresh rate %.3f Hz (%s)", hz, source);
}

// XRandR 1.3, declared here and loaded with dlopen so the build needs no
// libXrandr headers (randr.h, the protocol constants, comes with libx11-dev),
// and so the AppImage uses the host's libXrandr like the rest of libX*.
// These layouts match <X11/extensions/Xrandr.h>, which has been stable since 2007.
namespace
{
typedef XID RRCrtc_;
typedef XID RROutput_;
typedef XID RRMode_;

struct XRRModeInfo_
{
    RRMode_ id;
    unsigned int width, height;
    unsigned long dotClock;
    unsigned int hSyncStart, hSyncEnd, hTotal, hSkew;
    unsigned int vSyncStart, vSyncEnd, vTotal;
    char* name;
    unsigned int nameLength;
    unsigned long modeFlags;
};

struct XRRScreenResources_
{
    Time timestamp, configTimestamp;
    int ncrtc;
    RRCrtc_* crtcs;
    int noutput;
    RROutput_* outputs;
    int nmode;
    XRRModeInfo_* modes;
};

struct XRRCrtcInfo_
{
    Time timestamp;
    int x, y;
    unsigned int width, height;
    RRMode_ mode;
    unsigned short rotation;
    int noutput;
    RROutput_* outputs;
    unsigned short rotations;
    int npossible;
    RROutput_* possible;
};

struct XRandRApi
{
    Bool (*QueryExtension)(Display*, int*, int*) = nullptr;
    Status (*QueryVersion)(Display*, int*, int*) = nullptr;
    void (*SelectInput)(Display*, Window, int) = nullptr;
    XRRScreenResources_* (*GetScreenResourcesCurrent)(Display*, Window) = nullptr;
    void (*FreeScreenResources)(XRRScreenResources_*) = nullptr;
    XRRCrtcInfo_* (*GetCrtcInfo)(Display*, XRRScreenResources_*, RRCrtc_) = nullptr;
    void (*FreeCrtcInfo)(XRRCrtcInfo_*) = nullptr;
};

const XRandRApi* loadXRandR()
{
    static XRandRApi api;
    static bool tried = false;
    static bool ok = false;
    if (tried)
        return ok ? &api : nullptr;
    tried = true;
    void* lib = dlopen("libXrandr.so.2", RTLD_NOW | RTLD_LOCAL);
    if (!lib)
    {
        g_Log->Warning("CDisplayVulkan: libXrandr.so.2 not found, refresh rate unknown");
        return nullptr;
    }
    auto sym = [lib](auto& fn, const char* name) {
        fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(dlsym(lib, name));
        return fn != nullptr;
    };
    ok = sym(api.QueryExtension, "XRRQueryExtension") &&
         sym(api.QueryVersion, "XRRQueryVersion") &&
         sym(api.SelectInput, "XRRSelectInput") &&
         sym(api.GetScreenResourcesCurrent, "XRRGetScreenResourcesCurrent") &&
         sym(api.FreeScreenResources, "XRRFreeScreenResources") &&
         sym(api.GetCrtcInfo, "XRRGetCrtcInfo") &&
         sym(api.FreeCrtcInfo, "XRRFreeCrtcInfo");
    if (!ok)
        g_Log->Warning("CDisplayVulkan: libXrandr.so.2 lacks XRandR 1.3, refresh rate unknown");
    return ok ? &api : nullptr;
}

double modeRefreshHz(const XRRModeInfo_& m)
{
    double lines = m.vTotal;
    if (m.modeFlags & RR_DoubleScan)
        lines *= 2;
    if (m.modeFlags & RR_Interlace)
        lines /= 2;
    if (m.dotClock == 0 || m.hTotal == 0 || lines <= 0)
        return 0.0;
    return static_cast<double>(m.dotClock) / (static_cast<double>(m.hTotal) * lines);
}
} // namespace

void CDisplayVulkan::initXRandR()
{
    const XRandRApi* xrr = loadXRandR();
    int eventBase = 0, errorBase = 0, major = 0, minor = 0;
    if (!xrr || !xrr->QueryExtension(m_pDisplay, &eventBase, &errorBase) ||
        !xrr->QueryVersion(m_pDisplay, &major, &minor) ||
        major < 1 || (major == 1 && minor < 3))
    {
        g_Log->Warning("CDisplayVulkan: XRandR 1.3 unavailable (%d.%d), refresh rate unknown",
                       major, minor);
        return;
    }
    m_xrrEventBase = eventBase;
    // Mode changes and hotplug.
    xrr->SelectInput(m_pDisplay, RootWindow(m_pDisplay, DefaultScreen(m_pDisplay)),
                     RRScreenChangeNotifyMask | RRCrtcChangeNotifyMask);
    m_xRefreshDirty = true;
}

// The refresh rate of the CRTC (monitor) the window overlaps most; on a tie,
// the faster one.
void CDisplayVulkan::updateX11RefreshRate()
{
    m_xRefreshDirty = false;
    const XRandRApi* xrr = m_xrrEventBase >= 0 ? loadXRandR() : nullptr;
    if (!xrr || !m_pDisplay || !m_Window)
        return;

    const Window root = RootWindow(m_pDisplay, DefaultScreen(m_pDisplay));
    XWindowAttributes attr{};
    int wx = 0, wy = 0;
    Window child = 0;
    if (!XGetWindowAttributes(m_pDisplay, m_Window, &attr) ||
        !XTranslateCoordinates(m_pDisplay, m_Window, root, 0, 0, &wx, &wy, &child))
        return;

    XRRScreenResources_* res = xrr->GetScreenResourcesCurrent(m_pDisplay, root);
    if (!res)
        return;

    double bestHz = 0.0;
    long long bestArea = -1;
    std::string bestLabel = "no monitor";
    for (int c = 0; c < res->ncrtc; ++c)
    {
        XRRCrtcInfo_* crtc = xrr->GetCrtcInfo(m_pDisplay, res, res->crtcs[c]);
        if (!crtc)
            continue;
        if (crtc->mode != None)
        {
            const XRRModeInfo_* mode = nullptr;
            for (int m = 0; m < res->nmode; ++m)
                if (res->modes[m].id == crtc->mode)
                    mode = &res->modes[m];
            const double hz = mode ? modeRefreshHz(*mode) : 0.0;
            const long long ow = std::max(0, std::min(wx + attr.width, crtc->x + int(crtc->width)) -
                                                 std::max(wx, crtc->x));
            const long long oh = std::max(0, std::min(wy + attr.height, crtc->y + int(crtc->height)) -
                                                 std::max(wy, crtc->y));
            const long long area = ow * oh;
            if (hz > 0.0 && (area > bestArea || (area == bestArea && hz > bestHz)))
            {
                bestArea = area;
                bestHz = hz;
                char label[96];
                snprintf(label, sizeof(label), "%ux%u+%d+%d", crtc->width, crtc->height,
                         crtc->x, crtc->y);
                bestLabel = label;
            }
        }
        xrr->FreeCrtcInfo(crtc);
    }
    xrr->FreeScreenResources(res);
    setRefreshRateHz(bestHz, bestLabel.c_str());
}

// ===========================================================================
// createVulkanInstance — selects surface extension based on display server
// ===========================================================================

bool CDisplayVulkan::createVulkanInstance()
{
    VkApplicationInfo appInfo{};
    appInfo.sType              = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    appInfo.pApplicationName   = "infinidream";
    appInfo.applicationVersion = VK_MAKE_VERSION(1, 0, 0);
    appInfo.pEngineName        = "infinidream";
    appInfo.engineVersion      = VK_MAKE_VERSION(1, 0, 0);
    appInfo.apiVersion         = VK_API_VERSION_1_0;

#ifdef HAVE_WAYLAND
    const char* waylandExts[] = {
        VK_KHR_SURFACE_EXTENSION_NAME,
        VK_KHR_WAYLAND_SURFACE_EXTENSION_NAME,
    };
#endif
    const char* xlibExts[] = {
        VK_KHR_SURFACE_EXTENSION_NAME,
        VK_KHR_XLIB_SURFACE_EXTENSION_NAME,
    };

    VkInstanceCreateInfo ci{};
    ci.sType             = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ci.pApplicationInfo  = &appInfo;
    ci.enabledLayerCount = 0;
#ifdef HAVE_WAYLAND
    if (m_bWayland)
    {
        ci.enabledExtensionCount   = 2;
        ci.ppEnabledExtensionNames = waylandExts;
    }
    else
#endif
    {
        ci.enabledExtensionCount   = 2;
        ci.ppEnabledExtensionNames = xlibExts;
    }

    VkResult r = vkCreateInstance(&ci, nullptr, &m_instance);
    if (r != VK_SUCCESS) { g_Log->Error("vkCreateInstance failed: %d", (int)r); return false; }
    return true;
}

// ===========================================================================
// Initialize — create window + VkSurfaceKHR
// ===========================================================================

bool CDisplayVulkan::Initialize(const uint32_t _width, const uint32_t _height,
                                const bool _bFullscreen)
{
    m_Width  = _width;
    m_Height = _height;

    // Seed UI scale from desktop env vars early; display-specific init below
    // may override with a more precise value (wl_output scale or X11 DPI).
    PlatformUtils_InitUIScale();

    const char* xssId = getenv("XSCREENSAVER_WINDOW");
    const bool xssEmbed = xssId && *xssId;

#ifdef HAVE_WAYLAND
    const char* wlDisplayEnv = getenv("WAYLAND_DISPLAY");
    const char* wlSocketEnv = getenv("WAYLAND_SOCKET");
    // Use native Wayland unless this is an XScreensaver embed (inherently X11)
    if (!xssEmbed && ((wlDisplayEnv && *wlDisplayEnv) || (wlSocketEnv && *wlSocketEnv)))
    {
        m_bWayland = true;
        if (!initWayland(_width, _height, _bFullscreen)) return false;
        if (!createVulkanInstance()) return false;

        VkWaylandSurfaceCreateInfoKHR si{};
        si.sType   = VK_STRUCTURE_TYPE_WAYLAND_SURFACE_CREATE_INFO_KHR;
        si.display = m_pWlDisplay;
        si.surface = m_pWlSurface;
        VkResult r = vkCreateWaylandSurfaceKHR(m_instance, &si, nullptr, &m_surface);
        if (r != VK_SUCCESS)
        {
            g_Log->Error("vkCreateWaylandSurfaceKHR failed: %d", (int)r);
            return false;
        }
        return true;
    }
#endif

    if (WantsWaylandLayerShell())
    {
        g_Log->Error("CDisplayVulkan: layer-shell wallpaper mode requires native Wayland"
                     "%s", xssEmbed ? " (XScreensaver embed forces X11)" : "");
        return false;
    }

    // -------------------------------------------------------------------
    // X11 path — also covers XWayland sessions and XScreensaver embed
    // -------------------------------------------------------------------
    m_pDisplay = XOpenDisplay(nullptr);
    if (!m_pDisplay)
    {
        g_Log->Error("CDisplayVulkan: XOpenDisplay failed");
        return false;
    }

    int screen = DefaultScreen(m_pDisplay);
    m_WidthFS  = static_cast<uint32_t>(DisplayWidth (m_pDisplay, screen));
    m_HeightFS = static_cast<uint32_t>(DisplayHeight(m_pDisplay, screen));

    // UI scale: the desktop's Xft.dpi if set, else the physical display DPI
    // (DisplayWidthMM is the physical width in millimetres reported by the
    // X server / XRandR).
    const float xftDpi = readXftDpi(m_pDisplay);
    int physWidthMM = DisplayWidthMM(m_pDisplay, screen);
    if (xftDpi > 0.f)
    {
        PlatformUtils_SetUIScale(xftDpi / 96.0f);
    }
    else if (physWidthMM > 0)
    {
        float dpi = static_cast<float>(DisplayWidth(m_pDisplay, screen)) * 25.4f
                    / static_cast<float>(physWidthMM);
        PlatformUtils_SetUIScale(dpi / 96.0f);
    }
    g_Log->Info("CDisplayVulkan: X11 Xft.dpi=%.0f, uiScale %.3f",
                xftDpi, PlatformUtils_GetUIScale());

    // The requested size is in logical pixels, as on Wayland; X11 windows are
    // sized in device pixels. Also the size the WM restores on leaving fullscreen.
    if (!xssId || !*xssId)
    {
        m_Width  = static_cast<uint32_t>(std::lround(_width  * PlatformUtils_GetUIScale()));
        m_Height = static_cast<uint32_t>(std::lround(_height * PlatformUtils_GetUIScale()));
    }

    m_wmDeleteWindow  = XInternAtom(m_pDisplay, "WM_DELETE_WINDOW",         False);
    m_netWmState      = XInternAtom(m_pDisplay, "_NET_WM_STATE",            False);
    m_netWmFullscreen = XInternAtom(m_pDisplay, "_NET_WM_STATE_FULLSCREEN", False);
    initX11Clipboard();

    if (xssId && *xssId)
    {
        unsigned long id = 0;
        sscanf(xssId, " 0x%lx", &id);
        m_Window = static_cast<Window>(id);

        XWindowAttributes attr;
        XGetWindowAttributes(m_pDisplay, m_Window, &attr);
        m_Width  = static_cast<uint32_t>(attr.width);
        m_Height = static_cast<uint32_t>(attr.height);
        m_bScreensaver = true;
        g_Log->Info("CDisplayVulkan: XScreensaver mode, window 0x%lx (%ux%u)",
                    id, m_Width, m_Height);
    }
    else
    {
        // For EWMH fullscreen, create the window at the requested size and let
        // the WM resize it to the appropriate monitor.  Using m_WidthFS (the full
        // virtual desktop width) here would create a window that spans all monitors,
        // leaving it up to the WM to decide which ones to fill — typically resulting
        // in a surface that is still the full virtual-desktop size even though only
        // one monitor is shown, which squashes the startup logo.
        m_Window = XCreateSimpleWindow(
            m_pDisplay, RootWindow(m_pDisplay, screen),
            0, 0, m_Width, m_Height, 0,
            BlackPixel(m_pDisplay, screen),
            BlackPixel(m_pDisplay, screen));

        if (!m_Window)
        {
            g_Log->Error("CDisplayVulkan: XCreateSimpleWindow failed");
            return false;
        }

        XSelectInput(m_pDisplay, m_Window,
                     StructureNotifyMask | KeyPressMask | KeyReleaseMask |
                     ButtonPressMask | ButtonReleaseMask | PointerMotionMask);
        XSetWMProtocols(m_pDisplay, m_Window, &m_wmDeleteWindow, 1);
        setWindowDecorations(!_bFullscreen);

        if (_bFullscreen)
        {
            // Set _NET_WM_STATE_FULLSCREEN as a window *property* before mapping.
            // The _NET_WM_STATE client message form is for toggling an already-mapped
            // window; setting the property directly is the correct EWMH approach for
            // the initial window state.  Using a client message here (before MapRaised)
            // is ignored by most WMs, leaving the window large but not in the EWMH
            // fullscreen state — meaning _NET_WM_STATE_REMOVE has nothing to act on,
            // making the F keypress to toggle fullscreen appear to do nothing.
            XChangeProperty(m_pDisplay, m_Window,
                            m_netWmState, XA_ATOM, 32, PropModeReplace,
                            reinterpret_cast<unsigned char*>(&m_netWmFullscreen), 1);
        }

        XMapRaised(m_pDisplay, m_Window);
        XFlush(m_pDisplay);

        // Wait for MapNotify, but also capture any ConfigureNotify that the WM
        // may send *before* MapNotify when it applies the fullscreen property.
        // Discarding those events in the wait loop is the primary reason the
        // startup logo is squashed — we'd miss the WM's fullscreen resize.
        XEvent e;
        bool gotFullscreenSize = false;
        for (;;)
        {
            XNextEvent(m_pDisplay, &e);
            if (_bFullscreen &&
                e.type == ConfigureNotify &&
                e.xconfigure.window == m_Window)
            {
                const uint32_t newWidth  = static_cast<uint32_t>(e.xconfigure.width);
                const uint32_t newHeight = static_cast<uint32_t>(e.xconfigure.height);
                if (newWidth != m_Width || newHeight != m_Height)
                {
                    m_Width  = newWidth;
                    m_Height = newHeight;
                    gotFullscreenSize = true;
                }
            }
            if (e.type == MapNotify && e.xmap.window == m_Window)
                break;
        }

        if (_bFullscreen && !gotFullscreenSize)
        {
            // The WM applies the EWMH fullscreen state asynchronously: it must
            // receive our property + MapRaised, resize the window, then send
            // ConfigureNotify.  If no fullscreen ConfigureNotify arrived before
            // MapNotify, poll the X connection (up to 500 ms) so the Vulkan
            // surface and swapchain are created at the monitor's actual size.
            const int xfd = ConnectionNumber(m_pDisplay);
            const auto deadline =
                std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
            while (!gotFullscreenSize &&
                   std::chrono::steady_clock::now() < deadline)
            {
                XSync(m_pDisplay, False);
                while (XPending(m_pDisplay))
                {
                    XNextEvent(m_pDisplay, &e);
                    if (e.type == ConfigureNotify &&
                        e.xconfigure.window == m_Window)
                    {
                        const uint32_t newWidth  = static_cast<uint32_t>(e.xconfigure.width);
                        const uint32_t newHeight = static_cast<uint32_t>(e.xconfigure.height);
                        if (newWidth != m_Width || newHeight != m_Height)
                        {
                            m_Width  = newWidth;
                            m_Height = newHeight;
                            gotFullscreenSize = true;
                        }
                    }
                }
                if (!gotFullscreenSize)
                {
                    fd_set fds;
                    FD_ZERO(&fds);
                    FD_SET(xfd, &fds);
                    struct timeval tv{0, 10000};  // 10 ms
                    select(xfd + 1, &fds, nullptr, nullptr, &tv);
                }
            }
        }
    }

    applyDefaultCursor();

    initXRandR();
    updateX11RefreshRate();

    if (!createVulkanInstance()) return false;

    VkXlibSurfaceCreateInfoKHR si{};
    si.sType  = VK_STRUCTURE_TYPE_XLIB_SURFACE_CREATE_INFO_KHR;
    si.dpy    = m_pDisplay;
    si.window = m_Window;
    VkResult r = vkCreateXlibSurfaceKHR(m_instance, &si, nullptr, &m_surface);
    if (r != VK_SUCCESS)
    {
        g_Log->Error("vkCreateXlibSurfaceKHR failed: %d", (int)r);
        return false;
    }

    g_Log->Info("CDisplayVulkan: X11 initialized %ux%u (fullscreen=%d)",
                m_Width, m_Height, (int)_bFullscreen);
    return true;
}

// ===========================================================================
// Title
// ===========================================================================

void CDisplayVulkan::Title(const std::string& _title)
{
#ifdef HAVE_WAYLAND
    if (m_bWayland)
    {
#ifdef HAVE_LIBDECOR
        if (m_bUsingLibdecor && m_pLibdecorFrame)
        {
            libdecor_frame_set_title(m_pLibdecorFrame, _title.c_str());
            return;
        }
#endif
        if (m_pXdgToplevel) xdg_toplevel_set_title(m_pXdgToplevel, _title.c_str());
        return;
    }
#endif
    if (m_pDisplay && m_Window)
        XStoreName(m_pDisplay, m_Window, _title.c_str());
}

// ===========================================================================
// Update — pump display events each frame
// ===========================================================================

void CDisplayVulkan::Update()
{
    PlatformUtils_DrainMainThreadQueue();
    // The idle cursor hides only in fullscreen with no Settings or wizard up. Leaving
    // fullscreen (by key or by the compositor) or opening either shows it at once, not at
    // the next mouse move. Runs after the queue, so the idle timer's hide never shows.
    if (PlatformUtils_GetCursorHidden() &&
        (!m_bFullScreen || FirstTimeSetupVulkan_IsWizardVisible() ||
         SettingsDialogVulkan_IsVisible()))
        PlatformUtils::SetCursorHidden(false);
    checkEvents();
    applyPreservedAspect();
}

// Preserve Aspect Ratio (#973), once per frame: when the option or the shape it
// asks for changes (at startup, in Settings, or when the window turns portrait),
// tells the X11 window manager, which then holds the shape while an edge is
// dragged, and fits a floating window to the shape, keeping its width. Wayland
// drags are handled in snapToPreservedAspect.
void CDisplayVulkan::applyPreservedAspect()
{
    if (m_bScreensaver)
        return;

    uint32_t curW = m_Width, curH = m_Height;
#ifdef HAVE_WAYLAND
    if (m_bWayland)
    {
        curW = m_logicalWidth;
        curH = m_logicalHeight;
    }
#endif
    uint32_t num = 0, den = 0;
    const bool on = preservedAspect(curW, curH, num, den);
    const uint32_t mode = on ? num : 0;
    if (mode == m_aspectMode)
        return;
    m_aspectMode = mode;

    if (!m_bWayland && m_pDisplay && m_Window)
    {
        // The WM ignores the hint while the window is fullscreen or maximized.
        XSizeHints hints{};
        if (on)
        {
            // Large terms: under XWayland, mutter divides each by the desktop
            // scale and rounds, which turns 16/9 into 8/5 at 200%.
            hints.flags = PAspect;
            hints.min_aspect.x = hints.max_aspect.x = static_cast<int>(num) * 3600;
            hints.min_aspect.y = hints.max_aspect.y = static_cast<int>(den) * 3600;
        }
        XSetWMNormalHints(m_pDisplay, m_Window, &hints);
    }

    if (!on || m_bFullScreen || !m_bFloating || curW == 0)
        return;
    const uint32_t newH =
        std::max<uint32_t>(1, static_cast<uint32_t>(std::lround(curW * double(den) / num)));
    if (newH == curH)
        return;
    g_Log->Info("CDisplayVulkan: Preserve Aspect Ratio: window %ux%u -> %ux%u",
                curW, curH, curW, newH);

#ifdef HAVE_WAYLAND
    if (m_bWayland)
    {
        setWaylandLogicalSize(curW, newH);
#ifdef HAVE_LIBDECOR
        if (m_bUsingLibdecor && m_pLibdecorFrame)
        {
            libdecor_state* state =
                libdecor_state_new(static_cast<int>(curW), static_cast<int>(newH));
            libdecor_frame_commit(m_pLibdecorFrame, state, nullptr);
            libdecor_state_free(state);
        }
#endif
        wl_surface_commit(m_pWlSurface);
        wl_display_flush(m_pWlDisplay);
        return;
    }
#endif
    if (m_pDisplay && m_Window)
    {
        XResizeWindow(m_pDisplay, m_Window, curW, newH);
        XFlush(m_pDisplay);
    }
}

void CDisplayVulkan::checkEvents()
{
#ifdef HAVE_WAYLAND
    if (m_bWayland)
    {
        if (m_bPointerInsideContent &&
            PlatformUtils_GetCursorHidden() != m_bWaylandCursorHiddenApplied)
        {
            updateWaylandCursor();
        }
        if (wl_display_flush(m_pWlDisplay) == -1 && errno != EAGAIN)
        {
            g_Log->Info("CDisplayVulkan: Wayland display disconnected (flush)");
            m_bClosed = true;
            return;
        }
#ifdef HAVE_LIBDECOR
        if (m_bUsingLibdecor && m_pLibdecorContext)
        {
            int ld = libdecor_dispatch(m_pLibdecorContext, 0);
            while (ld > 0)
                ld = libdecor_dispatch(m_pLibdecorContext, 0);
            if (ld < 0)
            {
                g_Log->Info("CDisplayVulkan: Wayland display disconnected (libdecor)");
                m_bClosed = true;
                return;
            }
        }
#endif
        while (wl_display_prepare_read(m_pWlDisplay) != 0)
        {
            if (wl_display_dispatch_pending(m_pWlDisplay) < 0)
            {
                g_Log->Info("CDisplayVulkan: Wayland display disconnected (dispatch pending)");
                m_bClosed = true;
                return;
            }
        }
        struct pollfd pfd = { wl_display_get_fd(m_pWlDisplay), POLLIN, 0 };
        const int pr = poll(&pfd, 1, 0);
        if (pr > 0)
        {
            if (!(pfd.revents & (POLLIN | POLLERR | POLLHUP)))
            {
                wl_display_cancel_read(m_pWlDisplay);
                g_Log->Info("CDisplayVulkan: Wayland display poll error (revents=0x%x)",
                            static_cast<unsigned>(pfd.revents));
                m_bClosed = true;
                return;
            }
            if (wl_display_read_events(m_pWlDisplay) < 0)
            {
                g_Log->Info("CDisplayVulkan: Wayland display disconnected (read events)");
                m_bClosed = true;
                return;
            }
        }
        else
        {
            wl_display_cancel_read(m_pWlDisplay);
            if (pr < 0 && errno != EINTR)
            {
                g_Log->Info("CDisplayVulkan: Wayland display poll failed");
                m_bClosed = true;
                return;
            }
        }
        if (wl_display_dispatch_pending(m_pWlDisplay) < 0)
        {
            g_Log->Info("CDisplayVulkan: Wayland display disconnected (dispatch)");
            m_bClosed = true;
            return;
        }
        if (m_bClosed)
            return;
        repeatHeldKey();
        return;
    }
#endif

    // Hide the cursor as on Wayland, Mac and Windows: only when the client asks (fullscreen,
    // after the mouse has been still for a while; see Update()).
    {
        const bool hide = PlatformUtils_GetCursorHidden();
        static bool s_cursorHidden = false;
        if (!hide && s_cursorHidden)  { applyDefaultCursor();   s_cursorHidden = false; }
        if (hide && !s_cursorHidden)  { applyInvisibleCursor(); s_cursorHidden = true;  }
    }

    XEvent xEvent;
    while (XPending(m_pDisplay))
    {
        XNextEvent(m_pDisplay, &xEvent);

        if (xEvent.type == ClientMessage)
        {
            if (static_cast<Atom>(xEvent.xclient.data.l[0]) == m_wmDeleteWindow)
            {
                g_Log->Info("CDisplayVulkan: window closed (X11 WM_DELETE_WINDOW)");
                m_bClosed = true;
                return;
            }
        }

        if (xEvent.type == SelectionRequest)
        {
            answerX11SelectionRequest(xEvent.xselectionrequest);
            continue;
        }
        if (xEvent.type == SelectionClear)
        {
            if (xEvent.xselectionclear.selection == m_atomClipboard)
                m_x11ClipboardText.clear();
            continue;
        }

        if (xEvent.type == KeyPress)
            m_lastX11KeyTime = xEvent.xkey.time;
        if (xEvent.type == KeyPress || xEvent.type == KeyRelease)
        {
            auto spEvent = std::make_shared<CKeyEvent>();
            spEvent->m_bPressed = (xEvent.type == KeyPress);
            spEvent->m_bCtrl    = (xEvent.xkey.state & ControlMask) != 0;

            int nSyms = 0;
            KeySym* syms = XGetKeyboardMapping(m_pDisplay,
                                               xEvent.xkey.keycode, 1, &nSyms);
            KeySym x11keysym = XK_VoidSymbol;
            if (syms)
            {
                x11keysym = syms[0];
                switch (x11keysym)
                {
                case XK_F1:     spEvent->m_Code = CKeyEvent::KEY_F1;    break;
                case XK_F2:     spEvent->m_Code = CKeyEvent::KEY_F2;    break;
                case XK_F3:     spEvent->m_Code = CKeyEvent::KEY_F3;    break;
                case XK_F4:     spEvent->m_Code = CKeyEvent::KEY_F4;    break;
                case XK_F8:     spEvent->m_Code = CKeyEvent::KEY_F8;    break;
                case XK_0:      spEvent->m_Code = CKeyEvent::KEY_0;     break;
                case XK_1:      spEvent->m_Code = CKeyEvent::KEY_1;     break;
                case XK_2:      spEvent->m_Code = CKeyEvent::KEY_2;     break;
                case XK_3:      spEvent->m_Code = CKeyEvent::KEY_3;     break;
                case XK_4:      spEvent->m_Code = CKeyEvent::KEY_4;     break;
                case XK_5:      spEvent->m_Code = CKeyEvent::KEY_5;     break;
                case XK_6:      spEvent->m_Code = CKeyEvent::KEY_6;     break;
                case XK_7:      spEvent->m_Code = CKeyEvent::KEY_7;     break;
                case XK_8:      spEvent->m_Code = CKeyEvent::KEY_8;     break;
                case XK_9:      spEvent->m_Code = CKeyEvent::KEY_9;     break;
                case XK_f:      spEvent->m_Code = CKeyEvent::KEY_F;     break;
                case XK_s:      spEvent->m_Code = CKeyEvent::KEY_S;     break;
                case XK_a:      spEvent->m_Code = CKeyEvent::KEY_A;     break;
                case XK_d:      spEvent->m_Code = CKeyEvent::KEY_D;     break;
                case XK_r:      spEvent->m_Code = CKeyEvent::KEY_R;     break;
                case XK_h:      spEvent->m_Code = CKeyEvent::KEY_H;     break;
                case XK_j:      spEvent->m_Code = CKeyEvent::KEY_J;     break;
                case XK_k:      spEvent->m_Code = CKeyEvent::KEY_K;     break;
                case XK_l:      spEvent->m_Code = CKeyEvent::KEY_L;     break;
                case XK_c:      spEvent->m_Code = CKeyEvent::KEY_C;     break;
                case XK_v:      spEvent->m_Code = CKeyEvent::KEY_V;     break;
                case XK_w:      spEvent->m_Code = CKeyEvent::KEY_W;     break;
                case XK_n:      spEvent->m_Code = CKeyEvent::KEY_N;     break;
                case XK_b:      spEvent->m_Code = CKeyEvent::KEY_B;     break;
                case XK_q:      spEvent->m_Code = CKeyEvent::KEY_Q;     break;
                case XK_comma:  spEvent->m_Code = CKeyEvent::KEY_Comma; break;
                case XK_space:  spEvent->m_Code = CKeyEvent::KEY_SPACE; break;
                case XK_Left:   spEvent->m_Code = CKeyEvent::KEY_LEFT;  break;
                case XK_Right:  spEvent->m_Code = CKeyEvent::KEY_RIGHT; break;
                case XK_Up:     spEvent->m_Code = CKeyEvent::KEY_UP;    break;
                case XK_Down:   spEvent->m_Code = CKeyEvent::KEY_DOWN;  break;
                case XK_Escape: spEvent->m_Code = CKeyEvent::KEY_Esc;   break;
                default:        spEvent->m_Code = CKeyEvent::KEY_NONE;  break;
                }
                XFree(syms);
            }

            // Feed into ImGui overlays on X11. The bindings above use the base
            // keysym (syms[0]); the overlays need the layout-aware one, with Shift
            // and NumLock applied, which XLookupString gives (issue #851).
            KeySym typedSym = NoSymbol;
            char latin1[8];
            XLookupString(&xEvent.xkey, latin1, sizeof latin1, &typedSym, nullptr);
            if (typedSym == NoSymbol)
                typedSym = x11keysym;
            if (typedSym != NoSymbol && typedSym != XK_VoidSymbol)
            {
                char utf8[8] = {};
                if (spEvent->m_bPressed)
                    keysymToUtf8(typedSym, utf8);
                const bool shift = (xEvent.xkey.state & ShiftMask) != 0;
                const uint32_t sym = static_cast<uint32_t>(typedSym);
                if (FirstTimeSetupVulkan_FeedKey(sym, spEvent->m_bPressed, spEvent->m_bCtrl,
                                                 shift, utf8))
                    continue;
                if (SettingsDialogVulkan_FeedKey(sym, spEvent->m_bPressed, spEvent->m_bCtrl,
                                                 shift, utf8))
                    continue;
            }
            m_EventQueue.push(std::static_pointer_cast<CEvent>(spEvent));
        }

        if (xEvent.type == ConfigureNotify && xEvent.xconfigure.window == m_Window)
        {
            // Keep m_Width/m_Height in sync with the actual window size as reported
            // by the WM.  This matters because StatsConsole uses Display()->Width/Height()
            // to compute normalised HUD coordinates, while DrawQuad's vertex shader uses
            // m_swapExtent.  If the two disagree after a WM-driven resize (e.g. fullscreen
            // toggle), the background rect is rendered at the wrong aspect ratio and can
            // appear as an ellipse rather than a rectangle.
            m_Width  = static_cast<uint32_t>(xEvent.xconfigure.width);
            m_Height = static_cast<uint32_t>(xEvent.xconfigure.height);
            // It may have moved to another monitor.
            m_xRefreshDirty = true;
        }

        if (m_xrrEventBase >= 0 &&
            (xEvent.type == m_xrrEventBase + RRScreenChangeNotify ||
             xEvent.type == m_xrrEventBase + RRNotify))
            m_xRefreshDirty = true;

        if (xEvent.type == MotionNotify)
        {
            FirstTimeSetupVulkan_FeedMousePos(xEvent.xmotion.x, xEvent.xmotion.y);
            SettingsDialogVulkan_FeedMousePos(xEvent.xmotion.x, xEvent.xmotion.y);
            auto& mouseCallback = PlatformUtils_GetMouseCallback();
            if (mouseCallback) mouseCallback(xEvent.xmotion.x, xEvent.xmotion.y);
        }

        if (xEvent.type == ButtonPress || xEvent.type == ButtonRelease)
        {
            // Map X11 button numbers to BTN_LEFT/RIGHT/MIDDLE (linux/input-event-codes.h).
            static const uint32_t kX11ToLinux[] = {0, 272, 273, 274};
            const uint32_t btn = (xEvent.xbutton.button <= 3)
                                 ? kX11ToLinux[xEvent.xbutton.button] : 0;
            const bool pressed = (xEvent.type == ButtonPress);
            FirstTimeSetupVulkan_FeedMouseButton(btn, pressed);
            SettingsDialogVulkan_FeedMouseButton(btn, pressed);
        }
    }

    // Once per batch of events, so dragging the window doesn't query per event.
    if (m_xRefreshDirty)
        updateX11RefreshRate();
}

// ===========================================================================
// Fullscreen
// ===========================================================================

void CDisplayVulkan::setFullScreen(bool enabled)
{
    if (m_bLayerShell)
        return;
#ifdef HAVE_WAYLAND
    if (m_bWayland && enabled)
        rememberWindowedSize();
#endif
    m_bFullScreen = enabled;

#ifdef HAVE_WAYLAND
    if (m_bWayland)
    {
#ifdef HAVE_LIBDECOR
        if (m_bUsingLibdecor)
        {
            if (!m_pLibdecorFrame) return;
            if (enabled)
            {
                libdecor_frame_set_fullscreen(m_pLibdecorFrame, nullptr);
            }
            else
            {
                restoreWindowedSize();
                libdecor_frame_unset_fullscreen(m_pLibdecorFrame);
                libdecor_state* state =
                    libdecor_state_new(static_cast<int>(m_logicalWidth),
                                       static_cast<int>(m_logicalHeight));
                libdecor_frame_commit(m_pLibdecorFrame, state, nullptr);
                wl_surface_commit(m_pWlSurface);
                libdecor_state_free(state);
            }
            wl_display_flush(m_pWlDisplay);
            return;
        }
#endif
        if (!m_pXdgToplevel) return;
        m_bFullscreenRequestPending = true;
        if (enabled)
        {
            xdg_toplevel_set_fullscreen(m_pXdgToplevel, nullptr);
        }
        else
        {
            // Back to the size it had before; the compositor will send 0,0
            // in the configure event (defers to client), so set it here.
            restoreWindowedSize();
            xdg_toplevel_unset_fullscreen(m_pXdgToplevel);
            // Re-assert server-side decorations — some compositors drop them during fullscreen
            if (m_pToplevelDecoration)
                zxdg_toplevel_decoration_v1_set_mode(m_pToplevelDecoration,
                    ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
        }
        wl_surface_commit(m_pWlSurface);
        wl_display_flush(m_pWlDisplay);
        return;
    }
#endif

    setWindowDecorations(!enabled);
    if (!m_pDisplay || !m_Window) return;

    // EWMH _NET_WM_STATE client message format:
    //   data.l[0] = 0 (remove), 1 (add), or 2 (toggle)  — NOT an Atom value
    //   data.l[1] = first property atom to change
    //   data.l[2] = second property atom (0 if only one)
    //   data.l[3] = source indication: 1 = normal application
    XEvent e{};
    e.type                 = ClientMessage;
    e.xclient.window       = m_Window;
    e.xclient.message_type = m_netWmState;
    e.xclient.format       = 32;
    e.xclient.data.l[0]    = enabled ? 1L : 0L;
    e.xclient.data.l[1]    = static_cast<long>(m_netWmFullscreen);
    e.xclient.data.l[2]    = 0L;
    e.xclient.data.l[3]    = 1L;
    XSendEvent(m_pDisplay, DefaultRootWindow(m_pDisplay), False,
               SubstructureNotifyMask | SubstructureRedirectMask, &e);
    XFlush(m_pDisplay);
}

// ---------------------------------------------------------------------------
// Window decorations (Motif hints — X11 only)
// ---------------------------------------------------------------------------

void CDisplayVulkan::setWindowDecorations(bool enabled)
{
    if (!m_pDisplay || !m_Window) return;
    Atom motifAtom = XInternAtom(m_pDisplay, "_MOTIF_WM_HINTS", True);
    if (motifAtom == None) return;

    MotifWmHints hints{};
    hints.flags       = MWM_HINTS_DECORATIONS;
    hints.decorations = enabled ? 1 : 0;
    XChangeProperty(m_pDisplay, m_Window, motifAtom, motifAtom, 32,
                    PropModeReplace,
                    reinterpret_cast<unsigned char*>(&hints),
                    sizeof(MotifWmHints) / sizeof(long));
}

// ---------------------------------------------------------------------------
// Invisible cursor (X11 only — Wayland compositors handle this natively)
// ---------------------------------------------------------------------------

void CDisplayVulkan::applyInvisibleCursor()
{
    if (!m_pDisplay || !m_Window) return;
    static char noData[8] = {};
    XColor black{};
    Pixmap bm = XCreateBitmapFromData(m_pDisplay, m_Window, noData, 8, 8);
    Cursor cur = XCreatePixmapCursor(m_pDisplay, bm, bm, &black, &black, 0, 0);
    XDefineCursor(m_pDisplay, m_Window, cur);
    XFreeCursor(m_pDisplay, cur);
    XFreePixmap(m_pDisplay, bm);
}

void CDisplayVulkan::applyDefaultCursor()
{
    if (!m_pDisplay || !m_Window) return;
    // XC_left_ptr (68) is the standard arrow cursor.
    Cursor cur = XCreateFontCursor(m_pDisplay, 68);
    XDefineCursor(m_pDisplay, m_Window, cur);
    XFreeCursor(m_pDisplay, cur);
}

} // namespace DisplayOutput

#endif // !WIN32
