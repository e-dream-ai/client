// Linux-internal PlatformUtils helpers — not part of the public API.
// Include this in DisplayVulkan.cpp and PlatformUtils_Linux.cpp.
#pragma once

#include <functional>
#include <string>

// Drain the main-thread dispatch queue posted via DispatchOnMainThread().
// Call once per iteration of the main loop.
void PlatformUtils_DrainMainThreadQueue();

// Returns the cursor-hidden state last set by PlatformUtils::SetCursorHidden().
bool PlatformUtils_GetCursorHidden();

// Returns the mouse-moved callback stored by SetOnMouseMovedCallback().
std::function<void(int, int)>& PlatformUtils_GetMouseCallback();

// UI scale factor for ImGui dialogs (1.0 = 96 DPI, 2.0 = 192 DPI, etc.).
// InitUIScale() seeds from env vars (GDK_SCALE, QT_SCALE_FACTOR); display
// init then calls SetUIScale() with a more precise value if available.
void  PlatformUtils_InitUIScale();
float PlatformUtils_GetUIScale();
void  PlatformUtils_SetUIScale(float scale);

// The system clipboard, through the display backend: Wayland's wl_data_device or X11's
// CLIPBOARD selection, with no helper programs. Main (render) thread only. Read returns ""
// when no backend is registered or the clipboard holds no text.
void        PlatformUtils_SetClipboardReader(std::function<std::string()> reader);
void        PlatformUtils_SetClipboardWriter(std::function<void(const std::string&)> writer);
std::string PlatformUtils_ReadClipboard();
void        PlatformUtils_WriteClipboard(const std::string& text);
