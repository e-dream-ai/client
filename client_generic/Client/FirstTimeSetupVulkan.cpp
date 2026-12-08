#if !defined(WIN32) && !defined(MAC)

#include "FirstTimeSetupVulkan.h"
#include "ServerConfig.h"
#include "EDreamClient.h"
#include "PlatformUtils.h"
#include "PlatformUtils_Internal.h"
#include "Player.h"
#include "DialogImageLinux.h"
#include "Settings.h"
#include "storage.h"
#include "ThemeLinux.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>

#include <imgui.h>

#include "ImGuiKeyFeedLinux.h"
#include "KeysHelpImGui.inl"

typedef void (*ShowFirstTimeSetupCallback_t)();
extern void ESSetShowFirstTimeSetupCallback(ShowFirstTimeSetupCallback_t);

namespace {

#ifdef STAGE
constexpr const char* kUrlCreateAccount = "https://stage.infinidream.ai/account";
constexpr const char* kUrlWebRemote     = "https://stage.infinidream.ai/rc";
constexpr const char* kUrlPlaylists     = "https://stage.infinidream.ai/playlists";
#else
constexpr const char* kUrlCreateAccount = "https://alpha.infinidream.ai/account";
constexpr const char* kUrlWebRemote     = "https://alpha.infinidream.ai/rc";
constexpr const char* kUrlPlaylists     = "https://alpha.infinidream.ai/playlists";
#endif

// As StartupWindowController.xib: 720x490 (#870).
// Header 128, then a body of ~294 on the sign-in steps (above the Skip row) and ~326 after.
constexpr float kDesignWinW = 720.f;
constexpr float kDesignWinH = 490.f;
// The closing panel holds the settings' Controls content, taller than the other steps (as on
// Windows and the Mac).
constexpr float kClosingExtraH = 40.f;
constexpr float kLogoDisplay = 96.f;
constexpr float kLogoInset = 24.f; // from the top and left edges
constexpr float kHeaderToBody = 8.f;

constexpr float kEmailStepPanelW  = 571.f;
constexpr float kEmailStepPanelH  = 268.f;
constexpr float kCodeStepPanelW   = 571.f; // as the email step
constexpr float kCodeStepPanelH   = 274.f;
constexpr float kEmailPromptL     = 45.f;
constexpr float kEmailMarginL     = 47.f;
constexpr float kEmailFieldW      = 364.f;
constexpr float kEmailSendBtnW    = 120.f;
constexpr float kEmailCreateAccountW = 300.f;
constexpr float kEmailPromptOffsetY  = 30.f;
constexpr float kEmailRowOffsetY     = 115.f;
constexpr float kEmailErrorOffsetY   = 151.f;
constexpr float kEmailCreateBtnOffsetY = 172.f;
// Code step: the prompt (two lines), then the field and Verify on one centered row, then
// one line for an error, then Start over.
constexpr float kCodeStepTopGap    = 14.f;
constexpr float kCodeInstrOffsetY  = 20.f;
constexpr float kCodePromptToRow   = 12.f;
constexpr float kCodeRowGap        = 32.f;  // field to Verify
constexpr float kCodeVerifyW       = 150.f; // fits "Verifying..." too
constexpr float kCodeErrorGap      = 10.f;  // field to the error
constexpr float kCodeErrorH        = 34.f;  // kept for the error, shown or not
constexpr float kCodeStartOverW    = 120.f;

// The closing panel, as on Windows: the settings' Controls content (the keyboard help, the
// playlist browser and the web remote), then Dream on!.
constexpr float kThanksPanelW      = 667.f;
constexpr float kThanksOuterPad    = 20.f;
constexpr float kThanksColGap      = 20.f;
constexpr float kThanksCellPad     = 6.f;
constexpr float kThanksImgTop      = 10.f;
constexpr float kThanksImgTrail    = 6.f;
constexpr float kThanksTextImgGap  = 12.f;
constexpr float kThanksPlaylistImg = 52.f;
constexpr float kThanksBtnBottom   = 14.f; // gap below the tips buttons, to the end of their part
constexpr float kThanksDreamOnGap  = 24.f; // from the tips row to Dream on!
constexpr float kThanksBottomPad   = 4.f;
constexpr float kThanksOpenRemoteBtnW   = 186.f;
constexpr float kThanksOpenPlaylistBtnW = 224.f;
constexpr float kThanksTipsBtnH    = 28.f;
constexpr float kThanksDreamOnW    = 120.f;
constexpr float kUiTextSize         = 20.f; // design-space baseline; always used as S(kUiTextSize)
constexpr float kThanksCopyFontSize = 17.f; // as on Windows: the keyboard help is a lot of text
constexpr float kThanksBtnFontSize  = kUiTextSize;

static constexpr ImVec4 kMacInputBorderFocus(0.f, 0.478f, 1.f, 1.f);
static constexpr ImVec4 kMacInputBorderIdle(0.74f, 0.74f, 0.76f, 1.f);
static const ImVec4 kMacInputBorderIdleDark = ImVec4(0.36f, 0.36f, 0.38f, 1.f);
static constexpr ImVec4 kErrorText(0.75f, 0.18f, 0.18f, 1.f);
static const ImVec4 kErrorTextDark = ImVec4(1.f, 0.45f, 0.42f, 1.f);
static constexpr ImVec4 kMacAccentBtn(0.f, 0.478f, 1.f, 1.f);
static constexpr ImVec4 kMacAccentBtnHov(0.10f, 0.54f, 1.f, 1.f);
static constexpr ImVec4 kMacAccentBtnAct(0.f, 0.40f, 0.88f, 1.f);
static constexpr ImVec4 kMacAccentBtnBorder(0.f, 0.38f, 0.82f, 1.f);

static float g_uiScale = 1.0f; // refreshed from PlatformUtils_GetUIScale() on each show
static inline float S(float v) { return v * g_uiScale; }

std::atomic<bool> g_showRequested{false};
std::atomic<bool> g_visible{false};
std::atomic<bool> g_fontsLoaded{false};
std::atomic<bool> g_wasPausedBeforeWizard{false};
std::atomic<bool> g_pausedByWizard{false};

ImFont* g_fontBody       = nullptr;
ImFont* g_fontButton     = nullptr;
ImFont* g_fontTitle      = nullptr;
ImFont* g_fontHeadline   = nullptr;
ImFont* g_fontOtp        = nullptr;
ImFont* g_fontThanksCopy = nullptr;
ImFont* g_fontThanksBtn  = nullptr;

std::mutex g_jobMutex;
std::atomic<bool> g_sendBusy{false};
std::atomic<bool> g_sendDone{false};
bool g_sendOk = false;
EDreamClient::SendCodeResult g_sendResult{false, 0, std::string()};

std::atomic<bool> g_validateBusy{false};
std::atomic<bool> g_validateDone{false};
bool g_validateOk = false;
EDreamClient::ValidateCodeResult g_validateResult{
    false, EDreamClient::ValidationFailureReason::None, 0, std::string()};

char g_emailBuf[256] = {};
char g_codeBuf[16]   = {};
char g_errBuf[512]   = {};
int  g_wizardStep    = 0;
int  g_focusedStep   = -1; // step whose text field has been given keyboard focus

bool g_emailFieldBorderActive = false;
bool g_otpFieldBorderActive   = false;

// --- Helpers -----------------------------------------------------------------

/// Colors of the default (accent) button. Pair with PopAccentButtonColors().
static void PushAccentButtonColors()
{
    ImGui::PushStyleColor(ImGuiCol_Text,          ImVec4(1.f, 1.f, 1.f, 1.f));
    ImGui::PushStyleColor(ImGuiCol_Button,        kMacAccentBtn);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, kMacAccentBtnHov);
    ImGui::PushStyleColor(ImGuiCol_ButtonActive,  kMacAccentBtnAct);
    ImGui::PushStyleColor(ImGuiCol_Border,        kMacAccentBtnBorder);
}

static void PopAccentButtonColors()
{
    ImGui::PopStyleColor(5);
}

/// The code step's prompt: names the address the code went to, on a line of its own, so a
/// typo shows. An address wider than maxW (in the current font) ends in "...", to stay on one line.
static std::string CodePromptText(const char* email, float maxW)
{
    std::string line(email);
    if (line.empty())
        return "Enter the 6-digit, one-time code we sent to your email";
    if (ImGui::CalcTextSize(line.c_str()).x > maxW)
    {
        while (!line.empty() && ImGui::CalcTextSize((line + "...").c_str()).x > maxW)
        {
            // Drop one whole UTF-8 character: its continuation bytes, then its lead byte.
            while (line.size() > 1 && (static_cast<unsigned char>(line.back()) & 0xC0) == 0x80)
                line.pop_back();
            line.pop_back();
        }
        line += "...";
    }
    return "Enter the 6-digit, one-time code we sent to\n" + line;
}

/// Return pressed for a panel's default button. Not while keyboard navigation has another
/// control highlighted (Return activates that one), and not on key repeat.
static bool DefaultButtonEnterPressed()
{
    if (ImGui::IsAnyItemFocused()) return false;
    return ImGui::IsKeyPressed(ImGuiKey_Enter, false) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false);
}

static bool IsLikelyEmail(const char* s)
{
    if (!s || !*s) return false;
    const char* at  = std::strchr(s, '@');
    if (!at || at == s) return false;
    const char* dot = std::strchr(at + 1, '.');
    return dot != nullptr && dot > at + 1 && std::strlen(dot) > 1;
}

static int FilterDigitsOnly(ImGuiInputTextCallbackData* data)
{
    constexpr int kMaxDigits = 6;
    if (data->EventFlag == ImGuiInputTextFlags_CallbackCharFilter)
    {
        if (data->EventChar < '0' || data->EventChar > '9') return 1;
        if (data->BufTextLen >= kMaxDigits) return 1;
        return 0;
    }
    if (data->EventFlag == ImGuiInputTextFlags_CallbackEdit)
    {
        int w = 0;
        for (int r = 0; r < data->BufTextLen && data->Buf[r] != '\0'; ++r)
        {
            const char c = data->Buf[r];
            if (c >= '0' && c <= '9')
            {
                data->Buf[w++] = c;
                if (w >= kMaxDigits) break;
            }
        }
        data->Buf[w]    = '\0';
        data->BufTextLen = w;
        data->BufDirty  = true;
        return 0;
    }
    return 0;
}

// The six-box code field (the code step): the hidden text field's cursor and selection, read
// each frame so the boxes can show them, and the cursor position a click on a box asks for,
// held while the button is down so a drag doesn't move it by the hidden text's own layout.
static int g_otpCursor   = 0;
static int g_otpSelStart = 0;
static int g_otpSelEnd   = 0;
static int g_otpClickPos = -1;

static int OtpFieldCallback(ImGuiInputTextCallbackData* data)
{
    if (data->EventFlag != ImGuiInputTextFlags_CallbackAlways)
        return FilterDigitsOnly(data);
    if (g_otpClickPos >= 0)
    {
        const int pos = (std::min)(g_otpClickPos, data->BufTextLen);
        data->CursorPos = data->SelectionStart = data->SelectionEnd = pos;
    }
    g_otpCursor   = data->CursorPos;
    g_otpSelStart = (std::min)(data->SelectionStart, data->SelectionEnd);
    g_otpSelEnd   = (std::max)(data->SelectionStart, data->SelectionEnd);
    return 0;
}

static void StripNonDigits(char* buf, size_t bufSize)
{
    size_t w = 0;
    for (size_t r = 0; buf[r] != '\0' && w + 1 < bufSize; ++r)
        if (buf[r] >= '0' && buf[r] <= '9') buf[w++] = buf[r];
    buf[w] = '\0';
    if (w > 6) buf[6] = '\0';
}

struct AuthDialogContent { const char* title; std::string message; };

static AuthDialogContent BuildSendCodeFailureDialog(const EDreamClient::SendCodeResult& r)
{
    if (r.httpCode >= 400 && r.httpCode < 500)
    {
        std::string msg = "We couldn't send a verification email. Make sure your email address is correct, then try Send code again.";
        if (!r.message.empty()) msg += "\n\n" + r.message;
        return {"Unable to send code", msg};
    }
    if (r.httpCode >= 500)
    {
        std::string msg = "Try again later.";
        if (!r.message.empty()) msg += " " + r.message;
        return {"Server Error", msg};
    }
    return {"Authentication Error",
            r.message.empty() ? "Failed to send verification code." : r.message};
}

// Messages short enough for the one line under the code field: there is no alert on Linux
// to carry more, and the server's own text can be any length.
static AuthDialogContent BuildValidateFailureDialog(const EDreamClient::ValidateCodeResult& r)
{
    if (r.httpCode >= 400 && r.httpCode < 500)
        return {"Invalid Code", "Invalid code. Check for typos, or start over for a new one."};
    if (r.httpCode >= 500)
        return {"Server Error", "Server error. Try again later."};
    return {"Authentication Error", "Can't reach the server. Try again shortly."};
}

// Inline error inside the wizard (no separate modal on Linux — just update g_errBuf).
static void ShowAuthWarning(const AuthDialogContent& content)
{
    std::snprintf(g_errBuf, sizeof g_errBuf, "%s", content.message.c_str());
}

// --- Font loading ------------------------------------------------------------

static std::string FindSystemFont(const char* name)
{
    // Search common Linux font directories in order of likelihood.
    static const char* kDirs[] = {
        "/usr/share/fonts/TTF/",
        "/usr/share/fonts/truetype/",
        "/usr/share/fonts/noto/",
        "/usr/share/fonts/truetype/noto/",
        "/usr/share/fonts/truetype/freefont/",
        "/usr/share/fonts/truetype/liberation/",
        nullptr,
    };
    for (int i = 0; kDirs[i]; ++i)
    {
        std::string path = kDirs[i];
        path += name;
        if (FILE* f = std::fopen(path.c_str(), "rb")) { std::fclose(f); return path; }
    }
    return {};
}

static void LoadWizardFonts()
{
    if (g_fontsLoaded.load(std::memory_order_acquire)) return;

    ImGuiIO& io = ImGui::GetIO();

    // Try Noto Sans (common on modern Linux), then fall back to other sans-serif fonts.
    static const char* kCandidates[] = {
        "NotoSans-Regular.ttf",
        "NotoSans[wdth,wght].ttf",
        "DejaVuSans.ttf",
        "LiberationSans-Regular.ttf",
        "FreeSans.ttf",
        nullptr,
    };
    static const char* kBoldCandidates[] = {
        "NotoSans-Bold.ttf",
        "NotoSans[wdth,wght].ttf",
        "DejaVuSans-Bold.ttf",
        "LiberationSans-Bold.ttf",
        "FreeSansBold.ttf",
        nullptr,
    };

    std::string regular, bold;
    for (int i = 0; kCandidates[i] && regular.empty(); ++i)
        regular = FindSystemFont(kCandidates[i]);
    for (int i = 0; kBoldCandidates[i] && bold.empty(); ++i)
        bold = FindSystemFont(kBoldCandidates[i]);

    ImFontConfig cfg;
    cfg.OversampleH = 2;
    cfg.OversampleV = 1;

    if (!regular.empty())
    {
        g_fontBody       = io.Fonts->AddFontFromFileTTF(regular.c_str(), S(15.f), &cfg);
        g_fontButton     = io.Fonts->AddFontFromFileTTF(regular.c_str(), S(20.f), &cfg);
        g_fontTitle      = io.Fonts->AddFontFromFileTTF(regular.c_str(), S(28.f), &cfg);
        g_fontOtp        = io.Fonts->AddFontFromFileTTF(regular.c_str(), S(36.f), &cfg);
        g_fontThanksCopy = io.Fonts->AddFontFromFileTTF(regular.c_str(), S(kThanksCopyFontSize), &cfg);
    }

    const std::string& headlinePath = bold.empty() ? regular : bold;
    if (!headlinePath.empty())
    {
        g_fontHeadline  = io.Fonts->AddFontFromFileTTF(headlinePath.c_str(), S(32.f), &cfg);
        g_fontThanksBtn = io.Fonts->AddFontFromFileTTF(headlinePath.c_str(), S(kThanksBtnFontSize), &cfg);
    }

    if (g_fontBody) io.FontDefault = g_fontBody;

    g_fontsLoaded.store(true, std::memory_order_release);
}

// --- Style -------------------------------------------------------------------

// Whichever the sheet's colors were last set for; see ApplySheetColors().
static bool g_sheetIsDark = true;

static void ApplySheetColors(bool dark)
{
    g_sheetIsDark = dark;
    ImGuiStyle& s = ImGui::GetStyle();
    if (dark)
        ImGui::StyleColorsDark(&s);
    else
        ImGui::StyleColorsLight(&s);

    ImVec4 text = dark ? ImVec4(0.92f, 0.92f, 0.94f, 1.f) : ImVec4(0.10f, 0.11f, 0.13f, 1.f);
    ImVec4 winBg = dark ? ImVec4(0.15f, 0.15f, 0.16f, 1.f) : ImVec4(0.965f, 0.967f, 0.975f, 1.f);
    // Neutral buttons need a fill that stands out from the sheet; white ones
    // were hard to tell from the background. Primary actions use kMacAccentBtn.
    ImVec4 btn = dark ? ImVec4(0.30f, 0.30f, 0.32f, 1.f) : ImVec4(0.86f, 0.86f, 0.88f, 1.f);
    ImVec4 btnHov = dark ? ImVec4(0.36f, 0.36f, 0.38f, 1.f) : ImVec4(0.81f, 0.81f, 0.83f, 1.f);
    ImVec4 btnAct = dark ? ImVec4(0.24f, 0.24f, 0.26f, 1.f) : ImVec4(0.75f, 0.75f, 0.78f, 1.f);
    ImVec4 borderChrome = dark ? kMacInputBorderIdleDark : kMacInputBorderIdle;

    s.Colors[ImGuiCol_Text]           = text;
    s.Colors[ImGuiCol_TextDisabled]   = dark ? ImVec4(0.58f, 0.58f, 0.60f, 1.f) : ImVec4(0.45f, 0.47f, 0.50f, 1.f);
    s.Colors[ImGuiCol_WindowBg]       = winBg;
    s.Colors[ImGuiCol_ChildBg]        = winBg;
    s.Colors[ImGuiCol_Border]         = borderChrome;
    s.Colors[ImGuiCol_BorderShadow]   = ImVec4(0.f, 0.f, 0.f, 0.f);
    s.Colors[ImGuiCol_FrameBg]        = dark ? ImVec4(0.20f, 0.20f, 0.21f, 1.f) : ImVec4(1.f, 1.f, 1.f, 1.f);
    s.Colors[ImGuiCol_FrameBgHovered] = dark ? ImVec4(0.23f, 0.23f, 0.24f, 1.f) : ImVec4(0.98f, 0.98f, 0.99f, 1.f);
    s.Colors[ImGuiCol_FrameBgActive]  = dark ? ImVec4(0.20f, 0.20f, 0.21f, 1.f) : ImVec4(1.f, 1.f, 1.f, 1.f);
    s.Colors[ImGuiCol_Button]         = btn;
    s.Colors[ImGuiCol_ButtonHovered]  = btnHov;
    s.Colors[ImGuiCol_ButtonActive]   = btnAct;
    s.Colors[ImGuiCol_Header]         = dark ? ImVec4(0.24f, 0.33f, 0.50f, 1.f) : ImVec4(0.86f, 0.89f, 0.97f, 1.f);
    s.Colors[ImGuiCol_ScrollbarBg]    = dark ? ImVec4(0.12f, 0.12f, 0.13f, 0.85f) : ImVec4(0.93f, 0.94f, 0.96f, 0.85f);
    s.Colors[ImGuiCol_NavHighlight]   = ImVec4(0.f, 0.478f, 1.f, 0.55f);
}

static void ApplySheetStyle()
{
    ImGuiStyle& s = ImGui::GetStyle();
    s.WindowRounding  = 8.f;
    s.ChildRounding   = 6.f;
    s.FrameRounding   = 5.f;
    s.PopupRounding   = 6.f;
    s.ScrollbarRounding = 8.f;
    s.GrabRounding    = 4.f;
    s.WindowBorderSize = 1.f;
    s.FrameBorderSize  = 1.f;
    s.WindowPadding   = ImVec2(14.f, 14.f);
    s.ItemSpacing     = ImVec2(10.f, 8.f);
    s.CellPadding     = ImVec2(6.f, 4.f);
    s.FramePadding    = ImVec2(10.f, 8.f);
}

// --- Playback pause management -----------------------------------------------

static void ApplyWizardPauseState(bool visible)
{
    if (visible)
    {
        g_Player().SetFirstRunWizardPlaybackHold(true);
        const bool wasPaused = g_Player().IsPaused();
        g_wasPausedBeforeWizard.store(wasPaused, std::memory_order_release);
        if (!wasPaused)
        {
            g_Player().SetPaused(true, true);
            g_pausedByWizard.store(true, std::memory_order_release);
        }
        else
            g_pausedByWizard.store(false, std::memory_order_release);
        return;
    }
    g_Player().SetFirstRunWizardPlaybackHold(false);
    if (g_pausedByWizard.exchange(false, std::memory_order_acq_rel))
        g_Player().SetPaused(g_wasPausedBeforeWizard.load(std::memory_order_acquire), false);
    g_Player().SetPausedForBuffering(false);
}

// --- Wizard state reset ------------------------------------------------------

static void ResetWizardForShow()
{
    g_wizardStep             = 0;
    g_focusedStep            = -1;
    g_emailFieldBorderActive = false;
    g_otpFieldBorderActive   = false;
    g_codeBuf[0]             = '\0';
    g_errBuf[0]              = '\0';
    std::string existing = g_Settings()->Get("settings.generator.nickname", std::string());
    std::strncpy(g_emailBuf, existing.c_str(), sizeof g_emailBuf - 1);
    g_emailBuf[sizeof g_emailBuf - 1] = '\0';
}

// --- Async worker result polling ---------------------------------------------
// Every frame, also while the wizard is hidden. A result for a wizard that was skipped and
// shown again meanwhile is taken up by the new one: the code was sent, or the user is
// signed in, either way.

static void PollWorkerResults()
{
    if (g_sendDone.exchange(false))
    {
        std::lock_guard<std::mutex> lock(g_jobMutex);
        if (g_sendOk)
        {
            g_wizardStep = 1;
            g_errBuf[0]  = '\0';
        }
        else
        {
            const AuthDialogContent dlg = BuildSendCodeFailureDialog(g_sendResult);
            ShowAuthWarning(dlg);
        }
    }

    if (g_validateDone.exchange(false))
    {
        if (g_validateOk)
        {
            g_Settings()->Set("settings.app.firsttimesetup", true);
            g_Settings()->Storage()->Commit();
            EDreamClient::DidSignIn();
            g_wizardStep = 2;
            g_errBuf[0]  = '\0';
        }
        else
        {
            const AuthDialogContent dlg = BuildValidateFailureDialog(g_validateResult);
            ShowAuthWarning(dlg);
            // The digits stay, to be corrected or deleted, and the field takes the focus
            // back (Return gave it up).
            g_focusedStep = -1;
        }
    }
}

// --- Drawing -----------------------------------------------------------------

static void DrawSkipFooter()
{
    if (g_wizardStep >= 2) return;

    const float skipW  = S(80.f);
    const float padY   = ImGui::GetStyle().WindowPadding.y;
    const float skipH  = S(36.f);
    float y = ImGui::GetWindowHeight() - padY - skipH;
    if (y < 0.f) y = ImGui::GetCursorPosY();
    const float x = ImGui::GetCursorStartPos().x + ImGui::GetContentRegionAvail().x - skipW;
    ImGui::SetCursorPos(ImVec2(x, y));

    if (g_fontButton) ImGui::PushFont(g_fontButton);
    if (ImGui::Button("Skip", ImVec2(skipW, skipH)))
    {
        g_visible.store(false, std::memory_order_release);
        ApplyWizardPauseState(false);
    }
    if (g_fontButton) ImGui::PopFont();
}

static void DrawWizard()
{
    ImGuiIO& io = ImGui::GetIO();
    const ImVec2 display       = io.DisplaySize;
    const ImVec2 dialogPadding = ImGui::GetStyle().WindowPadding;

    const ImVec2 panelSize((std::min)(S(kDesignWinW), display.x),
                           (std::min)(S(kDesignWinH + (g_wizardStep >= 2 ? kClosingExtraH : 0.f)), display.y));
    float panelX = (display.x - panelSize.x) * 0.5f;
    float panelY = (display.y - panelSize.y) * 0.5f;
    panelX = (std::max)(0.f, panelX);
    panelY = (std::max)(0.f, panelY);

    ImGui::SetNextWindowPos(ImVec2(0.f, 0.f), ImGuiCond_Always);
    ImGui::SetNextWindowSize(display, ImGuiCond_Always);
    ImGuiWindowFlags hostFlags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                                 ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoMove |
                                 ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse;

    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.f, 0.f));
    ImVec4 sheetBg = ImGui::GetStyle().Colors[ImGuiCol_ChildBg];
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.f, 0.f, 0.f, 0.35f));
    ImGui::Begin("##FirstTimeOverlayHost", nullptr, hostFlags);

    ImGui::SetCursorPos(ImVec2(panelX, panelY));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, dialogPadding);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, sheetBg);
    ImGui::BeginChild("Welcome to Infinidream", panelSize, true, ImGuiWindowFlags_NoScrollbar);

    // Header
    {
        const float logoSz   = S(kLogoDisplay);
        const float hdrH     = S(kLogoInset) + logoSz + S(kHeaderToBody);
        const float winInnerW = ImGui::GetWindowWidth();

        const ImTextureID logo = DialogImage("logo.png", logoSz);
        if (logo != ImTextureID_Invalid)
        {
            ImGui::SetCursorPos(ImVec2(S(kLogoInset), S(kLogoInset)));
            ImGui::Image(logo, ImVec2(logoSz, logoSz));
        }

        if (g_fontHeadline) ImGui::PushFont(g_fontHeadline);
        const char* headline = "Welcome to Infinidream";
        const ImVec2 ts = ImGui::CalcTextSize(headline);
        ImGui::SetCursorPos(ImVec2((winInnerW - ts.x) * 0.5f, S(kLogoInset) + (logoSz - ts.y) * 0.5f));
        ImGui::TextUnformatted(headline);
        if (g_fontHeadline) ImGui::PopFont();

        ImGui::SetCursorPos(ImVec2(0.f, hdrH));
    }

    const ImGuiStyle& sheetSt = ImGui::GetStyle();
    const float skipReserve = (g_wizardStep < 2)
                                  ? (sheetSt.WindowPadding.y + S(36.f) + S(4.f))
                                  : (sheetSt.WindowPadding.y + S(8.f));
    float bodyH = ImGui::GetContentRegionAvail().y - skipReserve;
    if (bodyH < 1.f) bodyH = 1.f;

    ImGuiWindowFlags bodyChildFlags =
        ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse;
    ImGui::BeginChild("body", ImVec2(0, bodyH), ImGuiChildFlags_None, bodyChildFlags);

    // ---- Step 0: Email -------------------------------------------------------
    if (g_wizardStep == 0)
    {
        g_otpFieldBorderActive = false;
        const ImVec2 bodyAvail = ImGui::GetContentRegionAvail();
        ImGui::Dummy(ImVec2(0.f, S(20.f)));
        float stepPadX = (bodyAvail.x - S(kEmailStepPanelW)) * 0.5f;
        if (stepPadX > 0.f) ImGui::SetCursorPosX(ImGui::GetCursorPosX() + stepPadX);
        ImGui::BeginChild("emailStep", ImVec2(S(kEmailStepPanelW), S(kEmailStepPanelH)),
                          ImGuiChildFlags_None,
                          ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoBackground);

        ImGui::SetCursorPos(ImVec2(S(kEmailPromptL), S(kEmailPromptOffsetY)));
        if (g_fontTitle) ImGui::PushFont(g_fontTitle);
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + S(473.f));
        ImGui::TextUnformatted("Enter your email to sign in:");
        ImGui::PopTextWrapPos();
        if (g_fontTitle) ImGui::PopFont();

        ImGui::SetCursorPos(ImVec2(S(kEmailMarginL), S(kEmailRowOffsetY)));
        // y-padding chosen so height = S(20 font) + 2*S(8) = S(36), matching button height
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(S(10.f), S(8.f)));
        if (g_fontButton) ImGui::PushFont(g_fontButton);
        ImGui::PushItemWidth(S(kEmailFieldW));
        bool emailEnter = false;
        {
            ImGui::PushStyleColor(ImGuiCol_Border,
                                  g_emailFieldBorderActive ? kMacInputBorderFocus
                                  : g_sheetIsDark            ? kMacInputBorderIdleDark
                                                             : kMacInputBorderIdle);
            if (g_focusedStep != 0)
            {
                ImGui::SetKeyboardFocusHere();
                g_focusedStep = 0;
            }
            emailEnter = ImGui::InputTextWithHint("##email", "your@email.com", g_emailBuf, sizeof g_emailBuf,
                                                  ImGuiInputTextFlags_EnterReturnsTrue);
            ImGui::PopStyleColor();
            g_emailFieldBorderActive = ImGui::IsItemActive() || ImGui::IsItemFocused();
        }
        ImGui::PopItemWidth();
        if (g_fontButton) ImGui::PopFont();
        ImGui::PopStyleVar();
        ImGui::SameLine(0.f, S(10.f));

        const bool busy = g_sendBusy.load(std::memory_order_acquire);
        const char* sendBtnText = busy ? "Sending..." : "Send code";
        const float sendBtnH    = S(36.f);
        ImVec2 sendBtnMin = ImGui::GetCursorScreenPos();

        // Accent (default) button once the field holds a valid email, as on macOS; a plain,
        // disabled one until then.
        const bool canSend = busy || IsLikelyEmail(g_emailBuf);
        if (canSend) PushAccentButtonColors();
        else         ImGui::BeginDisabled();
        const bool clicked = ImGui::Button("##send_code_btn", ImVec2(S(kEmailSendBtnW), sendBtnH));
        const ImU32 sendBtnTextCol = ImGui::GetColorU32(ImGuiCol_Text);
        if (canSend) PopAccentButtonColors();
        else         ImGui::EndDisabled();

        if (!busy && (clicked || emailEnter))
        {
            const size_t elen = std::strlen(g_emailBuf);
            if (elen == 0)
                std::snprintf(g_errBuf, sizeof g_errBuf, "Please enter your email address");
            else if (!IsLikelyEmail(g_emailBuf))
                std::snprintf(g_errBuf, sizeof g_errBuf, "Please enter a valid email address");
            else
            {
                g_errBuf[0] = '\0';
                g_Settings()->Set("settings.generator.nickname", std::string(g_emailBuf));
                g_Settings()->Storage()->Commit();
                g_sendBusy.store(true, std::memory_order_release);
                std::thread([]() {
                    EDreamClient::SendCodeResult result = EDreamClient::SendCode();
                    {
                        std::lock_guard<std::mutex> lock(g_jobMutex);
                        g_sendOk     = result.success;
                        g_sendResult = std::move(result);
                    }
                    g_sendDone.store(true, std::memory_order_release);
                    g_sendBusy.store(false, std::memory_order_release);
                }).detach();
            }
        }

        if (g_errBuf[0] != '\0')
        {
            ImGui::SetCursorPos(ImVec2(S(kEmailPromptL), S(kEmailErrorOffsetY)));
            if (g_fontButton) ImGui::PushFont(g_fontButton);
            ImGui::TextColored(g_sheetIsDark ? kErrorTextDark : kErrorText, "%s", g_errBuf);
            if (g_fontButton) ImGui::PopFont();
        }
        // Draw button label centered (button uses "##" id to hide ImGui's label)
        {
            ImFont* btnFnt    = g_fontButton ? g_fontButton : ImGui::GetFont();
            const float btnFntSz = g_fontButton ? S(20.f) : ImGui::GetFontSize();
            const ImVec2 ts = btnFnt->CalcTextSizeA(btnFntSz, FLT_MAX, 0.f, sendBtnText);
            const ImVec2 textPos(sendBtnMin.x + (S(kEmailSendBtnW) - ts.x) * 0.5f,
                                 sendBtnMin.y + (sendBtnH - ts.y) * 0.5f);
            ImGui::GetWindowDrawList()->AddText(btnFnt, btnFntSz, textPos, sendBtnTextCol, sendBtnText);
        }

        ImGui::SetCursorPos(ImVec2((S(kEmailStepPanelW) - S(kEmailCreateAccountW)) * 0.5f,
                                   S(kEmailCreateBtnOffsetY)));
        if (g_fontButton) ImGui::PushFont(g_fontButton);
        if (ImGui::Button("Need an account? Create one", ImVec2(S(kEmailCreateAccountW), S(36.f))))
            PlatformUtils::OpenURLExternally(kUrlCreateAccount);
        if (g_fontButton) ImGui::PopFont();

        ImGui::EndChild(); // emailStep
    }
    // ---- Step 1: OTP --------------------------------------------------------
    else if (g_wizardStep == 1)
    {
        // Laid out like the email step: the field and its default button on one row, then
        // the error (if any), then the way back.
        g_emailFieldBorderActive = false;
        const ImVec2 bodyAvail = ImGui::GetContentRegionAvail();
        ImGui::Dummy(ImVec2(0.f, S(kCodeStepTopGap)));
        float stepPadX = (bodyAvail.x - S(kCodeStepPanelW)) * 0.5f;
        if (stepPadX > 0.f) ImGui::SetCursorPosX(ImGui::GetCursorPosX() + stepPadX);
        ImGui::BeginChild("codeStep", ImVec2(S(kCodeStepPanelW), S(kCodeStepPanelH)),
                          ImGuiChildFlags_None,
                          ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoBackground);

        ImGui::SetCursorPos(ImVec2(S(kEmailPromptL), S(kCodeInstrOffsetY)));
        if (g_fontTitle) ImGui::PushFont(g_fontTitle);
        ImGui::TextUnformatted(CodePromptText(g_emailBuf, S(kCodeStepPanelW) - 2.f * S(kEmailPromptL)).c_str());
        if (g_fontTitle) ImGui::PopFont();
        const float rowY = ImGui::GetCursorPosY() + S(kCodePromptToRow);

        const bool busy      = g_validateBusy.load(std::memory_order_acquire);
        const bool canVerify = std::strlen(g_codeBuf) == 6 && !busy;

        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(S(10.f), S(10.f)));
        if (g_fontOtp) ImGui::PushFont(g_fontOtp);

        // Six boxes, one per digit, as on macOS (CodeStepViewController's OTPCodeField) and
        // Windows. An ordinary text field, drawn invisible, lies over them and takes the
        // typing, pasting and focus; the boxes show its digits.
        constexpr int kOtpDigits = 6;
        const float otpBoxW   = ImGui::CalcTextSize("0").x + S(20.f);
        const float otpBoxGap = S(8.f);
        const float otpInputW = kOtpDigits * otpBoxW + (kOtpDigits - 1) * otpBoxGap;
        const float otpInputH = ImGui::GetFrameHeight();
        const float rowX = (S(kCodeStepPanelW) - (otpInputW + S(kCodeRowGap) + S(kCodeVerifyW))) * 0.5f;
        ImGui::SetCursorPos(ImVec2(rowX, rowY));
        ImGui::PushItemWidth(otpInputW);
        bool otpEnter = false;
        {
            const ImU32 boxFill = ImGui::GetColorU32(ImGuiCol_FrameBg);
            const ImU32 boxBorderIdle =
                ImGui::ColorConvertFloat4ToU32(g_sheetIsDark ? kMacInputBorderIdleDark : kMacInputBorderIdle);
            const ImU32 boxBorderFocus = ImGui::ColorConvertFloat4ToU32(kMacInputBorderFocus);
            const ImU32 digitCol = ImGui::GetColorU32(ImGuiCol_Text);
            const ImU32 selectionFill = ImGui::ColorConvertFloat4ToU32(
                ImVec4(kMacInputBorderFocus.x, kMacInputBorderFocus.y, kMacInputBorderFocus.z, 0.35f));
            const int typed = static_cast<int>((std::min)(std::strlen(g_codeBuf), static_cast<size_t>(kOtpDigits)));
            const float pitch = otpBoxW + otpBoxGap;

            // A click on the boxes puts the cursor at the nearest boundary between digits: the
            // left half of a box before its digit, the right half after it. Held while the
            // button is down, so a drag doesn't move it by the hidden text's own layout.
            const ImVec2 fieldMin = ImGui::GetCursorScreenPos();
            const ImVec2 mouse = ImGui::GetIO().MousePos;
            const bool overField = mouse.x >= fieldMin.x && mouse.x < fieldMin.x + otpInputW &&
                                   mouse.y >= fieldMin.y && mouse.y < fieldMin.y + otpInputH;
            if (ImGui::IsMouseClicked(ImGuiMouseButton_Left) && overField && ImGui::IsWindowHovered())
            {
                const int pos = static_cast<int>(std::floor((mouse.x - fieldMin.x + otpBoxGap * 0.5f) / pitch + 0.5f));
                g_otpClickPos = (std::max)(0, (std::min)(pos, typed));
            }
            else if (!ImGui::IsMouseDown(ImGuiMouseButton_Left))
                g_otpClickPos = -1;

            // The text field itself is invisible, including the outline keyboard focus draws.
            const ImVec4 clear(0.f, 0.f, 0.f, 0.f);
            for (ImGuiCol c : {ImGuiCol_FrameBg, ImGuiCol_FrameBgHovered, ImGuiCol_FrameBgActive, ImGuiCol_Border,
                               ImGuiCol_Text, ImGuiCol_TextSelectedBg, ImGuiCol_InputTextCursor, ImGuiCol_NavCursor})
                ImGui::PushStyleColor(c, clear);
            if (g_focusedStep != 1)
            {
                ImGui::SetKeyboardFocusHere();
                g_focusedStep = 1;
            }
            // CallbackAlways reads and sets the cursor (OtpFieldCallback).
            otpEnter = ImGui::InputTextWithHint("##otp", "", g_codeBuf, sizeof g_codeBuf,
                                                ImGuiInputTextFlags_CallbackCharFilter |
                                                    ImGuiInputTextFlags_CallbackEdit |
                                                    ImGuiInputTextFlags_CallbackAlways |
                                                    ImGuiInputTextFlags_EnterReturnsTrue,
                                                OtpFieldCallback);
            ImGui::PopStyleColor(8);
            g_otpFieldBorderActive = ImGui::IsItemActive();

            // The boxes, showing the field's digits, cursor and selection. The box the cursor is
            // in is outlined in the accent color: the box of the digit after the cursor, or the
            // last box once all six are in.
            ImDrawList* dl = ImGui::GetWindowDrawList();
            // Again: typing in the field may have changed it.
            const int shown = static_cast<int>((std::min)(std::strlen(g_codeBuf), static_cast<size_t>(kOtpDigits)));
            const int cursor = g_otpFieldBorderActive ? (std::min)(g_otpCursor, shown) : shown;
            const bool hasSelection = g_otpFieldBorderActive && g_otpSelEnd > g_otpSelStart;
            const int cursorBox = (std::min)(cursor, kOtpDigits - 1);
            const float rounding = S(6.f);
            const float caretH = ImGui::GetFontSize();
            const bool caretOn = g_otpFieldBorderActive && !hasSelection && std::fmod(ImGui::GetTime(), 1.0) < 0.5;
            for (int i = 0; i < kOtpDigits; i++)
            {
                const ImVec2 boxMin(fieldMin.x + i * pitch, fieldMin.y);
                const ImVec2 boxMax(boxMin.x + otpBoxW, boxMin.y + otpInputH);
                const bool isCurrent = g_otpFieldBorderActive && !hasSelection && i == cursorBox;
                const bool selected = hasSelection && i >= g_otpSelStart && i < g_otpSelEnd;
                dl->AddRectFilled(boxMin, boxMax, selected ? selectionFill : boxFill, rounding);
                dl->AddRect(boxMin, boxMax, isCurrent ? boxBorderFocus : boxBorderIdle, rounding, 0,
                            isCurrent ? S(2.f) : S(1.f));

                float digitLeft = boxMin.x + otpBoxW * 0.5f;
                float digitRight = digitLeft;
                if (i < shown)
                {
                    const char* digit = g_codeBuf + i;
                    const ImVec2 ds = ImGui::CalcTextSize(digit, digit + 1);
                    digitLeft = boxMin.x + (otpBoxW - ds.x) * 0.5f;
                    digitRight = digitLeft + ds.x;
                    dl->AddText(ImVec2(digitLeft, boxMin.y + (otpInputH - ds.y) * 0.5f), digitCol, digit, digit + 1);
                }
                if (caretOn && i == cursorBox)
                {
                    // Before the box's digit; in the middle of an empty box; after the last
                    // digit once all six are in.
                    const float cx = (cursor == kOtpDigits) ? digitRight + S(2.f)
                                     : (i < shown)          ? digitLeft - S(2.f)
                                                            : digitLeft;
                    dl->AddLine(ImVec2(cx, boxMin.y + (otpInputH - caretH) * 0.5f),
                                ImVec2(cx, boxMin.y + (otpInputH + caretH) * 0.5f), digitCol, S(1.5f));
                }
            }
        }
        if (g_fontOtp) ImGui::PopFont();
        ImGui::PopStyleVar();
        ImGui::PopItemWidth();
        StripNonDigits(g_codeBuf, sizeof g_codeBuf);

        // Verify: beside the field, centered on it. The label changes while verifying;
        // the "###" id keeps it the same button.
        ImGui::SetCursorPos(ImVec2(rowX + otpInputW + S(kCodeRowGap),
                                   rowY + (otpInputH - S(36.f)) * 0.5f));
        if (!canVerify) ImGui::BeginDisabled();
        if (g_fontButton) ImGui::PushFont(g_fontButton);
        PushAccentButtonColors();
        const bool verifyClicked =
            ImGui::Button(busy ? "Verifying...###verify" : "Verify code###verify",
                          ImVec2(S(kCodeVerifyW), S(36.f)));
        PopAccentButtonColors();
        if (g_fontButton) ImGui::PopFont();
        if (!canVerify) ImGui::EndDisabled();

        if ((verifyClicked || otpEnter) && canVerify)
        {
            g_errBuf[0] = '\0';
            std::string codeCopy(g_codeBuf);
            g_validateBusy.store(true, std::memory_order_release);
            std::thread([code = std::move(codeCopy)]() {
                EDreamClient::ValidateCodeResult result = EDreamClient::ValidateCodeDetailed(code);
                g_validateOk     = result.success;
                g_validateResult = std::move(result);
                g_validateDone.store(true, std::memory_order_release);
                g_validateBusy.store(false, std::memory_order_release);
            }).detach();
        }

        // One line for the error, centered under the row. Start over keeps its place.
        const float errY = rowY + otpInputH + S(kCodeErrorGap);
        const float startOverY = errY + S(kCodeErrorH);
        if (g_errBuf[0] != '\0')
        {
            if (g_fontButton) ImGui::PushFont(g_fontButton);
            const float errW = ImGui::CalcTextSize(g_errBuf).x;
            ImGui::SetCursorPos(ImVec2((std::max)(0.f, (S(kCodeStepPanelW) - errW) * 0.5f), errY));
            ImGui::TextColored(g_sheetIsDark ? kErrorTextDark : kErrorText, "%s", g_errBuf);
            if (g_fontButton) ImGui::PopFont();
        }

        // Back to the email step, for another address or a new code.
        ImGui::SetCursorPos(ImVec2((S(kCodeStepPanelW) - S(kCodeStartOverW)) * 0.5f, startOverY));
        if (g_fontButton) ImGui::PushFont(g_fontButton);
        if (ImGui::Button("Start over", ImVec2(S(kCodeStartOverW), S(36.f))))
        {
            g_wizardStep = 0;
            g_codeBuf[0] = '\0';
            g_errBuf[0]  = '\0';
        }
        if (g_fontButton) ImGui::PopFont();

        ImGui::EndChild(); // codeStep
    }
    // ---- Step 2: Signed in: the closing panel -------------------------------
    // What the settings' Controls tab shows, as on Windows and the Mac: the keyboard help on
    // the left, the playlist browser top right and the web remote below it; then Dream on!.
    else
    {
        g_emailFieldBorderActive = false;
        g_otpFieldBorderActive   = false;

        const ImVec2 bodyAvail = ImGui::GetContentRegionAvail();
        const float panelW     = bodyAvail.x < S(kThanksPanelW) ? bodyAvail.x : S(kThanksPanelW);
        const float centerPad  = (bodyAvail.x - panelW) * 0.5f;

        const float innerW = panelW - 2.f * S(kThanksOuterPad);
        const float colW   = (innerW - S(kThanksColGap)) * 0.5f;
        const float leftX  = S(kThanksOuterPad);
        const float rightX = leftX + colW + S(kThanksColGap);
        const float sectionGap = S(8.f); // between the right column's two parts and the line between them
        const ImU32 sepU32 = ImGui::ColorConvertFloat4ToU32(ImGui::GetStyle().Colors[ImGuiCol_Border]);
        const ImGuiWindowFlags panelFlags = ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollbar |
                                            ImGuiWindowFlags_NoScrollWithMouse;
        // DialogImage picks a mip no smaller than the size given in both directions, so pass
        // each picture's shorter side.
        const ImTextureID arrowsTex    = DialogImage("keys-arrows.png", S(84.f));
        const ImTextureID speedTex     = DialogImage("keys-speed.png", S(48.f));
        const ImTextureID playlistIcon = DialogImage("play-playlist.png", S(kThanksPlaylistImg));
        const bool showPlaylistImg = playlistIcon != ImTextureID_Invalid;

        const char* const kPlaylistCopy = ControlsHelp::kPlaylistText;
        const char* const kRemoteCopy = ControlsHelp::kRemoteText;
        const float keysW = colW - 2.f * S(kThanksCellPad);
        const float remoteWrapW = colW - 2.f * S(kThanksCellPad);
        const float playlistWrapW = showPlaylistImg
                                        ? colW - S(kThanksCellPad) - S(kThanksTextImgGap) - S(kThanksPlaylistImg) - S(kThanksImgTrail)
                                        : remoteWrapW;

        // Measure: each column is as tall as its content, and both as tall as the taller.
        if (g_fontThanksCopy) ImGui::PushFont(g_fontThanksCopy);
        const float keysH = DrawKeysHelp(nullptr, ImVec2(0.f, 0.f), keysW, g_uiScale, arrowsTex, speedTex, false);
        const float playlistTextH = ImGui::CalcTextSize(kPlaylistCopy, nullptr, false, playlistWrapW).y;
        const float remoteTextH   = ImGui::CalcTextSize(kRemoteCopy, nullptr, false, remoteWrapW).y;
        if (g_fontThanksCopy) ImGui::PopFont();
        float playlistContentH = S(kThanksCellPad) + playlistTextH;
        if (showPlaylistImg)
            playlistContentH = (std::max)(playlistContentH, S(kThanksImgTop) + S(kThanksPlaylistImg));
        const float textToButton = S(12.f);
        const float playlistBtnY = playlistContentH + textToButton;
        const float playlistH    = playlistBtnY + S(kThanksTipsBtnH) + S(kThanksBtnBottom);
        const float remoteMinH   = S(kThanksCellPad) + remoteTextH + textToButton + S(kThanksTipsBtnH) +
                                   S(kThanksBtnBottom);
        const float columnH = (std::max)(2.f * S(kThanksCellPad) + keysH,
                                         playlistH + 2.f * sectionGap + 1.f + remoteMinH);

        const float panelH = columnH + S(kThanksDreamOnGap) + S(kThanksTipsBtnH) + S(kThanksBottomPad);
        const float topPad = (bodyAvail.y - panelH) * 0.5f;
        if (topPad > 0.f) ImGui::Dummy(ImVec2(0.f, topPad));
        if (centerPad > 0.f) ImGui::SetCursorPosX(ImGui::GetCursorPosX() + centerPad);

        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.f, 0.f));
        ImGui::BeginChild("tipsPanel", ImVec2(panelW, panelH), ImGuiChildFlags_None, panelFlags);
        ImDrawList*  panelDl  = ImGui::GetWindowDrawList();
        const ImVec2 panelPos = ImGui::GetWindowPos();

        // A button of the right column, centred in it at y.
        const auto tipButton = [&](const char* label, float w, float y) {
            ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(S(8.f), S(3.f)));
            if (g_fontThanksBtn) ImGui::PushFont(g_fontThanksBtn);
            ImGui::SetCursorPos(ImVec2(rightX + (colW - S(w)) * 0.5f, y));
            const bool clicked = ImGui::Button(label, ImVec2(S(w), S(kThanksTipsBtnH)));
            if (g_fontThanksBtn) ImGui::PopFont();
            ImGui::PopStyleVar();
            return clicked;
        };

        if (g_fontThanksCopy) ImGui::PushFont(g_fontThanksCopy);

        // Left: the keyboard help.
        DrawKeysHelp(panelDl, ImVec2(panelPos.x + leftX + S(kThanksCellPad), panelPos.y + S(kThanksCellPad)),
                     keysW, g_uiScale, arrowsTex, speedTex);

        // Right, top: the playlist browser, its picture beside the text.
        ImGui::SetCursorPos(ImVec2(rightX + S(kThanksCellPad), S(kThanksCellPad)));
        ImGui::PushTextWrapPos(rightX + S(kThanksCellPad) + playlistWrapW);
        ImGui::TextWrapped("%s", kPlaylistCopy);
        ImGui::PopTextWrapPos();
        if (showPlaylistImg)
        {
            const ImVec2 imgMin(panelPos.x + rightX + colW - S(kThanksImgTrail) - S(kThanksPlaylistImg),
                                panelPos.y + S(kThanksImgTop));
            panelDl->AddImage(playlistIcon, imgMin,
                              ImVec2(imgMin.x + S(kThanksPlaylistImg), imgMin.y + S(kThanksPlaylistImg)));
        }

        // Right, below a line: the web remote, its button at the bottom of the column.
        const float lineY   = playlistH + sectionGap;
        const float remoteY = lineY + 1.f + sectionGap;
        ImGui::SetCursorPos(ImVec2(rightX + S(kThanksCellPad), remoteY + S(kThanksCellPad)));
        ImGui::PushTextWrapPos(rightX + S(kThanksCellPad) + remoteWrapW);
        ImGui::TextWrapped("%s", kRemoteCopy);
        ImGui::PopTextWrapPos();

        if (g_fontThanksCopy) ImGui::PopFont();

        if (tipButton(ControlsHelp::kPlaylistButton, kThanksOpenPlaylistBtnW, playlistBtnY))
            PlatformUtils::OpenURLExternally(kUrlPlaylists);
        if (tipButton(ControlsHelp::kRemoteButton, kThanksOpenRemoteBtnW, columnH - S(kThanksBtnBottom) - S(kThanksTipsBtnH)))
            PlatformUtils::OpenURLExternally(kUrlWebRemote);

        // The lines: between the columns, and across the right one.
        const float vSepX = panelPos.x + leftX + colW + S(kThanksColGap) * 0.5f;
        panelDl->AddRectFilled(ImVec2(vSepX, panelPos.y), ImVec2(vSepX + 1.f, panelPos.y + columnH), sepU32);
        panelDl->AddRectFilled(ImVec2(panelPos.x + rightX, panelPos.y + lineY),
                               ImVec2(panelPos.x + rightX + colW, panelPos.y + lineY + 1.f), sepU32);

        // Dream on!: the default (accent) button; Return triggers it. Closes the wizard.
        ImGui::SetCursorPos(ImVec2((panelW - S(kThanksDreamOnW)) * 0.5f, columnH + S(kThanksDreamOnGap)));
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(S(8.f), S(3.f)));
        PushAccentButtonColors();
        if (g_fontThanksBtn) ImGui::PushFont(g_fontThanksBtn);
        const bool dreamOn = ImGui::Button("Dream on!", ImVec2(S(kThanksDreamOnW), S(kThanksTipsBtnH)));
        if (g_fontThanksBtn) ImGui::PopFont();
        PopAccentButtonColors();
        ImGui::PopStyleVar();
        if (dreamOn || DefaultButtonEnterPressed())
        {
            g_visible.store(false, std::memory_order_release);
            ApplyWizardPauseState(false);
        }

        ImGui::EndChild(); // tipsPanel
        ImGui::PopStyleVar(); // WindowPadding 0,0
    }

    ImGui::EndChild(); // body
    DrawSkipFooter();
    ImGui::EndChild(); // "Welcome to Infinidream"
    ImGui::PopStyleColor(); // sheetBg
    ImGui::PopStyleVar();   // dialog padding
    ImGui::End();
    ImGui::PopStyleColor(); // host bg
    ImGui::PopStyleVar();   // host padding
}

// --- Clipboard (used by ImGui for Ctrl+V paste) ------------------------------

static const char* GetClipboardText(void*)
{
    static std::string s_clipboardBuf;
    s_clipboardBuf.clear();

    // Native Wayland clipboard first; the tools below are often not installed.
    s_clipboardBuf = PlatformUtils_ReadClipboard();
    while (!s_clipboardBuf.empty() && (s_clipboardBuf.back() == '\n' || s_clipboardBuf.back() == '\r'))
        s_clipboardBuf.pop_back();
    if (!s_clipboardBuf.empty())
        return s_clipboardBuf.c_str();

    // Try wl-paste first (native Wayland), then fall back to X11 tools.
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
            s_clipboardBuf += buf;

        pclose(fp);

        if (!s_clipboardBuf.empty())
            return s_clipboardBuf.c_str();
    }

    return s_clipboardBuf.c_str();
}

// --- Callback registered with EDreamClient -----------------------------------

static void OnFirstTimeSetupRequested()
{
    g_showRequested.store(true, std::memory_order_release);
    g_Player().SetFirstRunWizardPlaybackHold(true);
}

} // namespace

// --- Public API --------------------------------------------------------------

void FirstTimeSetupVulkan_Register()
{
    ESSetShowFirstTimeSetupCallback(OnFirstTimeSetupRequested);
}

bool FirstTimeSetupVulkan_IsWizardVisible()
{
    return g_visible.load(std::memory_order_acquire);
}

bool FirstTimeSetupVulkan_HasPendingOrVisible()
{
    return g_showRequested.load(std::memory_order_acquire) ||
           g_visible.load(std::memory_order_acquire);
}

void FirstTimeSetupVulkan_DrawIfNeeded()
{
    if (g_showRequested.load(std::memory_order_acquire))
    {
        g_showRequested.store(false, std::memory_order_release);

        g_uiScale = PlatformUtils_GetUIScale();
        // Shrink to fit: a card larger than the window was clamped to it with
        // its contents spilling out, putting the skip footer over the email field.
        const ImVec2 display = ImGui::GetIO().DisplaySize;
        if (display.x > 0.f && display.y > 0.f)
            g_uiScale = (std::min)(g_uiScale, (std::min)(display.x / kDesignWinW, display.y / (kDesignWinH + kClosingExtraH)));

        // Load wizard fonts into the shared atlas on first show.
        // ImGui_ImplVulkan_NewFrame() handles re-uploading the atlas automatically.
        LoadWizardFonts();

        // Save current style and apply wizard sheet style.
        // (Restored in the same call via PushStyleVar/Color inside DrawWizard.)
        // Start from ImGui's own sizes each time: ScaleAllSizes multiplies what is there, so
        // without this the padding grew by the UI scale on every open, and the settings dialog's
        // (padding, spacing) carried over into this one. Font sizing is kept.
        {
            ImGuiStyle& style = ImGui::GetStyle();
            ImGuiStyle fresh;
            fresh.FontSizeBase = style.FontSizeBase;
            fresh.FontScaleMain = style.FontScaleMain;
            fresh.FontScaleDpi = style.FontScaleDpi;
            style = fresh;
        }
        ApplySheetColors(ThemeLinux::IsDark());
        ApplySheetStyle();
        ImGui::GetStyle().ScaleAllSizes(g_uiScale);

        g_visible.store(true, std::memory_order_release);
        ResetWizardForShow();
        ApplyWizardPauseState(true);

        // Enable keyboard navigation for text fields.
        ImGui::GetIO().ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;

        // Wire up clipboard so Ctrl+V paste works via wl-paste / xclip / xsel.
        ImGui::GetIO().GetClipboardTextFn = GetClipboardText;
    }

    // Whether or not the wizard is showing: a code that is validated after Skip still signs
    // in. It used to be polled only while the wizard showed, so such a sign-in stored the
    // session but never called DidSignIn() (code review L23).
    PollWorkerResults();

    if (!g_visible.load(std::memory_order_acquire)) return;

    if (ThemeLinux::IsDark() != g_sheetIsDark)
        ApplySheetColors(ThemeLinux::IsDark());

    DrawWizard();
}

bool FirstTimeSetupVulkan_FeedKey(uint32_t keysym, bool pressed, bool ctrl, bool shift,
                                   const char* utf8)
{
    if (!g_visible.load(std::memory_order_acquire)) return false;
    ImGuiFeedLinuxKey(keysym, pressed, ctrl, shift, utf8);
    return true; // always consume while wizard is visible
}

void FirstTimeSetupVulkan_FeedMousePos(int x, int y)
{
    if (!g_visible.load(std::memory_order_acquire)) return;
    ImGui::GetIO().AddMousePosEvent(static_cast<float>(x), static_cast<float>(y));
}

void FirstTimeSetupVulkan_FeedMouseButton(uint32_t button, bool pressed)
{
    if (!g_visible.load(std::memory_order_acquire)) return;
    // Wayland BTN_LEFT=272, BTN_RIGHT=273, BTN_MIDDLE=274
    int imguiBtn = -1;
    if (button == 272) imguiBtn = 0;      // left
    else if (button == 273) imguiBtn = 1; // right
    else if (button == 274) imguiBtn = 2; // middle
    if (imguiBtn >= 0)
        ImGui::GetIO().AddMouseButtonEvent(imguiBtn, pressed);
}

#endif // !WIN32 && !MAC
