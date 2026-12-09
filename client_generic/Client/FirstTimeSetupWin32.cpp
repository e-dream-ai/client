#ifdef WIN32

#include "ServerConfig.h"
#include "FirstTimeSetupWin32.h"
#include "Log.h"

#include "PlatformUtils.h"

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <objbase.h>
#include <wincodec.h>

#include <imgui.h>
#include <imgui_impl_dx11.h>
#include <imgui_impl_win32.h>

#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "windowscodecs.lib")

// ImGui 1.91+ leaves this out of imgui_impl_win32.h (#if 0) to avoid pulling Win32 types into the header.
extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

#include "../DisplayOutput/D3D11/DisplayDX11.h"
#include "ContentDownloader.h"
#include "EDreamClient.h"
#include "Player.h"
#include "Settings.h"
#include "storage.h"
#include "ThemeWin32.h"

typedef void (*ShowFirstTimeSetupCallback_t)();
extern void ESSetShowFirstTimeSetupCallback(ShowFirstTimeSetupCallback_t);

namespace {

#ifdef STAGE
constexpr const char* kUrlCreateAccount = "https://stage.infinidream.ai/account";
constexpr const char* kUrlWebRemote = "https://stage.infinidream.ai/rc";
constexpr const char* kUrlPlaylists = "https://stage.infinidream.ai/playlists";
#else
constexpr const char* kUrlCreateAccount = "https://alpha.infinidream.ai/account";
constexpr const char* kUrlWebRemote = "https://alpha.infinidream.ai/rc";
constexpr const char* kUrlPlaylists = "https://alpha.infinidream.ai/playlists";
#endif

// StartupWindowController.xib: 720x490 since the closing panel was split in two (#870).
// Header 128, then a body of ~294 on the sign-in steps (above the Skip row) and ~326 after.
constexpr float kDesignWinW = 720.f;
constexpr float kDesignWinH = 490.f;
// The closing panel holds the settings' Controls content, taller than the other steps (as on the Mac).
constexpr float kClosingExtraH = 40.f;
constexpr float kLogoDisplay = 96.f;
constexpr float kLogoInset = 24.f; // from the top and left edges
constexpr float kHeaderToBody = 8.f;
// First startup/*.xib content widths (step panels centered in the window body).
constexpr float kEmailStepPanelW = 571.f;
constexpr float kEmailStepPanelH = 268.f;
constexpr float kCodeStepPanelW = 571.f; // as the email step
constexpr float kCodeStepPanelH = 268.f;
// EmailStepViewController.xib (Cocoa y-from-bottom converted to top-down).
constexpr float kEmailPromptL = 45.f;
constexpr float kEmailMarginL = 47.f;
constexpr float kEmailFieldW = 364.f;
constexpr float kEmailSendBtnW = 106.f;
constexpr float kEmailCreateAccountW = 235.f;
constexpr float kEmailPromptOffsetY = 30.f;
constexpr float kEmailRowOffsetY = 115.f;
constexpr float kEmailErrorOffsetY = 151.f;
constexpr float kEmailCreateBtnOffsetY = 172.f;
// Code step. Not the Mac layout (a column of field, Verify, Try again): the field and Verify
// share a row, as the email field and Send code do, with a line for an error under them.
constexpr float kCodePromptL = 45.f;
constexpr float kCodeInstrOffsetY = 18.f; // a two-line prompt: the second line is the email
constexpr float kCodeOtpOffsetY = 112.f;
constexpr float kCodeRowGap = 24.f;   // field to Verify
constexpr float kCodeVerifyW = 110.f;
constexpr float kCodeErrorGap = 10.f; // field to the error line
constexpr float kCodeErrorH = 34.f;   // kept for the error line, shown or not
constexpr float kCodeStartOverW = 88.f;
// The closing panel: the settings' Controls content (the keyboard help, the playlist browser
// and the web remote), then Dream on!. Mac splits this over TipsStepViewController.xib and
// ThanksStepViewController.xib; here the second one's AirPlay / updates / screensaver text is
// dropped. Row heights and paddings are tighter than the macOS XIBs.
constexpr float kThanksPanelW = 667.f;
constexpr float kThanksOuterPad = 20.f;
constexpr float kThanksColGap = 20.f;
constexpr float kThanksCellPad = 6.f;
constexpr float kThanksImgTop = 10.f;
constexpr float kThanksImgTrail = 6.f;
constexpr float kThanksTextImgGap = 12.f;
constexpr float kThanksPlaylistImg = 52.f;
constexpr float kThanksBtnBottom = 14.f; // gap below the tips buttons, to the end of their row
constexpr float kThanksDreamOnGap = 28.f; // from the tips row to Dream on!
constexpr float kThanksBottomPad = 4.f;
constexpr float kThanksOpenRemoteBtnW = 118.f;
constexpr float kThanksOpenPlaylistBtnW = 136.f;
constexpr float kThanksTipsBtnH = 36.f; // same as the sign-in buttons, as on Mac
constexpr float kThanksDreamOnMinW = 82.f;
constexpr float kThanksCopyFontSize = 17.f;
// Every wizard button. Was 15px (semibold on the tips step), well under Mac, where button labels
// are ~3/4 of the 28px prompt; 20px matches Mac and the Linux wizard (#868).
constexpr float kButtonFontSize = 20.f;
/// Minimum space either side of a button label; buttons grow past their design width to keep it.
constexpr float kBtnTextMargin = 14.f;

// macOS systemBlue focus ring; idle outline matches sheet borderChrome
static constexpr ImVec4 kMacInputBorderFocus(0.f, 0.478f, 1.f, 1.f);
static constexpr ImVec4 kMacInputBorderIdle(0.74f, 0.74f, 0.76f, 1.f);
static constexpr ImVec4 kMacInputBorderIdleDark(0.36f, 0.36f, 0.38f, 1.f);
static constexpr ImVec4 kErrorText(0.75f, 0.18f, 0.18f, 1.f);
static constexpr ImVec4 kErrorTextDark(1.f, 0.45f, 0.42f, 1.f);
// NSButton “default” / accent (key-style primary action)
static constexpr ImVec4 kMacAccentBtn(0.f, 0.478f, 1.f, 1.f);
static constexpr ImVec4 kMacAccentBtnHov(0.10f, 0.54f, 1.f, 1.f);
static constexpr ImVec4 kMacAccentBtnAct(0.f, 0.40f, 0.88f, 1.f);
static constexpr ImVec4 kMacAccentBtnBorder(0.f, 0.38f, 0.82f, 1.f);

// Design-time bump on top of the monitor DPI ratio. The macOS XIB design is sized for
// a roomy welcome window (879×686 logical), so 1.0× already feels comfortable here —
// any extra bump pushes the dialog past a typical app window's height.
constexpr float kBaseUiBump = 1.0f;
// Combined scale: (GetDpiForWindow / 96) × kBaseUiBump. Set in TryInitImGui() from the host
// window's DPI; DrawWizard() may further reduce g_uiScale each frame so the dialog fits a
// short host viewport (with a matching FontGlobalScale so text shrinks proportionally).
static float g_baseScale = kBaseUiBump;
static float g_uiScale = kBaseUiBump;
static inline float S(float v) { return v * g_uiScale; }

/// Vertically center a fixed-height panel in the body region below the header.
static float CenteredPanelTopPad(float bodyAvailH, float panelH)
{
    if (bodyAvailH <= 0.f || panelH <= 0.f)
        return 0.f;
    const float pad = (bodyAvailH - panelH) * 0.5f;
    return pad > 0.f ? pad : 0.f;
}

// Updated after each InputText; cleared when leaving email/code steps (public ImGui has no GetActiveID).
static bool g_emailFieldBorderActive = false;
static bool g_otpFieldBorderActive = false;

// One-shot focus requests: set when a step is first entered, consumed on the next frame the field draws.
static bool g_focusEmailField = false;
static bool g_focusOtpField = false;

std::atomic<bool> g_overlayAllowed{true};
std::atomic<bool> g_showRequested{false};
std::atomic<bool> g_visible{false};
std::atomic<bool> g_imguiInitialized{false};
/// Set when the user dismisses the wizard; context must not be destroyed inside NewFrame/Begin/End.
std::atomic<bool> g_pendingImGuiShutdown{false};
/// Mirror settings dialog: pause playback while the sheet is up, restore after close (avoids stuck buffering pause + no key focus).
std::atomic<bool> g_wasPausedBeforeWizard{false};
std::atomic<bool> g_pausedByWizard{false};
ImGuiContext* g_imguiContext = nullptr;

ImFont* g_fontBody = nullptr;
ImFont* g_fontTitle = nullptr;
ImFont* g_fontHeadline = nullptr;
ImFont* g_fontOtp = nullptr;
ImFont* g_fontThanksCopy = nullptr;
ImFont* g_fontButton = nullptr;

/// Button width: the design width, or wider if the label (in the current font) needs it.
static float FitBtnW(const char* label, float designW)
{
    return (std::max)(S(designW), ImGui::CalcTextSize(label).x + 2.f * S(kBtnTextMargin));
}

static void PushButtonFont()
{
    if (g_fontButton)
        ImGui::PushFont(g_fontButton);
}

static void PopButtonFont()
{
    if (g_fontButton)
        ImGui::PopFont();
}

/// Colors of the default (accent) button. Pair with PopAccentButtonColors().
static void PushAccentButtonColors()
{
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.f, 1.f, 1.f, 1.f));
    ImGui::PushStyleColor(ImGuiCol_Button, kMacAccentBtn);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, kMacAccentBtnHov);
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, kMacAccentBtnAct);
    ImGui::PushStyleColor(ImGuiCol_Border, kMacAccentBtnBorder);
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
    if (ImGui::IsAnyItemFocused())
        return false;
    return ImGui::IsKeyPressed(ImGuiKey_Enter, false) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false);
}

ID3D11ShaderResourceView* g_srvLogo = nullptr;
ID3D11ShaderResourceView* g_srvPlaylist = nullptr;
int g_texLogoW = 0;
int g_texLogoH = 0;
int g_texPlaylistW = 0;
int g_texPlaylistH = 0;
// The last panel's keyboard help (KeysHelpImGui.inl): Runtime/keys-arrows.png and keys-speed.png.
ID3D11ShaderResourceView* g_srvKeysArrows = nullptr;
ID3D11ShaderResourceView* g_srvKeysSpeed = nullptr;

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
char g_codeBuf[16] = {};
char g_errBuf[512] = {};
int g_wizardStep = 0;

// "Don't show this again" on the closing panel: when set, the wizard closes once the code
// is accepted.
constexpr const char* kSkipTipsSetting = "settings.app.skip_wizard_tips";
static bool g_skipTips = false;

struct AuthDialogContent
{
    const char* title;
    std::string message;
    bool offerCreateAccount = false; // ask to open the signup page (kUrlCreateAccount)
};

#include "AuthFailureDialogsWin32.inl"
#include "KeysHelpImGui.inl"

static DisplayOutput::CDisplayDX11* TryGetDx11Display();

static void OnFirstTimeSetupRequested()
{
    if (!g_overlayAllowed.load(std::memory_order_acquire))
        return;
    g_showRequested.store(true, std::memory_order_release);
    // Hold timeline before ImGui init completes (avoids a few frames of playback under the wizard).
    g_Player().SetFirstRunWizardPlaybackHold(true);
}

static bool IsLikelyEmail(const char* s)
{
    if (!s || !*s)
        return false;
    const char* at = std::strchr(s, '@');
    if (!at || at == s)
        return false;
    const char* dot = std::strchr(at + 1, '.');
    return dot != nullptr && dot > at + 1 && std::strlen(dot) > 1;
}

static void ShowAuthWarningDialog(const AuthDialogContent& content)
{
    HWND owner = nullptr;
    if (auto* dx = TryGetDx11Display())
        owner = dx->GetWindowHandle();
    if (!content.offerCreateAccount)
    {
        MessageBoxA(owner, content.message.c_str(), content.title, MB_OK | MB_ICONWARNING);
        return;
    }
    // MessageBox can't relabel its buttons (TaskDialog would need a Common Controls v6
    // manifest), so offer the signup page as a Yes/No question.
    const std::string message = content.message + "\n\nOpen the signup page now?";
    if (MessageBoxA(owner, message.c_str(), content.title, MB_YESNO | MB_ICONWARNING) == IDYES)
        PlatformUtils::OpenURLExternally(kUrlCreateAccount);
}

static int FilterDigitsOnly(ImGuiInputTextCallbackData* data)
{
    const auto isDigit = [](ImWchar c) { return c >= '0' && c <= '9'; };
    const int kMaxDigits = 6;

    if (data->EventFlag == ImGuiInputTextFlags_CallbackCharFilter)
    {
        if (!isDigit(data->EventChar))
            return 1; // discard non-digits

        // Prevent typing beyond 6 digits.
        if (data->BufTextLen >= kMaxDigits)
            return 1;

        return 0;
    }

    if (data->EventFlag == ImGuiInputTextFlags_CallbackEdit)
    {
        // Robust: clamp after any edit (paste/selection/etc).
        int w = 0;
        for (int r = 0; r < data->BufTextLen && data->Buf[r] != '\0'; ++r)
        {
            const char c = data->Buf[r];
            if (c >= '0' && c <= '9')
            {
                data->Buf[w++] = c;
                if (w >= kMaxDigits)
                    break;
            }
        }
        data->Buf[w] = '\0';
        data->BufTextLen = w;
        data->BufDirty = true;
        return 0;
    }

    return 0;
}

// The six-box code field (the code step): the hidden text field's cursor and selection, read
// each frame so the boxes can show them, and the cursor position a click on a box asks for,
// held while the button is down so a drag doesn't move it by the hidden text's own layout.
static int g_otpCursor = 0;
static int g_otpSelStart = 0;
static int g_otpSelEnd = 0;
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
    g_otpCursor = data->CursorPos;
    g_otpSelStart = (std::min)(data->SelectionStart, data->SelectionEnd);
    g_otpSelEnd = (std::max)(data->SelectionStart, data->SelectionEnd);
    return 0;
}

static void StripNonDigits(char* buf, size_t bufSize)
{
    size_t w = 0;
    for (size_t r = 0; buf[r] != '\0' && w + 1 < bufSize; ++r)
    {
        if (buf[r] >= '0' && buf[r] <= '9')
            buf[w++] = buf[r];
    }
    buf[w] = '\0';
    if (w > 6)
        buf[6] = '\0';
}

static DisplayOutput::CDisplayDX11* TryGetDx11Display()
{
    auto sp = g_Player().Display();
    if (!sp)
        return nullptr;
    return dynamic_cast<DisplayOutput::CDisplayDX11*>(sp.get());
}

static std::wstring Utf8ToWidePath(const std::string& utf8)
{
    if (utf8.empty())
        return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), -1, nullptr, 0);
    if (n <= 0)
        return L"";
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), -1, w.data(), n);
    if (!w.empty() && w.back() == L'\0')
        w.pop_back();
    return w;
}

static std::string AssetBaseDir()
{
    return g_Settings()->Get("settings.app.InstallDir", PlatformUtils::GetWorkingDir());
}

static void ReleaseOverlayTextures()
{
    if (g_srvLogo)
    {
        g_srvLogo->Release();
        g_srvLogo = nullptr;
    }
    if (g_srvPlaylist)
    {
        g_srvPlaylist->Release();
        g_srvPlaylist = nullptr;
    }
    g_texLogoW = g_texLogoH = g_texPlaylistW = g_texPlaylistH = 0;
    for (ID3D11ShaderResourceView** srv : {&g_srvKeysArrows, &g_srvKeysSpeed})
    {
        if (*srv)
        {
            (*srv)->Release();
            *srv = nullptr;
        }
    }
}

static HRESULT CreateSrvFromRgba(ID3D11Device* device, const uint8_t* rgba, UINT w, UINT h,
                                ID3D11ShaderResourceView** outSrv)
{
    if (!device || !rgba || !outSrv || w == 0 || h == 0)
        return E_INVALIDARG;

    D3D11_TEXTURE2D_DESC desc = {};
    desc.Width = w;
    desc.Height = h;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_IMMUTABLE;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    D3D11_SUBRESOURCE_DATA sub = {};
    sub.pSysMem = rgba;
    sub.SysMemPitch = w * 4;

    ID3D11Texture2D* tex = nullptr;
    HRESULT hr = device->CreateTexture2D(&desc, &sub, &tex);
    if (FAILED(hr))
        return hr;
    hr = device->CreateShaderResourceView(tex, nullptr, outSrv);
    tex->Release();
    return hr;
}

static bool DecodePngToRgba(const std::wstring& path, std::vector<uint8_t>& outRgba, UINT& outW, UINT& outH)
{
    IWICImagingFactory* factory = nullptr;
    HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory));
    if (FAILED(hr) || !factory)
        return false;

    IWICBitmapDecoder* decoder = nullptr;
    hr = factory->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand,
                                            &decoder);
    if (FAILED(hr) || !decoder)
    {
        factory->Release();
        return false;
    }

    IWICBitmapFrameDecode* frame = nullptr;
    hr = decoder->GetFrame(0, &frame);
    if (FAILED(hr) || !frame)
    {
        decoder->Release();
        factory->Release();
        return false;
    }

    IWICFormatConverter* conv = nullptr;
    hr = factory->CreateFormatConverter(&conv);
    if (FAILED(hr) || !conv)
    {
        frame->Release();
        decoder->Release();
        factory->Release();
        return false;
    }

    hr = conv->Initialize(frame, GUID_WICPixelFormat32bppRGBA, WICBitmapDitherTypeNone, nullptr, 0.0,
                         WICBitmapPaletteTypeMedianCut);
    if (FAILED(hr))
    {
        conv->Release();
        frame->Release();
        decoder->Release();
        factory->Release();
        return false;
    }

    conv->GetSize(&outW, &outH);
    const UINT stride = outW * 4;
    const UINT bufSize = stride * outH;
    outRgba.resize(bufSize);
    hr = conv->CopyPixels(nullptr, stride, bufSize, outRgba.data());

    conv->Release();
    frame->Release();
    decoder->Release();
    factory->Release();

    return SUCCEEDED(hr);
}

static bool TryLoadTextureFromPngUtf8(ID3D11Device* device, const std::string& pathUtf8, ID3D11ShaderResourceView** srv,
                                     int* outW, int* outH)
{
    if (!device || !srv || !outW || !outH)
        return false;
    *srv = nullptr;
    *outW = *outH = 0;
    std::vector<uint8_t> rgba;
    UINT w = 0, h = 0;
    if (!DecodePngToRgba(Utf8ToWidePath(pathUtf8), rgba, w, h))
        return false;
    ID3D11ShaderResourceView* s = nullptr;
    if (FAILED(CreateSrvFromRgba(device, rgba.data(), w, h, &s)))
        return false;
    *srv = s;
    *outW = static_cast<int>(w);
    *outH = static_cast<int>(h);
    return true;
}

// Whichever the sheet's colors were last set for; see ApplySheetColors().
static bool g_sheetIsDark = false;

static void ApplySheetColors(bool dark)
{
    g_sheetIsDark = dark;
    ImGuiStyle& s = ImGui::GetStyle();
    if (dark)
        ImGui::StyleColorsDark(&s);
    else
        ImGui::StyleColorsLight(&s);

    ImVec4 text = dark ? ImVec4(0.92f, 0.92f, 0.94f, 1.f) : ImVec4(0.10f, 0.11f, 0.13f, 1.f);
    ImVec4 winBg = dark ? ImVec4(0.15f, 0.15f, 0.16f, 0.985f) : ImVec4(0.965f, 0.967f, 0.975f, 0.985f);
    // Push button: white face in light, raised gray in dark, slight press; border = opaque separator gray (see ImGui::RenderFrame).
    ImVec4 btn = dark ? ImVec4(0.30f, 0.30f, 0.32f, 1.f) : ImVec4(1.f, 1.f, 1.f, 1.f);
    ImVec4 btnHov = dark ? ImVec4(0.36f, 0.36f, 0.38f, 1.f) : ImVec4(0.96f, 0.96f, 0.98f, 1.f);
    ImVec4 btnAct = dark ? ImVec4(0.24f, 0.24f, 0.26f, 1.f) : ImVec4(0.90f, 0.90f, 0.93f, 1.f);
    // Unfocused controls: ~gridColor / systemGray (opaque so button outline reads clearly).
    ImVec4 borderChrome = dark ? kMacInputBorderIdleDark : kMacInputBorderIdle;

    s.Colors[ImGuiCol_Text] = text;
    s.Colors[ImGuiCol_TextDisabled] = dark ? ImVec4(0.58f, 0.58f, 0.60f, 1.f) : ImVec4(0.45f, 0.47f, 0.50f, 1.f);
    s.Colors[ImGuiCol_WindowBg] = winBg;
    // Keep child panel backgrounds consistent with the main sheet like macOS.
    s.Colors[ImGuiCol_ChildBg] = winBg;
    s.Colors[ImGuiCol_Border] = borderChrome;
    s.Colors[ImGuiCol_BorderShadow] = ImVec4(0.f, 0.f, 0.f, 0.f);
    s.Colors[ImGuiCol_FrameBg] = dark ? ImVec4(0.20f, 0.20f, 0.21f, 1.f) : ImVec4(1.f, 1.f, 1.f, 1.f);
    s.Colors[ImGuiCol_FrameBgHovered] = dark ? ImVec4(0.23f, 0.23f, 0.24f, 1.f) : ImVec4(0.98f, 0.98f, 0.99f, 1.f);
    s.Colors[ImGuiCol_FrameBgActive] = dark ? ImVec4(0.20f, 0.20f, 0.21f, 1.f) : ImVec4(1.f, 1.f, 1.f, 1.f);
    s.Colors[ImGuiCol_Button] = btn;
    s.Colors[ImGuiCol_ButtonHovered] = btnHov;
    s.Colors[ImGuiCol_ButtonActive] = btnAct;
    s.Colors[ImGuiCol_Header] = dark ? ImVec4(0.24f, 0.33f, 0.50f, 1.f) : ImVec4(0.86f, 0.89f, 0.97f, 1.f);
    s.Colors[ImGuiCol_ScrollbarBg] = dark ? ImVec4(0.12f, 0.12f, 0.13f, 0.85f) : ImVec4(0.93f, 0.94f, 0.96f, 0.85f);
    // Keyboard/gamepad focus ring — keep visible; mouse-active fields use Border push below.
    s.Colors[ImGuiCol_NavHighlight] = ImVec4(0.f, 0.478f, 1.f, 0.55f);
}

static void ApplySheetStyle()
{
    ImGuiStyle& s = ImGui::GetStyle();
    s.WindowRounding = 8.f;
    s.ChildRounding = 6.f;
    // NSButton rounded bezel ~5pt corner radius on recent macOS.
    s.FrameRounding = 5.f;
    s.PopupRounding = 6.f;
    s.ScrollbarRounding = 8.f;
    s.GrabRounding = 4.f;
    s.WindowBorderSize = 1.f;
    // Buttons and framed inputs use RenderFrame(..., borders=true); 1px edge matches macOS hairline.
    s.FrameBorderSize = 1.f;
    s.WindowPadding = ImVec2(14.f, 14.f);
    s.ItemSpacing = ImVec2(10.f, 8.f);
    s.CellPadding = ImVec2(6.f, 4.f);
    // ~NSControlSizeLarge padding feel; email/OTP still override locally.
    s.FramePadding = ImVec2(10.f, 8.f);
}

static void LoadSystemFonts()
{
    ImGuiIO& io = ImGui::GetIO();
    g_fontBody = nullptr;
    g_fontTitle = nullptr;
    g_fontHeadline = nullptr;
    g_fontOtp = nullptr;
    g_fontThanksCopy = nullptr;
    g_fontButton = nullptr;

    char winDir[MAX_PATH] = {};
    if (GetWindowsDirectoryA(winDir, MAX_PATH) == 0)
        return;

    std::string base(winDir);
    if (!base.empty() && base.back() != '\\' && base.back() != '/')
        base += '\\';
    for (char& c : base)
        if (c == '/')
            c = '\\';

    const std::string segoe = base + "Fonts\\segoeui.ttf";
    const std::string segSb = base + "Fonts\\seguisb.ttf";

    FILE* f = std::fopen(segoe.c_str(), "rb");
    if (!f)
        return;
    std::fclose(f);

    ImFontConfig cfg;
    cfg.OversampleH = 2;
    cfg.OversampleV = 1;

    g_fontBody = io.Fonts->AddFontFromFileTTF(segoe.c_str(), S(15.f), &cfg, io.Fonts->GetGlyphRangesDefault());
    g_fontTitle = io.Fonts->AddFontFromFileTTF(segoe.c_str(), S(28.f), &cfg, io.Fonts->GetGlyphRangesDefault());
    g_fontOtp = io.Fonts->AddFontFromFileTTF(segoe.c_str(), S(36.f), &cfg, io.Fonts->GetGlyphRangesDefault());
    g_fontThanksCopy = io.Fonts->AddFontFromFileTTF(segoe.c_str(), S(kThanksCopyFontSize), &cfg,
                                                    io.Fonts->GetGlyphRangesDefault());
    g_fontButton = io.Fonts->AddFontFromFileTTF(segoe.c_str(), S(kButtonFontSize), &cfg,
                                                io.Fonts->GetGlyphRangesDefault());

    FILE* fsb = std::fopen(segSb.c_str(), "rb");
    if (fsb)
    {
        std::fclose(fsb);
        g_fontHeadline = io.Fonts->AddFontFromFileTTF(segSb.c_str(), S(32.f), &cfg, io.Fonts->GetGlyphRangesDefault());
    }
    if (!g_fontHeadline)
        g_fontHeadline = io.Fonts->AddFontFromFileTTF(segoe.c_str(), S(32.f), &cfg, io.Fonts->GetGlyphRangesDefault());

    if (g_fontBody)
        io.FontDefault = g_fontBody;
}

static void LoadOverlayTextures(ID3D11Device* device)
{
    ReleaseOverlayTextures();
    if (!device)
        return;

    const std::string dir = AssetBaseDir();
    // The install folder comes from the registry, so a build run from elsewhere, such as a
    // dev build beside an installed copy, finds an older set of pictures there: look beside
    // the exe for any it lacks.
    const std::string exeDir = PlatformUtils::GetExeDir();
    const auto load = [&](const char* name, ID3D11ShaderResourceView** srv, int* w, int* h) {
        if (TryLoadTextureFromPngUtf8(device, dir + name, srv, w, h))
            return;
        if (!exeDir.empty() && TryLoadTextureFromPngUtf8(device, exeDir + name, srv, w, h))
            return;
        g_Log->Error("FirstTimeSetup: could not load %s from %s or %s", name, dir.c_str(), exeDir.c_str());
    };
    load("logo.png", &g_srvLogo, &g_texLogoW, &g_texLogoH);
    load("play-playlist.png", &g_srvPlaylist, &g_texPlaylistW, &g_texPlaylistH);
    int w = 0, h = 0;
    load("keys-arrows.png", &g_srvKeysArrows, &w, &h);
    load("keys-speed.png", &g_srvKeysSpeed, &w, &h);
}

static void ApplyFirstTimeWizardPauseState(bool visible)
{
    // Nothing downloads behind the wizard either, as with the settings dialog.
    g_ContentDownloader().m_gDownloader.SetPaused(visible);
    if (visible)
    {
        g_Player().SetFirstRunWizardPlaybackHold(true);
        const bool wasPaused = g_Player().IsPaused();
        g_wasPausedBeforeWizard.store(wasPaused, std::memory_order_release);
        if (!wasPaused)
        {
            // User-initiated pause: survives internal SetPaused(true) from buffering (Player.h).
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
    // Drop stale auto-pause from stream bootstrap behind the overlay; main loop will re-pause if still buffering.
    g_Player().SetPausedForBuffering(false);
}

static void ShutdownImGui()
{
    if (!g_imguiInitialized.load(std::memory_order_acquire))
        return;
    g_pendingImGuiShutdown.store(false, std::memory_order_release);
    ReleaseOverlayTextures();
    ImGui_ImplDX11_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();
    g_imguiContext = nullptr;
    g_fontBody = g_fontTitle = g_fontHeadline = g_fontOtp = nullptr;
    g_fontThanksCopy = g_fontButton = nullptr;
    g_imguiInitialized.store(false, std::memory_order_release);
}

static bool TryInitImGui()
{
    if (g_imguiInitialized.load(std::memory_order_acquire))
        return true;

    auto* dx = TryGetDx11Display();
    if (!dx || !dx->GetWindowHandle() || !dx->GetDevice() || !dx->GetContext())
        return false;

    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    // Per-monitor DPI aware (MSVC/dpi-aware.manifest): the DPI of the window's current monitor
    // when the wizard opens.
    HWND hwnd = dx->GetWindowHandle();
    const UINT dpi = GetDpiForWindow(hwnd);
    const float dpiScale = (dpi > 0u) ? (static_cast<float>(dpi) / 96.0f) : 1.0f;
    g_uiScale = dpiScale * kBaseUiBump;

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    io.IniFilename = nullptr;

    ApplySheetColors(ThemeWin32::IsDark());
    ApplySheetStyle();
    // Scale paddings/spacing/rounding from the design values set in ApplySheetStyle().
    ImGui::GetStyle().ScaleAllSizes(g_uiScale);
    LoadSystemFonts();

    if (!ImGui_ImplWin32_Init(hwnd))
    {
        ImGui::DestroyContext();
        return false;
    }
    if (!ImGui_ImplDX11_Init(dx->GetDevice(), dx->GetContext()))
    {
        ImGui_ImplWin32_Shutdown();
        ImGui::DestroyContext();
        return false;
    }

    LoadOverlayTextures(dx->GetDevice());

    g_imguiContext = ImGui::GetCurrentContext();
    g_imguiInitialized.store(true, std::memory_order_release);
    return true;
}

static void ResetWizardForShow()
{
    g_wizardStep = 0;
    g_skipTips = g_Settings()->Get(kSkipTipsSetting, false);
    g_emailFieldBorderActive = false;
    g_otpFieldBorderActive = false;
    g_codeBuf[0] = '\0';
    g_errBuf[0] = '\0';
    std::string existing = g_Settings()->Get("settings.generator.nickname", std::string());
    std::strncpy(g_emailBuf, existing.c_str(), sizeof g_emailBuf - 1);
    g_emailBuf[sizeof g_emailBuf - 1] = '\0';
    g_focusEmailField = true;
    g_focusOtpField = false;
}

static void PollWorkerResults()
{
    if (g_sendDone.exchange(false))
    {
        std::lock_guard<std::mutex> lock(g_jobMutex);
        if (g_sendOk)
        {
            g_wizardStep = 1;
            g_errBuf[0] = '\0';
            g_focusOtpField = true;
        }
        else
        {
            const AuthDialogContent dialog = BuildSendCodeFailureDialog(g_sendResult);
            std::strncpy(g_errBuf, dialog.message.c_str(), sizeof g_errBuf - 1);
            g_errBuf[sizeof g_errBuf - 1] = '\0';
            ShowAuthWarningDialog(dialog);
        }
    }

    if (g_validateDone.exchange(false))
    {
        if (g_validateOk)
        {
            EDreamClient::DidSignIn();
            g_errBuf[0] = '\0';
            if (g_skipTips)
            {
                // As Dream on! does.
                g_visible.store(false, std::memory_order_release);
                g_pendingImGuiShutdown.store(true, std::memory_order_release);
            }
            else
                g_wizardStep = 2;
        }
        else
        {
            const AuthDialogContent dialog = BuildValidateFailureDialog(g_validateResult);
            // Under the field goes one short line: what the server said, or else the alert's
            // title. The alert has the advice.
            const std::string brief = g_validateResult.message.empty() ? dialog.title : g_validateResult.message;
            std::strncpy(g_errBuf, brief.c_str(), sizeof g_errBuf - 1);
            g_errBuf[sizeof g_errBuf - 1] = '\0';
            // The digits stay, to be corrected or deleted; the field has the focus again after the alert.
            ShowAuthWarningDialog(dialog);
            g_focusOtpField = true;
        }
    }
}

static void DrawSkipFooter()
{
    if (g_wizardStep >= 2)
        return;

    // Pin the footer to the bottom-right inside the dialog sheet.
    PushButtonFont();
    const float skipW = FitBtnW("Skip", 80.f);

    const float padY = ImGui::GetStyle().WindowPadding.y;
    const float skipH = S(36.f); // matches other large controls on the sheet
    float y = ImGui::GetWindowHeight() - padY - skipH;
    if (y < 0.f)
        y = ImGui::GetCursorPosY();

    const float x = ImGui::GetCursorStartPos().x + ImGui::GetContentRegionAvail().x - skipW;
    ImGui::SetCursorPos(ImVec2(x, y));

    const bool skip = ImGui::Button("Skip", ImVec2(skipW, skipH));
    PopButtonFont();
    if (skip)
    {
        g_visible.store(false, std::memory_order_release);
        g_pendingImGuiShutdown.store(true, std::memory_order_release);
    }
}

static void DrawWizard()
{
    ImGuiIO& io = ImGui::GetIO();
    const ImVec2 display = io.DisplaySize;
    const ImVec2 dialogPadding = ImGui::GetStyle().WindowPadding;

    // ImGui clamps *root* windows to the viewport, so a single fixed-size root window would shrink
    // with the app. Use a fullscreen host + sized child instead. Clamp the child to the viewport so
    // the bottom (Skip button) stays visible even when the host window is shorter than the design.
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
    // Main overlay host should be transparent; the dialog sheet is drawn by the Welcome child below.
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.f, 0.f, 0.f, 0.f));
    ImGui::Begin("##FirstTimeOverlayHost", nullptr, hostFlags);

    ImGui::SetCursorPos(ImVec2(panelX, panelY));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, dialogPadding);
    // Make the sheet background consistent inside the dialog (fix header/body seam).
    ImGui::PushStyleColor(ImGuiCol_WindowBg, sheetBg);
    ImGui::BeginChild("Welcome to Infinidream", panelSize, true, ImGuiWindowFlags_NoScrollbar);

    // --- Header — StartupWindowController.xib: logo inset 24 from the top and left; title centered
    // in the window, level with the middle of the logo.
    {
        const float logoSz = S(kLogoDisplay);
        const float hdrH = S(kLogoInset) + logoSz + S(kHeaderToBody);
        const float winInnerW = ImGui::GetWindowWidth();
        if (g_srvLogo && g_texLogoW > 0 && g_texLogoH > 0)
        {
            ImGui::SetCursorPos(ImVec2(S(kLogoInset), S(kLogoInset)));
            ImGui::Image(static_cast<ImTextureID>(reinterpret_cast<uintptr_t>(g_srvLogo)),
                         ImVec2(logoSz, logoSz));
        }

        if (g_fontHeadline)
            ImGui::PushFont(g_fontHeadline);
        const char* headline = "Welcome to Infinidream";
        const ImVec2 ts = ImGui::CalcTextSize(headline);
        ImGui::SetCursorPos(ImVec2((winInnerW - ts.x) * 0.5f, S(kLogoInset) + (logoSz - ts.y) * 0.5f));
        ImGui::TextUnformatted(headline);
        if (g_fontHeadline)
            ImGui::PopFont();

        // Continue layout right below the header area (avoid an extra child boundary).
        ImGui::SetCursorPos(ImVec2(0.f, hdrH));
    }

    // Body fills remaining sheet height above the Skip row; no extra background (same as header/dialog).
    // DrawSkipFooter early-returns on the closing panel, so reclaim that vertical reserve there.
    const ImGuiStyle& sheetSt = ImGui::GetStyle();
    const float skipReserve = (g_wizardStep < 2)
                                  ? (sheetSt.WindowPadding.y + S(36.f) + S(4.f))
                                  : (sheetSt.WindowPadding.y + S(8.f));
    float bodyH = ImGui::GetContentRegionAvail().y - skipReserve;
    if (bodyH < 1.f)
        bodyH = 1.f;
    // Suppress the body scrollbar on every step. Each step's panel is sized to fit the body;
    // if a tiny host viewport ever clips content, fall through silently rather than show a scrollbar.
    ImGuiWindowFlags bodyChildFlags =
        ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse;
    ImGui::BeginChild("body", ImVec2(0, bodyH), ImGuiChildFlags_None, bodyChildFlags);

    if (g_wizardStep == 0)
    {
        g_otpFieldBorderActive = false;
        const ImVec2 bodyAvail = ImGui::GetContentRegionAvail();
        // Top-align with a small gap; centering left ~110px of dead space below the header.
        ImGui::Dummy(ImVec2(0.f, S(20.f)));
        float stepPadX = (bodyAvail.x - S(kEmailStepPanelW)) * 0.5f;
        if (stepPadX > 0.f)
            ImGui::SetCursorPosX(ImGui::GetCursorPosX() + stepPadX);
        // No separate ChildBg — match the sheet (same as transparent body region).
        ImGui::BeginChild("emailStep", ImVec2(S(kEmailStepPanelW), S(kEmailStepPanelH)), ImGuiChildFlags_None,
                          ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoBackground);

        ImGui::SetCursorPos(ImVec2(S(kEmailPromptL), S(kEmailPromptOffsetY)));
        if (g_fontTitle)
            ImGui::PushFont(g_fontTitle);
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + S(473.f));
        ImGui::TextUnformatted("Enter your email to sign in:");
        ImGui::PopTextWrapPos();
        if (g_fontTitle)
            ImGui::PopFont();

        ImGui::SetCursorPos(ImVec2(S(kEmailMarginL), S(kEmailRowOffsetY)));
        // Same font as the Send button beside it (as on Mac), padded to the button's 36px height.
        PushButtonFont();
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding,
                            ImVec2(S(10.f), (std::max)(0.f, (S(36.f) - ImGui::GetFontSize()) * 0.5f)));
        ImGui::PushItemWidth(S(kEmailFieldW));
        bool emailEnter = false;
        {
            ImGui::PushStyleColor(ImGuiCol_Border,
                                  g_emailFieldBorderActive ? kMacInputBorderFocus
                                  : g_sheetIsDark            ? kMacInputBorderIdleDark
                                                             : kMacInputBorderIdle);
            // Focus the email field on wizard open so the user can type and press Enter immediately (issue #644).
            if (g_focusEmailField)
            {
                ImGui::SetKeyboardFocusHere();
                g_focusEmailField = false;
            }
            // EnterReturnsTrue so pressing Return submits, just like clicking Send code.
            emailEnter = ImGui::InputTextWithHint("##email", "your@email.com", g_emailBuf, sizeof g_emailBuf,
                                                  ImGuiInputTextFlags_EnterReturnsTrue);
            ImGui::PopStyleColor();
            g_emailFieldBorderActive = ImGui::IsItemActive() || ImGui::IsItemFocused();
        }
        ImGui::PopItemWidth();
        ImGui::PopStyleVar();
        PopButtonFont();
        ImGui::SameLine(0.f, S(10.f));
        const bool busy = g_sendBusy.load(std::memory_order_acquire);

        // While busy: hide the normal text and show centered "Sending..." inside the same button.
        const float sendBtnH = S(36.f);
        const char* sendBtnText = busy ? "Sending..." : "Send code";
        const char* sendBtnId = "##send_code_btn";
        ImVec2 sendBtnMin = ImGui::GetCursorScreenPos();
        PushButtonFont();
        // Wide enough for either label so the button doesn't change size while sending.
        const float sendBtnW = (std::max)(FitBtnW("Send code", kEmailSendBtnW), FitBtnW("Sending...", kEmailSendBtnW));
        PopButtonFont();

        // Accent (default) button once the field holds a valid email, as on macOS; a plain,
        // disabled one until then.
        const bool canSend = busy || IsLikelyEmail(g_emailBuf);
        if (canSend)
            PushAccentButtonColors();
        else
            ImGui::BeginDisabled();
        const bool clicked = ImGui::Button(sendBtnId, ImVec2(sendBtnW, sendBtnH));
        const ImU32 sendBtnTextCol = ImGui::GetColorU32(ImGuiCol_Text);
        if (canSend)
            PopAccentButtonColors();
        else
            ImGui::EndDisabled();

        if (!busy && (clicked || emailEnter))
        {
            const size_t elen = std::strlen(g_emailBuf);
            if (elen == 0)
            {
                std::strncpy(g_errBuf, "Please enter your email address", sizeof g_errBuf - 1);
                g_errBuf[sizeof g_errBuf - 1] = '\0';
            }
            else if (!IsLikelyEmail(g_emailBuf))
            {
                std::strncpy(g_errBuf, "Please enter a valid email address", sizeof g_errBuf - 1);
                g_errBuf[sizeof g_errBuf - 1] = '\0';
            }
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
                        g_sendOk = result.success;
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
            ImGui::TextColored(g_sheetIsDark ? kErrorTextDark : kErrorText, "%s", g_errBuf);
        }
        {
            // Draw label text centered within the button frame (Button label is hidden via "##send_code_btn").
            PushButtonFont();
            const ImVec2 ts = ImGui::CalcTextSize(sendBtnText);
            const ImVec2 textPos(sendBtnMin.x + (sendBtnW - ts.x) * 0.5f,
                                 sendBtnMin.y + (sendBtnH - ts.y) * 0.5f);
            ImGui::GetWindowDrawList()->AddText(textPos, sendBtnTextCol, sendBtnText);
            PopButtonFont();
        }

        PushButtonFont();
        const char* createLabel = "Need an account? Create one";
        const float createW = FitBtnW(createLabel, kEmailCreateAccountW);
        ImGui::SetCursorPos(ImVec2((S(kEmailStepPanelW) - createW) * 0.5f, S(kEmailCreateBtnOffsetY)));
        const bool create = ImGui::Button(createLabel, ImVec2(createW, S(36.f)));
        PopButtonFont();
        if (create)
            PlatformUtils::OpenURLExternally(kUrlCreateAccount);

        ImGui::EndChild();
    }
    else if (g_wizardStep == 1)
    {
        // Laid out like the email step: the field and its default button on one row, then one
        // line for an error, then the way back.
        g_emailFieldBorderActive = false;
        const ImVec2 bodyAvail = ImGui::GetContentRegionAvail();
        ImGui::Dummy(ImVec2(0.f, S(20.f)));
        float stepPadX = (bodyAvail.x - S(kCodeStepPanelW)) * 0.5f;
        if (stepPadX > 0.f)
            ImGui::SetCursorPosX(ImGui::GetCursorPosX() + stepPadX);
        ImGui::BeginChild("codeStep", ImVec2(S(kCodeStepPanelW), S(kCodeStepPanelH)), ImGuiChildFlags_None,
                          ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoBackground);

        ImGui::SetCursorPos(ImVec2(S(kCodePromptL), S(kCodeInstrOffsetY)));
        if (g_fontTitle)
            ImGui::PushFont(g_fontTitle);
        ImGui::TextUnformatted(CodePromptText(g_emailBuf, S(kCodeStepPanelW) - 2.f * S(kCodePromptL)).c_str());
        if (g_fontTitle)
            ImGui::PopFont();

        const bool busy = g_validateBusy.load(std::memory_order_acquire);
        const bool canVerify = std::strlen(g_codeBuf) == 6 && !busy;

        // Wide enough for either label so the button doesn't change size while verifying.
        PushButtonFont();
        const float verifyW = (std::max)(FitBtnW("Verify code", kCodeVerifyW), FitBtnW("Verifying...", kCodeVerifyW));
        PopButtonFont();

        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(S(10.f), S(10.f)));
        if (g_fontOtp)
            ImGui::PushFont(g_fontOtp);

        // Six boxes, one per digit, as on macOS (CodeStepViewController's OTPCodeField). An
        // ordinary text field, drawn invisible, lies over them and takes the typing, pasting
        // and focus; the boxes show its digits.
        constexpr int kOtpDigits = 6;
        const float otpBoxW = ImGui::CalcTextSize("0").x + S(20.f);
        const float otpBoxGap = S(8.f);
        const float otpInputW = kOtpDigits * otpBoxW + (kOtpDigits - 1) * otpBoxGap;
        const float otpInputH = ImGui::GetFrameHeight();
        const float rowW = otpInputW + S(kCodeRowGap) + verifyW;
        const float rowX = (S(kCodeStepPanelW) - rowW) * 0.5f;
        ImGui::SetCursorPos(ImVec2(rowX, S(kCodeOtpOffsetY)));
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
            // Focus the OTP field on first appearance so the user can type and press Enter without clicking.
            if (g_focusOtpField)
            {
                ImGui::SetKeyboardFocusHere();
                g_focusOtpField = false;
            }
            // EnterReturnsTrue plus the digit/edit callbacks: Enter submits, callbacks still filter
            // input; CallbackAlways reads and sets the cursor (OtpFieldCallback).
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
        if (g_fontOtp)
            ImGui::PopFont();
        ImGui::PopStyleVar();
        ImGui::PopItemWidth();
        StripNonDigits(g_codeBuf, sizeof g_codeBuf);

        // Verify: beside the field, centered on it. Accent (default) button once a full code is
        // entered, like "Send code".
        ImGui::SetCursorPos(ImVec2(rowX + otpInputW + S(kCodeRowGap),
                                   S(kCodeOtpOffsetY) + (otpInputH - S(36.f)) * 0.5f));
        if (!canVerify)
            ImGui::BeginDisabled();
        if (canVerify)
            PushAccentButtonColors();
        PushButtonFont();
        const bool verifyClicked =
            ImGui::Button(busy ? "Verifying...###verify" : "Verify code###verify", ImVec2(verifyW, S(36.f)));
        PopButtonFont();
        if (canVerify)
            PopAccentButtonColors();
        if ((verifyClicked || otpEnter) && canVerify)
        {
            g_errBuf[0] = '\0';
            std::string codeCopy(g_codeBuf);
            g_validateBusy.store(true, std::memory_order_release);
            std::thread([code = std::move(codeCopy)]() {
                EDreamClient::ValidateCodeResult result =
                    EDreamClient::ValidateCodeDetailed(code);
                g_validateOk = result.success;
                g_validateResult = std::move(result);
                g_validateDone.store(true, std::memory_order_release);
                g_validateBusy.store(false, std::memory_order_release);
            }).detach();
        }
        if (!canVerify)
            ImGui::EndDisabled();

        // One short line (the alert had the details), centered; a long one wraps from the left.
        const float errY = S(kCodeOtpOffsetY) + otpInputH + S(kCodeErrorGap);
        if (g_errBuf[0] != '\0')
        {
            const float errMaxW = S(kCodeStepPanelW) - 2.f * S(kCodePromptL);
            if (g_fontThanksCopy)
                ImGui::PushFont(g_fontThanksCopy);
            const float errW = ImGui::CalcTextSize(g_errBuf, nullptr, false, errMaxW).x;
            const float errX = (S(kCodeStepPanelW) - errW) * 0.5f;
            ImGui::SetCursorPos(ImVec2(errX, errY));
            ImGui::PushTextWrapPos(errX + errMaxW);
            ImGui::TextColored(g_sheetIsDark ? kErrorTextDark : kErrorText, "%s", g_errBuf);
            ImGui::PopTextWrapPos();
            if (g_fontThanksCopy)
                ImGui::PopFont();
        }

        // Back to the email step, for another address or a new code.
        PushButtonFont();
        const float startOverW = FitBtnW("Start over", kCodeStartOverW);
        ImGui::SetCursorPos(ImVec2((S(kCodeStepPanelW) - startOverW) * 0.5f, errY + S(kCodeErrorH)));
        const bool startOver = ImGui::Button("Start over", ImVec2(startOverW, S(36.f)));
        PopButtonFont();
        if (startOver)
        {
            g_wizardStep = 0;
            g_codeBuf[0] = '\0';
            g_errBuf[0] = '\0';
            g_focusEmailField = true;
        }

        ImGui::EndChild();
    }
    else
    {
        // Signed in: the closing panel. What the settings' Controls tab shows, as on the Mac
        // (TipsStepViewController.xib): the keyboard help on the left, the playlist browser top
        // right and the web remote below it; then Dream on!.
        g_emailFieldBorderActive = false;
        g_otpFieldBorderActive = false;

        const ImVec2 bodyAvail = ImGui::GetContentRegionAvail();
        const float panelW = bodyAvail.x < S(kThanksPanelW) ? bodyAvail.x : S(kThanksPanelW);
        const float centerPad = (bodyAvail.x - panelW) * 0.5f;

        const float innerW = panelW - 2.f * S(kThanksOuterPad);
        const float colW = (innerW - S(kThanksColGap)) * 0.5f;
        const float leftX = S(kThanksOuterPad);
        const float rightX = leftX + colW + S(kThanksColGap);
        const float sectionGap = S(8.f); // between the right column's two parts and the line between them
        const ImU32 sepU32 = ImGui::ColorConvertFloat4ToU32(ImGui::GetStyle().Colors[ImGuiCol_Border]);
        const ImGuiWindowFlags panelFlags = ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollbar |
                                            ImGuiWindowFlags_NoScrollWithMouse;
        const auto tex = [](ID3D11ShaderResourceView* srv) {
            return static_cast<ImTextureID>(reinterpret_cast<uintptr_t>(srv));
        };
        const bool showPlaylistImg = g_srvPlaylist && g_texPlaylistW > 0 && g_texPlaylistH > 0;

        const char* const kPlaylistCopy = ControlsHelp::kPlaylistText;
        const char* const kRemoteCopy = ControlsHelp::kRemoteText;
        const float keysW = colW - 2.f * S(kThanksCellPad);
        const float playlistWrapW =
            colW - S(kThanksCellPad) - S(kThanksTextImgGap) - S(kThanksPlaylistImg) - S(kThanksImgTrail);
        const float remoteWrapW = colW - 2.f * S(kThanksCellPad);

        // Measure: each column is as tall as its content, and both as tall as the taller.
        if (g_fontThanksCopy)
            ImGui::PushFont(g_fontThanksCopy);
        const float keysH = DrawKeysHelp(nullptr, ImVec2(0.f, 0.f), keysW, g_uiScale, tex(g_srvKeysArrows),
                                         tex(g_srvKeysSpeed), false);
        const float playlistTextH = ImGui::CalcTextSize(kPlaylistCopy, nullptr, false, playlistWrapW).y;
        const float remoteTextH = ImGui::CalcTextSize(kRemoteCopy, nullptr, false, remoteWrapW).y;
        if (g_fontThanksCopy)
            ImGui::PopFont();
        float playlistContentH = S(kThanksCellPad) + playlistTextH;
        if (showPlaylistImg)
            playlistContentH = (std::max)(playlistContentH, S(kThanksImgTop) + S(kThanksPlaylistImg));
        const float textToButton = S(12.f);
        const float playlistBtnY = playlistContentH + textToButton;
        const float playlistH = playlistBtnY + S(kThanksTipsBtnH) + S(kThanksBtnBottom);
        const float remoteMinH = S(kThanksCellPad) + remoteTextH + textToButton + S(kThanksTipsBtnH) +
                                 S(kThanksBtnBottom);
        const float columnH = (std::max)(2.f * S(kThanksCellPad) + keysH,
                                         playlistH + 2.f * sectionGap + 1.f + remoteMinH);

        const float panelH = columnH + S(kThanksDreamOnGap) + S(kThanksTipsBtnH) + S(kThanksBottomPad);
        const float topPad = CenteredPanelTopPad(bodyAvail.y, panelH);
        if (topPad > 0.f)
            ImGui::Dummy(ImVec2(0.f, topPad));
        if (centerPad > 0.f)
            ImGui::SetCursorPosX(ImGui::GetCursorPosX() + centerPad);

        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.f, 0.f));
        ImGui::BeginChild("tipsPanel", ImVec2(panelW, panelH), ImGuiChildFlags_None, panelFlags);
        ImDrawList* panelDl = ImGui::GetWindowDrawList();
        const ImVec2 panelPos = ImGui::GetWindowPos();

        // A button of the right column, centred in it at y.
        const auto tipButton = [&](const char* label, float minW, float y) {
            ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(S(8.f), S(3.f)));
            PushButtonFont();
            const float btnW = FitBtnW(label, minW);
            ImGui::SetCursorPos(ImVec2(rightX + (colW - btnW) * 0.5f, y));
            const bool clicked = ImGui::Button(label, ImVec2(btnW, S(kThanksTipsBtnH)));
            PopButtonFont();
            ImGui::PopStyleVar();
            return clicked;
        };

        if (g_fontThanksCopy)
            ImGui::PushFont(g_fontThanksCopy);

        // Left: the keyboard help.
        DrawKeysHelp(panelDl,
                     ImVec2(panelPos.x + leftX + S(kThanksCellPad), panelPos.y + S(kThanksCellPad)), keysW,
                     g_uiScale, tex(g_srvKeysArrows), tex(g_srvKeysSpeed));

        // Right, top: the playlist browser, its picture beside the text.
        ImGui::SetCursorPos(ImVec2(rightX + S(kThanksCellPad), S(kThanksCellPad)));
        ImGui::PushTextWrapPos(rightX + S(kThanksCellPad) + playlistWrapW);
        ImGui::TextWrapped("%s", kPlaylistCopy);
        ImGui::PopTextWrapPos();
        if (showPlaylistImg)
        {
            const ImVec2 imgMin(panelPos.x + rightX + colW - S(kThanksImgTrail) - S(kThanksPlaylistImg),
                                panelPos.y + S(kThanksImgTop));
            panelDl->AddImage(tex(g_srvPlaylist), imgMin,
                              ImVec2(imgMin.x + S(kThanksPlaylistImg), imgMin.y + S(kThanksPlaylistImg)));
        }

        // Right, below a line: the web remote, its button at the bottom of the column.
        const float lineY = playlistH + sectionGap;
        const float remoteY = lineY + 1.f + sectionGap;
        ImGui::SetCursorPos(ImVec2(rightX + S(kThanksCellPad), remoteY + S(kThanksCellPad)));
        ImGui::PushTextWrapPos(rightX + S(kThanksCellPad) + remoteWrapW);
        ImGui::TextWrapped("%s", kRemoteCopy);
        ImGui::PopTextWrapPos();

        if (g_fontThanksCopy)
            ImGui::PopFont();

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
        PushButtonFont();
        const float dreamW = FitBtnW("Dream on!", kThanksDreamOnMinW);
        ImGui::SetCursorPos(ImVec2((panelW - dreamW) * 0.5f, columnH + S(kThanksDreamOnGap)));
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(S(8.f), S(3.f)));
        PushAccentButtonColors();
        const bool dreamOn = ImGui::Button("Dream on!", ImVec2(dreamW, S(kThanksTipsBtnH)));
        PopAccentButtonColors();
        ImGui::PopStyleVar();
        PopButtonFont();
        if (dreamOn || DefaultButtonEnterPressed())
        {
            g_visible.store(false, std::memory_order_release);
            g_pendingImGuiShutdown.store(true, std::memory_order_release);
        }

        // Don't show this again, at the lower right: later sign-ins (after Sign out or Sign
        // in in the settings, which restart the app) close the wizard after the code.
        {
            const char* label = "Don't show this again";
            ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(S(3.f), S(3.f)));
            const float boxW = ImGui::GetFrameHeight() + ImGui::GetStyle().ItemInnerSpacing.x +
                               ImGui::CalcTextSize(label).x;
            ImGui::SetCursorPos(ImVec2(panelW - boxW - S(kThanksOuterPad),
                                       columnH + S(kThanksDreamOnGap) +
                                           (S(kThanksTipsBtnH) - ImGui::GetFrameHeight()) * 0.5f));
            if (ImGui::Checkbox(label, &g_skipTips))
            {
                g_Settings()->Set(kSkipTipsSetting, g_skipTips);
                g_Settings()->Storage()->Commit();
            }
            ImGui::PopStyleVar();
        }

        ImGui::EndChild(); // tipsPanel
        ImGui::PopStyleVar(); // WindowPadding 0,0
    }

    ImGui::EndChild(); // body (transparent; sheet bg shows through)

    DrawSkipFooter();

    ImGui::EndChild(); // "Welcome to Infinidream"
    ImGui::PopStyleColor(); // sheetBg for Welcome
    ImGui::PopStyleVar(); // dialog padding
    ImGui::End();
    ImGui::PopStyleColor();
    ImGui::PopStyleVar(); // host padding (0,0)
}

} // namespace

void FirstTimeSetupWin32_Register()
{
    ESSetShowFirstTimeSetupCallback(OnFirstTimeSetupRequested);
}

void FirstTimeSetupWin32_SetOverlayAllowed(bool allow)
{
    g_overlayAllowed.store(allow, std::memory_order_release);
    if (!allow)
    {
        g_showRequested.store(false, std::memory_order_release);
        g_visible.store(false, std::memory_order_release);
        ShutdownImGui();
        ApplyFirstTimeWizardPauseState(false);
    }
}

bool FirstTimeSetupWin32_IsWizardVisible()
{
    return g_visible.load(std::memory_order_acquire) &&
           g_imguiInitialized.load(std::memory_order_acquire);
}

bool FirstTimeSetupWin32_TryConsumeWndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam,
                                            LRESULT* outResult)
{
    if (!g_visible.load(std::memory_order_acquire) ||
        !g_imguiInitialized.load(std::memory_order_acquire))
        return false;

    if (g_imguiContext == nullptr)
        return false;

    ImGui::SetCurrentContext(g_imguiContext);

    const LRESULT r = ImGui_ImplWin32_WndProcHandler(hWnd, msg, wParam, lParam);
    if (r != 0)
    {
        if (outResult)
            *outResult = r;
        return true;
    }
    return false;
}

bool FirstTimeSetupWin32_RenderIfNeeded(ID3D11Device* device, ID3D11DeviceContext* ctx,
                                       ID3D11RenderTargetView* rtv, float viewportW, float viewportH)
{
    (void)device;

    if (!g_overlayAllowed.load(std::memory_order_acquire))
        return false;

    if (g_showRequested.load(std::memory_order_acquire))
    {
        if (TryInitImGui())
        {
            g_showRequested.store(false, std::memory_order_release);
            g_visible.store(true, std::memory_order_release);
            ResetWizardForShow();
            ApplyFirstTimeWizardPauseState(true);
        }
    }

    if (!g_visible.load(std::memory_order_acquire) || !g_imguiInitialized.load(std::memory_order_acquire))
        return false;

    PollWorkerResults();

    ImGui::SetCurrentContext(g_imguiContext);

    if (ThemeWin32::IsDark() != g_sheetIsDark)
        ApplySheetColors(ThemeWin32::IsDark());

    ImGui_ImplDX11_NewFrame();
    ImGui_ImplWin32_NewFrame();
    // Match the swap chain / viewport we render into (Win32 client rect can disagree during resize / DPI).
    ImGui::GetIO().DisplaySize = ImVec2(viewportW, viewportH);
    ImGui::NewFrame();

    DrawWizard();

    ImGui::Render();

    ID3D11RenderTargetView* rtvNonConst = rtv;
    ctx->OMSetRenderTargets(1, &rtvNonConst, nullptr);
    D3D11_VIEWPORT vp = {};
    vp.Width = viewportW;
    vp.Height = viewportH;
    vp.MinDepth = 0.f;
    vp.MaxDepth = 1.f;
    ctx->RSSetViewports(1, &vp);

    if (ImGui::GetDrawData() != nullptr)
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());

    if (g_pendingImGuiShutdown.exchange(false, std::memory_order_acq_rel))
    {
        ShutdownImGui();
        ApplyFirstTimeWizardPauseState(false);
    }

    return true;
}

#endif // WIN32
