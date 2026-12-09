#if !defined(WIN32) && !defined(MAC)

#include "SettingsDialogVulkan.h"

#include "CacheManager.h"
#include "ContentDownloader.h"
#include "EDreamClient.h"
#include "PlatformUtils.h"
#include "PlatformUtils_Internal.h"
#include "Player.h"
#include "DialogImageLinux.h"
#include "ServerConfig.h"
#include "Settings.h"
#include "storage.h"
#include "client.h"
#include "ContentFolderChange.h"
#include "ThemeLinux.h"
#include "Log.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <strings.h>
#include <thread>
#include <string_view>

#include <imgui.h>

#include "ImGuiKeyFeedLinux.h"

namespace {

#ifdef STAGE
constexpr const char* kUrlCreateAccount = "https://stage.infinidream.ai/account";
constexpr const char* kUrlHelp          = "https://stage.infinidream.ai/help";
constexpr const char* kUrlWebRemote     = "https://stage.infinidream.ai/rc";
constexpr const char* kUrlPlaylists     = "https://stage.infinidream.ai/playlists";
#else
constexpr const char* kUrlCreateAccount = "https://alpha.infinidream.ai/account";
constexpr const char* kUrlHelp          = "https://alpha.infinidream.ai/help";
constexpr const char* kUrlWebRemote     = "https://alpha.infinidream.ai/rc";
constexpr const char* kUrlPlaylists     = "https://alpha.infinidream.ai/playlists";
#endif

// Colors the settings dialog draws with beyond ImGui's base light/dark style.
struct SettingsPalette
{
    ImVec4 windowBg, border, text, textDisabled;
    ImVec4 tab, tabActive, tabHovered, flatTabHovered;
    ImVec4 button, buttonHovered, buttonActive;
    ImVec4 frameBg, frameBgHovered, frameBgActive;
    ImVec4 secondaryButton, secondaryButtonHovered, secondaryButtonActive;
    ImVec4 sectionDivider;
    ImVec4 backdrop; // over the dream scene, under the dialog
    ImU32 controlBorder;
};

const SettingsPalette kSettingsLight = {
    ImVec4(0.98f, 0.98f, 0.98f, 1.00f), ImVec4(0.82f, 0.82f, 0.82f, 1.00f),
    ImVec4(0.08f, 0.08f, 0.08f, 1.00f), ImVec4(0.40f, 0.40f, 0.40f, 1.00f),
    ImVec4(0.92f, 0.92f, 0.92f, 1.00f), ImVec4(0.98f, 0.98f, 0.98f, 1.00f),
    ImVec4(0.95f, 0.95f, 0.95f, 1.00f), ImVec4(0.f, 0.f, 0.f, 0.06f),
    // Clearly darker than the 0.98 window so buttons read as buttons.
    ImVec4(0.86f, 0.86f, 0.86f, 1.00f), ImVec4(0.81f, 0.81f, 0.81f, 1.00f), ImVec4(0.75f, 0.75f, 0.75f, 1.00f),
    ImVec4(1.00f, 1.00f, 1.00f, 1.00f), ImVec4(0.97f, 0.97f, 0.97f, 1.00f), ImVec4(0.95f, 0.95f, 0.95f, 1.00f),
    ImVec4(0.90f, 0.90f, 0.90f, 1.00f), ImVec4(0.86f, 0.86f, 0.86f, 1.00f), ImVec4(0.82f, 0.82f, 0.82f, 1.00f),
    ImVec4(0.90f, 0.90f, 0.90f, 1.00f),
    ImVec4(1.0f, 1.0f, 1.0f, 0.16f),
    IM_COL32(224, 224, 224, 255),
};

const SettingsPalette kSettingsDark = {
    ImVec4(0.15f, 0.15f, 0.16f, 1.00f), ImVec4(0.32f, 0.32f, 0.34f, 1.00f),
    ImVec4(0.92f, 0.92f, 0.94f, 1.00f), ImVec4(0.60f, 0.60f, 0.62f, 1.00f),
    ImVec4(0.20f, 0.20f, 0.21f, 1.00f), ImVec4(0.15f, 0.15f, 0.16f, 1.00f),
    ImVec4(0.18f, 0.18f, 0.19f, 1.00f), ImVec4(1.f, 1.f, 1.f, 0.08f),
    ImVec4(0.30f, 0.30f, 0.32f, 1.00f), ImVec4(0.36f, 0.36f, 0.38f, 1.00f), ImVec4(0.24f, 0.24f, 0.26f, 1.00f),
    ImVec4(0.20f, 0.20f, 0.21f, 1.00f), ImVec4(0.23f, 0.23f, 0.24f, 1.00f), ImVec4(0.25f, 0.25f, 0.26f, 1.00f),
    ImVec4(0.30f, 0.30f, 0.32f, 1.00f), ImVec4(0.36f, 0.36f, 0.38f, 1.00f), ImVec4(0.24f, 0.24f, 0.26f, 1.00f),
    ImVec4(0.28f, 0.28f, 0.30f, 1.00f),
    ImVec4(0.0f, 0.0f, 0.0f, 0.30f),
    ImGui::ColorConvertFloat4ToU32(ImVec4(92 / 255.f, 92 / 255.f, 96 / 255.f, 1.f)),
};

const SettingsPalette& Palette()
{
    return ThemeLinux::IsDark() ? kSettingsDark : kSettingsLight;
}

// Whichever ImGui's base colors were last set for.
bool g_styleIsDark = true;

void SetStyleColors(bool dark)
{
    g_styleIsDark = dark;
    if (dark)
        ImGui::StyleColorsDark(&ImGui::GetStyle());
    else
        ImGui::StyleColorsLight();
}

static float g_uiScale = 1.0f; // refreshed from PlatformUtils_GetUIScale() on each show
static inline float S(float v) { return v * g_uiScale; }

// The version line under the buttons: its text size, and its row's height, unscaled.
constexpr float kVersionTextSize = 15.f;
constexpr float kVersionLineHeight = kVersionTextSize * 1.3f + 4.f;

std::atomic<bool> g_showRequested{false};
std::atomic<bool> g_visible{false};
std::atomic<bool> g_wasPausedBeforeDialog{false};
std::atomic<bool> g_wasUserPausedBeforeDialog{false};
std::atomic<bool> g_pausedBySettingsDialog{false};
std::atomic<bool> g_fontsLoaded{false};

ImFont* g_regularUiFont = nullptr;
ImFont* g_boldUiFont    = nullptr;

char g_nicknameBuf[256]          = {};
char g_codeBuf[32]               = {};
char g_previousLoginEmailBuf[256] = {};
bool g_hasPreviousLoginEmail     = false;
bool g_sentCode                  = false;
char g_statusBuf[256]            = {};
char g_errorPopupMessage[512]    = {};
// Open the "##auth_error" popup at the next frame: set where a request's result is taken
// up, outside any child window, so the popup opens in the window that draws it (code review
// L5: OpenPopup inside the Account tab's child never matched BeginPopupModal outside it).
bool g_openAuthPopup             = false;
// The popup tells of an account change: its OK quits (code review L7).
bool g_authPopupQuits            = false;
bool g_authPopupShowing          = false; // as of this frame

// Sign-in and sign-out requests run on a thread of their own, as on Windows, so the window
// keeps drawing and answering the compositor while one is out, which can take 30 s
// (code review L6). The Account tab's controls, and closing the dialog, are off meanwhile.
enum class AuthJob
{
    None,
    SendCode,
    Validate,
    SignOut
};
std::atomic<bool> g_authBusy{false};
std::atomic<bool> g_authDone{false};
AuthJob g_authJob = AuthJob::None; // set on the render thread before the request starts
std::mutex g_authMutex;
EDreamClient::SendCodeResult g_authSendResult{false, 0, std::string()};
EDreamClient::ValidateCodeResult g_authValidateResult{
    false, EDreamClient::ValidationFailureReason::None, 0, std::string()};
std::string g_versionText;

bool   g_preserveAR     = false;
bool   g_rotatePortrait = false;

char g_contentDirBuf[512] = {};
bool g_unlimitedCache     = false;
int  g_cacheSizeGb        = 10;


// ---------------------------------------------------------------------------
// Font loading
// ---------------------------------------------------------------------------

static std::string FindSystemFont(const char* name)
{
    static const char* const kDirs[] = {
        "/usr/share/fonts/TTF/",
        "/usr/share/fonts/truetype/",
        "/usr/share/fonts/noto/",
        "/usr/share/fonts/truetype/noto/",
        "/usr/share/fonts/truetype/liberation/",
        "/usr/share/fonts/truetype/dejavu/",
        "/usr/share/fonts/",
        nullptr,
    };
    for (int i = 0; kDirs[i]; ++i)
    {
        std::string path = std::string(kDirs[i]) + name;
        if (FILE* f = fopen(path.c_str(), "rb"))
        {
            fclose(f);
            return path;
        }
    }
    return {};
}

static void LoadDialogFonts()
{
    if (g_fontsLoaded.load(std::memory_order_acquire)) return;

    ImGuiIO& io = ImGui::GetIO();

    static const char* const kRegular[] = {
        "NotoSans-Regular.ttf", "NotoSans[wdth,wght].ttf",
        "LiberationSans-Regular.ttf", "DejaVuSans.ttf", nullptr,
    };
    static const char* const kBold[] = {
        "NotoSans-Bold.ttf", "NotoSans[wdth,wght].ttf",
        "LiberationSans-Bold.ttf", "DejaVuSans-Bold.ttf", nullptr,
    };

    std::string regular, bold;
    for (int i = 0; kRegular[i] && regular.empty(); ++i)
        regular = FindSystemFont(kRegular[i]);
    for (int i = 0; kBold[i] && bold.empty(); ++i)
        bold = FindSystemFont(kBold[i]);

    ImFontConfig cfg;
    cfg.OversampleH = 2;
    cfg.OversampleV = 2;

    constexpr float kUiTextSize = 20.f; // design-space baseline; always used as S(kUiTextSize)

    if (!regular.empty())
    {
        g_regularUiFont = io.Fonts->AddFontFromFileTTF(regular.c_str(), S(kUiTextSize), &cfg);
        g_Log->Info("SettingsDialog: loaded regular font '%s' at %.0fpx (uiScale=%.2f)",
                    regular.c_str(), S(kUiTextSize), g_uiScale);
    }
    else
    {
        g_Log->Warning("SettingsDialog: no regular font found; using embedded fallback");
    }

    if (!bold.empty())
    {
        g_boldUiFont = io.Fonts->AddFontFromFileTTF(bold.c_str(), S(kUiTextSize), &cfg);
        g_Log->Info("SettingsDialog: loaded bold font '%s' at %.0fpx", bold.c_str(), S(kUiTextSize));
    }

    g_fontsLoaded.store(true, std::memory_order_release);
}

// ---------------------------------------------------------------------------
// Clipboard
// ---------------------------------------------------------------------------

static const char* GetClipboardText(void*)
{
    static std::string s_buf;
    s_buf.clear();

    // Native Wayland clipboard first; the tools below are often not installed.
    s_buf = PlatformUtils_ReadClipboard();
    while (!s_buf.empty() && (s_buf.back() == '\n' || s_buf.back() == '\r'))
        s_buf.pop_back();
    if (!s_buf.empty())
        return s_buf.c_str();
    static const char* const kCmds[] = {
        "wl-paste --no-newline 2>/dev/null",
        "xclip -selection clipboard -o 2>/dev/null",
        "xsel --clipboard --output 2>/dev/null",
        nullptr,
    };
    for (int i = 0; kCmds[i]; ++i)
    {
        FILE* fp = popen(kCmds[i], "r");
        if (!fp) continue;
        char buf[256];
        while (fgets(buf, sizeof buf, fp))
            s_buf += buf;
        pclose(fp);
        if (!s_buf.empty()) return s_buf.c_str();
    }
    return s_buf.c_str();
}

// ---------------------------------------------------------------------------
// Inlined helpers and state
// ---------------------------------------------------------------------------

#include "SettingsDialogVulkan/SettingsDialogVulkan.CommonTextUi.inl"
#include "SettingsDialogVulkan/SettingsDialogVulkan.ContentFolder.inl"
#include "SettingsDialogVulkan/SettingsDialogVulkan.CommonSettingsState.inl"
#include "SettingsDialogVulkan/SettingsDialogVulkan.DialogLifecycle.inl"

// ---------------------------------------------------------------------------
// Tab draw functions
// ---------------------------------------------------------------------------

// Extra dialog height: what the tab drawn this frame wants, and what the dialog was given
// (last frame's want). See DrawSettingsDialog.
static float g_tabWantsExtraHeight = 0.f;
static float g_tabExtraHeight = 0.f;

static void ShowAuthPopup(const char* message, bool quits = false)
{
    std::strncpy(g_errorPopupMessage, message, sizeof g_errorPopupMessage - 1);
    g_errorPopupMessage[sizeof g_errorPopupMessage - 1] = '\0';
    g_openAuthPopup = true;
    g_authPopupQuits = quits;
}

// Starts a sign-in or sign-out request on a thread of its own; FinishAuthRequest takes up
// its result on the render thread.
static void StartAuthRequest(AuthJob job, std::string code = std::string())
{
    if (g_authBusy.exchange(true, std::memory_order_acq_rel))
        return;
    g_authJob = job;
    std::thread([job, code = std::move(code)]() {
        if (job == AuthJob::SendCode)
        {
            EDreamClient::SendCodeResult result = EDreamClient::SendCode();
            std::lock_guard<std::mutex> lock(g_authMutex);
            g_authSendResult = std::move(result);
        }
        else if (job == AuthJob::Validate)
        {
            EDreamClient::ValidateCodeResult result = EDreamClient::ValidateCodeDetailed(code);
            std::lock_guard<std::mutex> lock(g_authMutex);
            g_authValidateResult = std::move(result);
        }
        else
        {
            EDreamClient::SignOut();
        }
        g_authDone.store(true, std::memory_order_release);
    }).detach();
}

// Once a frame, whether or not the dialog is showing: the result of the request
// StartAuthRequest started, if it has come back.
static void FinishAuthRequest()
{
    if (!g_authDone.exchange(false, std::memory_order_acq_rel))
        return;
    const AuthJob job = g_authJob;
    g_authJob = AuthJob::None;
    EDreamClient::SendCodeResult sendResult{false, 0, std::string()};
    EDreamClient::ValidateCodeResult validateResult{
        false, EDreamClient::ValidationFailureReason::None, 0, std::string()};
    {
        std::lock_guard<std::mutex> lock(g_authMutex);
        sendResult = g_authSendResult;
        validateResult = g_authValidateResult;
    }
    g_authBusy.store(false, std::memory_order_release);

    if (job == AuthJob::SendCode)
    {
        g_sentCode = sendResult.success;
        if (!sendResult.success)
            ShowAuthPopup(sendResult.message.empty() ? "Failed to send verification code."
                                                     : sendResult.message.c_str());
    }
    else if (job == AuthJob::Validate)
    {
        if (validateResult.success)
        {
            // Case doesn't matter in an email address (code review W20, M12).
            const bool accountChanged =
                g_hasPreviousLoginEmail &&
                strcasecmp(g_previousLoginEmailBuf, g_nicknameBuf) != 0;
            EDreamClient::DidSignIn();
            g_sentCode = false;
            g_codeBuf[0] = '\0';
            if (accountChanged)
            {
                // It used to std::exit(0) here, mid-frame, with no word to the user, running
                // static destructors under live network and decoder threads (code review L7).
                g_Log->Info("Signed in to a different account: quitting");
                if (g_visible.load(std::memory_order_acquire))
                    ShowAuthPopup("You signed in to a different account. infinidream will now "
                                  "quit; open it again to use it.",
                                  true);
                else
                    ESRequestQuit();
            }
        }
        else
        {
            ShowAuthPopup(validateResult.message.empty()
                              ? "Validation failed. Please request a new code and sign in again."
                              : validateResult.message.c_str());
        }
    }
}

static void DrawAccountTab()
{
    #include "SettingsDialogVulkan/SettingsDialogVulkan.TabAccount.inl"
}

#include "KeysHelpImGui.inl"

static void DrawControlsTab()
{
    // This tab has the most text: it is set 15% smaller than the rest of the dialog.
    ImGui::PushFont(nullptr, ImGui::GetFontSize() * 0.85f);
    #include "SettingsDialogVulkan/SettingsDialogVulkan.TabControls.inl"
    ImGui::PopFont();
}

static void DrawDiskTab()
{
    #include "SettingsDialogVulkan/SettingsDialogVulkan.TabDisk.inl"
}

static void DrawDisplayTab()
{
    #include "SettingsDialogVulkan/SettingsDialogVulkan.TabDisplay.inl"
}


// ---------------------------------------------------------------------------
// Dialog layout
// ---------------------------------------------------------------------------

static void DrawSettingsDialog(float viewportW, float viewportH)
{
    // Height the open tab asked for beyond the design's, as of the last frame: the Disk tab
    // does when its red lines wrap and no longer fit.
    const float extraHeight = g_tabExtraHeight;
    g_tabWantsExtraHeight = 0.f;
    // The version line goes under the buttons, in its own row, as on Windows.
    const float versionLineHeight = kVersionLineHeight * g_uiScale;
    const float targetWidth  = S(595.f);
    const float targetHeight = S(450.f) + versionLineHeight + extraHeight;
    const float windowWidth  = (viewportW > (targetWidth + S(64.f))) ? targetWidth : (viewportW - S(32.f));
    const float windowHeight = (viewportH > (targetHeight + S(64.f))) ? targetHeight : (viewportH - S(32.f));
    const ImVec2 windowSize((windowWidth < S(460.f)) ? S(460.f) : windowWidth,
                            (windowHeight < S(340.f) + versionLineHeight) ? S(340.f) + versionLineHeight
                                                                          : windowHeight);
    ImGui::SetNextWindowSize(windowSize, ImGuiCond_Always);
    ImGui::SetNextWindowPos(ImVec2((viewportW - windowSize.x) * 0.5f, (viewportH - windowSize.y) * 0.5f),
                            ImGuiCond_Always);

    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, S(12.f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(S(18.f), S(16.f)));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, S(6.f));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(S(10.f), S(10.f)));
    const SettingsPalette& palette = Palette();
    ImGui::PushStyleColor(ImGuiCol_WindowBg,      palette.windowBg);
    ImGui::PushStyleColor(ImGuiCol_Border,        palette.border);
    ImGui::PushStyleColor(ImGuiCol_Text,          palette.text);
    ImGui::PushStyleColor(ImGuiCol_TextDisabled,  palette.textDisabled);
    ImGui::PushStyleColor(ImGuiCol_Tab,           palette.tab);
    ImGui::PushStyleColor(ImGuiCol_TabActive,     palette.tabActive);
    ImGui::PushStyleColor(ImGuiCol_TabHovered,    palette.tabHovered);
    ImGui::PushStyleColor(ImGuiCol_Button,        palette.button);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, palette.buttonHovered);
    ImGui::PushStyleColor(ImGuiCol_ButtonActive,  palette.buttonActive);
    ImGui::PushStyleColor(ImGuiCol_FrameBg,       palette.frameBg);
    ImGui::PushStyleColor(ImGuiCol_FrameBgHovered,palette.frameBgHovered);
    ImGui::PushStyleColor(ImGuiCol_FrameBgActive, palette.frameBgActive);

    ImGuiWindowFlags flags = ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoCollapse |
                             ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoMove |
                             ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse;
    if (ImGui::Begin("##SettingsDialog", nullptr, flags))
    {
        const float buttonRowHeight = S(44.f);
        const float footerHeight    = buttonRowHeight + versionLineHeight;
        // Between the content child and the footer: the child's item spacing, the 1 px
        // separator, then its item spacing. Short of that, the footer clips the version
        // line's descenders.
        const float separatorReserve = 2.f * ImGui::GetStyle().ItemSpacing.y + 1.f;
        float contentHeight = ImGui::GetContentRegionAvail().y - footerHeight - separatorReserve;
        if (contentHeight < S(120.f)) contentHeight = S(120.f);

        ImGui::BeginChild("settings_content_region", ImVec2(0.f, contentHeight), false,
                          ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);

        // Flat tab strip with hairline + accent underline on active tab.
        ImGui::PushStyleColor(ImGuiCol_Tab,              ImVec4(0.f, 0.f, 0.f, 0.f));
        ImGui::PushStyleColor(ImGuiCol_TabHovered,       palette.flatTabHovered);
        ImGui::PushStyleColor(ImGuiCol_TabActive,        ImVec4(0.f, 0.f, 0.f, 0.f));
        ImGui::PushStyleColor(ImGuiCol_TabUnfocused,     ImVec4(0.f, 0.f, 0.f, 0.f));
        ImGui::PushStyleColor(ImGuiCol_TabUnfocusedActive, ImVec4(0.f, 0.f, 0.f, 0.f));
        ImGui::PushStyleVar(ImGuiStyleVar_TabBorderSize, 0.f);
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(S(14.f), S(8.f)));

        bool activeTabFound = false;
        ImVec2 activeTabMin(0.f, 0.f);
        ImVec2 activeTabMax(0.f, 0.f);
        const auto drawTabItem = [&](const char* label, void (*body)()) {
            const bool open = ImGui::BeginTabItem(label);
            if (open && !activeTabFound)
            {
                activeTabMin = ImGui::GetItemRectMin();
                activeTabMax = ImGui::GetItemRectMax();
                activeTabFound = true;
            }
            if (open)
            {
                ImGui::PopStyleVar(); // FramePadding
                body();
                ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(S(14.f), S(8.f)));
                ImGui::EndTabItem();
            }
        };

        if (ImGui::BeginTabBar("settings_tabs"))
        {
            drawTabItem("Account",  DrawAccountTab);
            drawTabItem("Controls", DrawControlsTab);
            drawTabItem("Disk",     DrawDiskTab);
            drawTabItem("Display",  DrawDisplayTab);
            ImGui::EndTabBar();
        }
        g_tabExtraHeight = g_tabWantsExtraHeight;

        ImGui::PopStyleVar(2);
        ImGui::PopStyleColor(5);

        if (activeTabFound)
        {
            ImDrawList* dl = ImGui::GetWindowDrawList();
            const ImU32 borderCol = ImGui::GetColorU32(ImGuiCol_Border);
            const ImU32 accentCol = ImGui::ColorConvertFloat4ToU32(ImVec4(0.f, 0.478f, 1.f, 1.f));
            const ImVec2 wPos = ImGui::GetWindowPos();
            const float wW = ImGui::GetWindowWidth();
            const float lineY = activeTabMax.y;
            dl->AddLine(ImVec2(wPos.x, lineY), ImVec2(wPos.x + wW, lineY), borderCol, 1.f);
            dl->AddLine(ImVec2(activeTabMin.x, lineY), ImVec2(activeTabMax.x, lineY), accentCol, S(2.f));
        }

        ImGui::EndChild();

        ImGui::Separator();
        ImGui::BeginChild("settings_footer_region", ImVec2(0.f, 0.f), false,
                          ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
        {
            const float helpButtonSize    = S(24.f);
            const float closeButtonWidth  = S(90.f);
            const float closeButtonHeight = S(32.f);
            const float originX       = ImGui::GetCursorPosX();
            const float contentWidth  = ImGui::GetContentRegionAvail().x;
            const float rowTopY       = ImGui::GetCursorPosY();
            const float rowCenterY    = rowTopY + (buttonRowHeight * 0.5f);
            const float buttonY       = rowCenterY - (closeButtonHeight * 0.5f);
            const float closeX        = originX + contentWidth - closeButtonWidth;
            const float buttonGap     = S(8.f);
            const float cancelX       = closeX - buttonGap - closeButtonWidth;

            // Cancel closes without saving; OK saves, or just closes when nothing changed
            // (#603).
            // Not while a sign-in request is out: its result is taken up here.
            const bool authBusy = g_authBusy.load(std::memory_order_acquire);
            ImGui::BeginDisabled(authBusy);
            ImGui::SetCursorPos(ImVec2(cancelX, buttonY));
            if (ImGui::Button("Cancel", ImVec2(closeButtonWidth, closeButtonHeight)))
                CloseDialog(false);

            // Once signed in, OK is the default button (blue, Return); while signed out,
            // Send Code / Validate on the Account tab hold that role.
            const bool closeIsDefault = EDreamClient::IsLoggedIn();
            if (closeIsDefault)
            {
                ImGui::PushStyleColor(ImGuiCol_Button,        ImVec4(0.00f, 0.48f, 1.00f, 1.00f));
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.10f, 0.56f, 1.00f, 1.00f));
                ImGui::PushStyleColor(ImGuiCol_ButtonActive,  ImVec4(0.00f, 0.40f, 0.86f, 1.00f));
                ImGui::PushStyleColor(ImGuiCol_Text,          ImVec4(1.f, 1.f, 1.f, 1.f));
                if (g_boldUiFont) ImGui::PushFont(g_boldUiFont);
            }
            ImGui::SetCursorPos(ImVec2(closeX, buttonY));
            if (ImGui::Button("OK", ImVec2(closeButtonWidth, closeButtonHeight)))
            {
                if (SettingsChanged())
                    OkPressed();
                else
                    CloseDialog(false);
            }
            if (closeIsDefault)
            {
                if (g_boldUiFont) ImGui::PopFont();
                ImGui::PopStyleColor(4);
            }
            ImGui::EndDisabled();

            // Help button: InvisibleButton + manual draw for pixel-perfect "?" centering.
            ImGui::SetCursorPos(ImVec2(originX, rowCenterY - (helpButtonSize * 0.5f)));
            const bool helpClicked = ImGui::InvisibleButton("##help_btn", ImVec2(helpButtonSize, helpButtonSize));
            {
                ImDrawList* dl = ImGui::GetWindowDrawList();
                const ImVec2 btnMin = ImGui::GetItemRectMin();
                const ImVec2 center(btnMin.x + helpButtonSize * 0.5f, btnMin.y + helpButtonSize * 0.5f);
                const ImU32 bgCol = ImGui::IsItemActive()  ? ImGui::GetColorU32(ImGuiCol_ButtonActive)  :
                                    ImGui::IsItemHovered() ? ImGui::GetColorU32(ImGuiCol_ButtonHovered) :
                                                             ImGui::GetColorU32(ImGuiCol_Button);
                dl->AddCircleFilled(center, helpButtonSize * 0.5f, bgCol, 24);
                dl->AddCircle(center, helpButtonSize * 0.5f, ImGui::GetColorU32(ImGuiCol_Border), 24, 1.f);
                const char* q = "?";
                const ImVec2 qs = ImGui::CalcTextSize(q);
                dl->AddText(ImVec2(center.x - qs.x * 0.5f, center.y - qs.y * 0.5f),
                            ImGui::GetColorU32(ImGuiCol_Text), q);
            }
            if (helpClicked)
                PlatformUtils::OpenURLExternally(kUrlHelp);

            // The full version (revision + build time) under the buttons, smaller than the
            // UI text, and shrunk further if it's wider than the dialog.
            const float versionMaxW = contentWidth;
            float versionSize = S(kVersionTextSize);
            ImGui::PushFont(nullptr, versionSize);
            const float versionW = ImGui::CalcTextSize(g_versionText.c_str()).x;
            ImGui::PopFont();
            if (versionMaxW > 0.f && versionW > versionMaxW)
                versionSize *= versionMaxW / versionW;
            ImGui::PushFont(nullptr, versionSize);
            ImGui::SetCursorPos(ImVec2(originX, rowTopY + buttonRowHeight));
            ImGui::TextDisabled("%s", g_versionText.c_str());
            ImGui::PopFont();
        }
        ImGui::EndChild();

        // A sign-in error, or an account change. Opened and drawn here, in the dialog's own
        // window whatever tab is showing, so OpenPopup and BeginPopupModal agree on its id.
        if (g_openAuthPopup)
        {
            ImGui::OpenPopup("##auth_error");
            g_openAuthPopup = false;
        }
        g_authPopupShowing = ImGui::BeginPopupModal(
            "##auth_error", nullptr, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoTitleBar);
        if (g_authPopupShowing)
        {
            ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + S(420.f));
            ImGui::TextUnformatted(g_errorPopupMessage);
            ImGui::PopTextWrapPos();
            ImGui::Spacing();
            if (ImGui::Button(g_authPopupQuits ? "Quit" : "OK", ImVec2(S(80.f), 0.f)) ||
                ImGui::IsKeyPressed(ImGuiKey_Enter, false) ||
                ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false) ||
                (!g_authPopupQuits && ImGui::IsKeyPressed(ImGuiKey_Escape, false)))
            {
                ImGui::CloseCurrentPopup();
                if (g_authPopupQuits)
                    ESRequestQuit();
            }
            ImGui::EndPopup();
        }
    }
    ImGui::End();
    ImGui::PopStyleColor(13);
    ImGui::PopStyleVar(4);

    // While a question is up, its own buttons take Escape and Return; while a sign-in
    // request is out, or its message is showing, the dialog stays open.
    if (!AskingSomething() && !g_authBusy.load(std::memory_order_acquire) &&
        !g_authPopupShowing)
    {
        // Escape cancels, closing without saving (#603).
        if (ImGui::IsKeyPressed(ImGuiKey_Escape))
            CloseDialog(false);

        // Return activates the default button: OK, or closes when nothing changed. Skip it
        // while a text field has focus or keyboard nav has a visibly focused widget, so
        // Return still means "press this" there.
        const ImGuiIO& io = ImGui::GetIO();
        if (EDreamClient::IsLoggedIn() && !io.WantTextInput && !io.NavVisible &&
            (ImGui::IsKeyPressed(ImGuiKey_Enter, false) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false)))
        {
            if (SettingsChanged())
                OkPressed();
            else
                CloseDialog(false);
        }
    }

    // After the keys above, so the Escape that cancels a question doesn't also close the
    // settings.
    DrawAskPopup(viewportW);
}

// ---------------------------------------------------------------------------
// Callback registered with ESSetShowPreferencesCallback
// ---------------------------------------------------------------------------

static void OnShowPreferencesRequested()
{
    g_showRequested.store(true, std::memory_order_release);
}

} // namespace

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------

void SettingsDialogVulkan_Register()
{
    ESSetShowPreferencesCallback(OnShowPreferencesRequested);
}

bool SettingsDialogVulkan_IsVisible()
{
    return g_visible.load(std::memory_order_acquire);
}

void SettingsDialogVulkan_Toggle()
{
    if (g_visible.load(std::memory_order_acquire))
    {
        // Not in the middle of a move, a question or a sign-in request; otherwise like
        // Cancel.
        if (!AskingSomething() && !g_authBusy.load(std::memory_order_acquire))
            CloseDialog(false);
    }
    else
        OnShowPreferencesRequested();
}

void SettingsDialogVulkan_DrawIfNeeded()
{
    FinishAuthRequest();

    if (g_showRequested.load(std::memory_order_acquire))
    {
        g_showRequested.store(false, std::memory_order_release);

        g_uiScale = PlatformUtils_GetUIScale();
        // Shrink to fit the 595x450 design, the version line and a margin in the window.
        const ImVec2 display = ImGui::GetIO().DisplaySize;
        if (display.x > 0.f && display.y > 0.f)
            g_uiScale = (std::min)(g_uiScale, (std::min)(display.x / 659.f, display.y / (514.f + kVersionLineHeight)));
        LoadDialogFonts();

        // Re-apply io.FontDefault on every open: the wizard may have overwritten it
        // with its own S(15) body font between dialog opens.
        if (g_regularUiFont)
            ImGui::GetIO().FontDefault = g_regularUiFont;

        // Start from ImGui's own sizes each time: ScaleAllSizes multiplies what is there, so
        // without this the padding grew by the UI scale on every open, and the wizard's style
        // (padding, spacing) carried over into this one. Font sizing is kept.
        {
            ImGuiStyle& style = ImGui::GetStyle();
            ImGuiStyle fresh;
            fresh.FontSizeBase = style.FontSizeBase;
            fresh.FontScaleMain = style.FontScaleMain;
            fresh.FontScaleDpi = style.FontScaleDpi;
            style = fresh;
        }
        ImGui::GetStyle().ScaleAllSizes(g_uiScale);
        SetStyleColors(ThemeLinux::IsDark());
        ImGui::GetIO().ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
        ImGui::GetIO().GetClipboardTextFn = GetClipboardText;

        ResetFormForShow();
        ApplyDialogPauseState(true);
        // Clear any stale key state (e.g. Escape stuck pressed from closing the
        // wizard) so the dialog doesn't immediately close on its first frame.
        ImGui::GetIO().ClearInputKeys();
        g_visible.store(true, std::memory_order_release);
    }

    if (!g_visible.load(std::memory_order_acquire)) return;

    if (ThemeLinux::IsDark() != g_styleIsDark)
        SetStyleColors(ThemeLinux::IsDark());

    const float vpW = ImGui::GetIO().DisplaySize.x;
    const float vpH = ImGui::GetIO().DisplaySize.y;

    // Tint the dream scene under the dialog.
    ImGui::GetBackgroundDrawList()->AddRectFilled(
        ImVec2(0.f, 0.f), ImVec2(vpW, vpH),
        ImGui::GetColorU32(Palette().backdrop));

    // Push the dialog font at S(20) so all dialog text renders at the correct
    // size regardless of what FontSizeBase was set to during earlier frames
    // (e.g. ProggyClean 13px added by ImGui on the very first frame).
    if (g_regularUiFont)
        ImGui::PushFont(g_regularUiFont, S(20.f));
    DrawSettingsDialog(vpW, vpH);
    if (g_regularUiFont)
        ImGui::PopFont();
}

bool SettingsDialogVulkan_FeedKey(uint32_t keysym, bool pressed, bool ctrl, bool shift,
                                   const char* utf8)
{
    if (!g_visible.load(std::memory_order_acquire)) return false;
    ImGuiFeedLinuxKey(keysym, pressed, ctrl, shift, utf8);
    return true; // always consume while the dialog is visible
}

void SettingsDialogVulkan_FeedMousePos(int x, int y)
{
    if (!g_visible.load(std::memory_order_acquire)) return;
    ImGui::GetIO().AddMousePosEvent(static_cast<float>(x), static_cast<float>(y));
}

void SettingsDialogVulkan_FeedMouseButton(uint32_t button, bool pressed)
{
    if (!g_visible.load(std::memory_order_acquire)) return;
    int imguiBtn = -1;
    if      (button == 272) imguiBtn = 0; // BTN_LEFT
    else if (button == 273) imguiBtn = 1; // BTN_RIGHT
    else if (button == 274) imguiBtn = 2; // BTN_MIDDLE
    if (imguiBtn >= 0)
        ImGui::GetIO().AddMouseButtonEvent(imguiBtn, pressed);
}

#endif // !WIN32 && !MAC
