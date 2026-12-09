// The ImGui settings dialogs' (Windows and Linux) side of changing the content folder and
// lowering the storage limit (#603, #925): the questions OK asks, drawn as modal popups
// over the settings, the move's progress, and the restart. What to ask and the move itself
// are ContentFolderChange's, shared with the Mac.
//
// The including dialog defines first: S(), Palette(), g_boldUiFont, g_contentDirBuf,
// g_unlimitedCache, g_cacheSizeGb, and
//   std::filesystem::path PathFromText(const char* utf8);
//   std::string PathText(const std::filesystem::path& path);   // UTF-8
//   void QuitToRestart();   // closes the app once the restart is arranged
//   void StartSignOut();    // signs out off the UI thread; then calls RestartToSignIn()
// and, after including this, SaveSettings() and CloseDialog(bool save). It includes
// ContentFolderChange.h at the top of the file, outside any namespace: this is included
// inside the dialog's anonymous namespace.

namespace CFC = ContentFolderChange;

// MARK: The content folder field

static std::string g_contentDirBaseline;  // the content folder field as loaded

// The content folder field: the folder chosen in the settings, or the one in use when none
// was chosen (the default).
static void LoadContentFolderField()
{
    if (g_contentDirBuf[0] == '\0' && g_Settings()->Root() != "?")
    {
        const std::string inUse = PathText(Cache::PathManager::getInstance().rootPath());
        std::strncpy(g_contentDirBuf, inUse.c_str(), sizeof g_contentDirBuf - 1);
        g_contentDirBuf[sizeof g_contentDirBuf - 1] = '\0';
    }
    g_contentDirBaseline = g_contentDirBuf;
}

static std::filesystem::path ChosenContentFolder()
{
    return PathFromText(g_contentDirBuf).lexically_normal();
}

static bool ContentFolderChanged()
{
    return g_contentDirBuf[0] != '\0' && g_contentDirBaseline != g_contentDirBuf;
}

static void SetContentFolderField(const std::filesystem::path& folder)
{
    const std::string text = PathText(folder);
    std::strncpy(g_contentDirBuf, text.c_str(), sizeof g_contentDirBuf - 1);
    g_contentDirBuf[sizeof g_contentDirBuf - 1] = '\0';
}

static void RevertContentFolder()
{
    std::strncpy(g_contentDirBuf, g_contentDirBaseline.c_str(), sizeof g_contentDirBuf - 1);
    g_contentDirBuf[sizeof g_contentDirBuf - 1] = '\0';
}

// The value SaveSettings stores for the folder, if the field changed: the default folder
// is saved as none chosen, so it keeps following the default.
static std::string ContentFolderSetting()
{
    return CFC::SettingToSave(ChosenContentFolder(), g_contentDirBuf);
}

// The Disk tab's red lines, and the space the dreams take, are drawn every frame, but worked
// out at most once a second (or when the folder field changes): checking a folder that was
// typed in writes and deletes a test file in it, and the size walks the whole video folder,
// so doing that 60 times a second stalled on a hard disk, a NAS or a sleeping USB drive
// (code review L25).
constexpr std::chrono::seconds kDiskTabRefresh{1};

static CFC::DiskErrors CurrentDiskErrors()
{
    static CFC::DiskErrors s_errors;
    static std::filesystem::path s_chosen;
    static bool s_edited = false;
    static std::chrono::steady_clock::time_point s_checked;
    const auto now = std::chrono::steady_clock::now();
    std::filesystem::path chosen = ChosenContentFolder();
    const bool edited = ContentFolderChanged();
    if (s_checked == std::chrono::steady_clock::time_point{} || now - s_checked >= kDiskTabRefresh ||
        chosen != s_chosen || edited != s_edited)
    {
        s_errors = CFC::CurrentDiskErrors(chosen, edited);
        s_chosen = std::move(chosen);
        s_edited = edited;
        s_checked = now;
    }
    return s_errors;
}

// The space the cached dreams take, in GB, as of at most a second ago.
static double CacheSizeGb()
{
    static double s_gb = 0.0;
    static std::chrono::steady_clock::time_point s_measured;
    const auto now = std::chrono::steady_clock::now();
    if (s_measured == std::chrono::steady_clock::time_point{} || now - s_measured >= kDiskTabRefresh)
    {
        s_gb = Cache::CacheManager::getInstance().getCacheSize();
        s_measured = now;
    }
    return s_gb;
}

static std::uintmax_t FormStorageLimitBytes()
{
    return CFC::StorageLimitBytes(g_unlimitedCache, g_cacheSizeGb);
}

// MARK: Questions, as modal popups over the settings

enum class Asking
{
    None,
    Question,    // g_question, with its buttons
    Moving,      // progress, Cancel
    SignOut,     // "Sign out?": Sign Out and Restart, Cancel
    SigningOut,  // no buttons: the sign-out request is out
    Restarting,  // no buttons: the app is quitting
};

static Asking g_asking = Asking::None;
static CFC::Question g_question;
static CFC::Move g_move;

static bool AskingSomething()
{
    return g_asking != Asking::None;
}

static void AskUser(CFC::Question question)
{
    g_question = std::move(question);
    g_asking = g_question.ask == CFC::Ask::None ? Asking::None : Asking::Question;
}

static void AskNothing()
{
    g_asking = Asking::None;
    g_question = {};
}

static void SaveSettings();
static void CloseDialog(bool saveBeforeClose);

// Saves the settings, the new content folder among them, and restarts to use it: the
// content folder is only read at startup.
static void SaveAndRestart()
{
    SaveSettings();
    g_Log->Info("Content folder changed to %s; restarting", g_contentDirBuf);
    if (!CFC::ScheduleRelaunch())
    {
        AskUser({CFC::Ask::MoveError, "Restart infinidream",
                 {{"The new storage location is saved. Quit infinidream and open it again to "
                   "use it.", {}}}});
        return;
    }
    g_asking = Asking::Restarting;
    g_question = {CFC::Ask::None, "Restarting",
                  {{"infinidream is restarting to use the new folder.", {}}}};
    QuitToRestart();
}

// MARK: Signing out

// Sign out restarts the app, which then opens the first-run wizard to sign in again: the
// wizard is the one place to sign in, so the settings have no sign-in form of their own.
static void StartSignOut();

static void AskToSignOut()
{
    g_asking = Asking::SignOut;
    g_question = {CFC::Ask::None, "Sign out?",
                  {{"infinidream will restart, and then you can sign in.", {}}}};
}

// Restarts, so the wizard opens to sign in: while signed out, it opens at startup. If the
// restart can't be arranged, asks the user to quit and open the app again.
static void RestartToSignIn()
{
    g_Log->Info("Restarting to sign in");
    if (!CFC::ScheduleRelaunch())
    {
        AskUser({CFC::Ask::MoveError, "Restart infinidream",
                 {{"Quit infinidream and open it again to sign in.", {}}}});
        return;
    }
    g_asking = Asking::Restarting;
    g_question = {CFC::Ask::None, "Restarting",
                  {{"infinidream is restarting so you can sign in.", {}}}};
    QuitToRestart();
}

// A new content folder takes effect on a restart, after its dreams are moved there or not,
// as the user chooses.
static void ConfirmContentFolderThenClose()
{
    if (!ContentFolderChanged())
    {
        CloseDialog(true);
        return;
    }
    CFC::Question question = CFC::AskAboutFolder(ChosenContentFolder(), FormStorageLimitBytes());
    if (question.ask == CFC::Ask::None)
        CloseDialog(true);
    else
        AskUser(std::move(question));
}

// OK: asks before a lower storage limit deletes dreams, then before changing the content
// folder. Either can be cancelled, which leaves the settings open.
static void OkPressed()
{
    if (AskingSomething())
        return;
    CFC::Question question = CFC::AskAboutStorageLimit(g_unlimitedCache, g_cacheSizeGb);
    if (question.ask != CFC::Ask::None)
    {
        AskUser(std::move(question));
        return;
    }
    ConfirmContentFolderThenClose();
}

static void StartContentMove()
{
    g_asking = Asking::Moving;
    g_question = {CFC::Ask::None, "Moving dreams", {}};
    CFC::PlaybackHooks hooks;
#ifdef _WIN32
    // Windows can't move or delete a file that's open: the player closes its clips first,
    // and plays again if the move fails. Linux, like the Mac, moves open files, and keeps
    // playing: ReleaseClips there tears down Vulkan resources from this thread while the
    // render thread uses the same queue, which hung the GPU.
    hooks = {[] { return g_Player().ReleaseClips(); },
             [](const std::string& uuid, int64_t frame) {
                 g_Player().EnqueuePlayDream(uuid, frame);
             }};
#endif
    g_move.Start(Cache::PathManager::getInstance().rootPath(), ChosenContentFolder(),
                 FormStorageLimitBytes(), std::move(hooks));
}

static void FinishContentMove()
{
    CFC::Question error;
    if (g_move.Finish(error))
        SaveAndRestart();
    else if (error.ask == CFC::Ask::None)
        AskNothing();
    else
        AskUser(std::move(error));
}

// MARK: Drawing the question

static bool IsPathSeparator(char c)
{
    return c == '\\' || c == '/';
}

// The path, shortened to fit `width` as Windows shortens one (DT_PATH_ELLIPSIS): it keeps
// the start and the last folder and drops whole folders from the middle, so
// "C:\Users\scott\...\dreams". If even "C:\...\dreams" is too wide, the end of it.
static std::string FitPath(const std::string& path, float width)
{
    const auto fits = [width](const std::string& text) {
        return ImGui::CalcTextSize(text.c_str()).x <= width;
    };
    if (fits(path))
        return path;
    static const std::string dots = "...";

    // The last folder, from the separator before it (a trailing separator stays with it).
    size_t end = path.size();
    while (end > 0 && IsPathSeparator(path[end - 1]))
        end--;
    size_t last = end;
    while (last > 0 && !IsPathSeparator(path[last - 1]))
        last--;
    const std::string tail = last > 0 ? path.substr(last - 1) : path;

    // Drop folders from the middle, one at a time, keeping as much of the start as fits.
    if (last > 1)
        for (size_t cut = last - 1; cut > 0;)
        {
            while (cut > 0 && !IsPathSeparator(path[cut - 1]))
                cut--;
            if (cut == 0)
                break;
            // path[cut - 1] is a separator, kept: "C:\Users\" + "..." + "\dreams".
            if (const std::string shown = path.substr(0, cut) + dots + tail; fits(shown))
                return shown;
            cut--;
        }

    // The end of the last folder, cut at a character (UTF-8) boundary.
    for (size_t from = 0; from < tail.size(); from++)
        if ((static_cast<unsigned char>(tail[from]) & 0xC0) != 0x80)
            if (const std::string shown = dots + tail.substr(from); fits(shown))
                return shown;
    return dots;
}

// A folder, indented on its own line, never more than one line: shortened when it doesn't
// fit, with the whole path on hover.
static void DrawPathLine(const std::string& path)
{
    const float indent = S(16.f);
    ImGui::Indent(indent);
    const std::string shown = FitPath(path, ImGui::GetContentRegionAvail().x);
    ImGui::TextUnformatted(shown.c_str());
    if (shown != path && ImGui::IsItemHovered() && ImGui::BeginTooltip())
    {
        ImGui::PushTextWrapPos(ImGui::GetMainViewport()->WorkSize.x * 0.6f);
        ImGui::TextUnformatted(path.c_str());
        ImGui::PopTextWrapPos();
        ImGui::EndTooltip();
    }
    ImGui::Unindent(indent);
}

// A question's button: 118 wide at least, wider for a long label in a large font (the
// Linux dialog's text is larger than Windows'), and tall enough for the font.
static float AskButtonWidth(const char* label)
{
    return std::max(S(118.f), ImGui::CalcTextSize(label).x + S(28.f));
}

static float AskButtonHeight()
{
    return std::max(S(26.f), ImGui::GetFontSize() + S(10.f));
}

static float AskButtonsWidth(std::initializer_list<const char*> labels)
{
    float all = 0.f;
    for (const char* label : labels)
        all += AskButtonWidth(label);
    return all + (labels.size() - 1) * ImGui::GetStyle().ItemSpacing.x;
}

// The buttons of each question, in order; the first is the default (Return), the last
// Escape.
static constexpr std::initializer_list<const char*> kStorageLimitButtons = {"Delete Dreams", "Cancel"};
static constexpr std::initializer_list<const char*> kOkButton = {"OK"};
static constexpr std::initializer_list<const char*> kSwitchButtons = {"Switch and Restart", "Cancel"};
static constexpr std::initializer_list<const char*> kMoveButtons = {"Move", "Use As Is", "Cancel"};
static constexpr std::initializer_list<const char*> kMovingButtons = {"Cancel"};
static constexpr std::initializer_list<const char*> kSignOutButtons = {"Sign Out and Restart", "Cancel"};

static std::initializer_list<const char*> CurrentAskButtons()
{
    if (g_asking == Asking::Moving)
        return kMovingButtons;
    if (g_asking == Asking::SignOut)
        return kSignOutButtons;
    if (g_asking != Asking::Question)
        return {};
    switch (g_question.ask)
    {
    case CFC::Ask::StorageLimit: return kStorageLimitButtons;
    case CFC::Ask::Switch: return kSwitchButtons;
    case CFC::Ask::Move: return kMoveButtons;
    case CFC::Ask::FolderError:
    case CFC::Ask::MoveError: return kOkButton;
    case CFC::Ask::None: break;
    }
    return {};
}

static bool AskButton(const char* label, bool primary, float width)
{
    if (primary)
    {
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.00f, 0.48f, 1.00f, 1.00f));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.10f, 0.56f, 1.00f, 1.00f));
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.00f, 0.40f, 0.86f, 1.00f));
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.f, 1.f, 1.f, 1.f));
    }
    const bool pressed = ImGui::Button(label, ImVec2(width, AskButtonHeight()));
    if (primary)
        ImGui::PopStyleColor(4);
    return pressed;
}

// Right-aligned buttons; returns the index pressed, or -1. Return presses the first
// (unless returnKey is false), Escape the last.
static int AskButtons(std::initializer_list<const char*> labels, bool returnKey = true)
{
    const float gap = ImGui::GetStyle().ItemSpacing.x;
    ImGui::SetCursorPosX(ImGui::GetWindowContentRegionMax().x - AskButtonsWidth(labels));
    int pressed = -1;
    int index = 0;
    for (const char* label : labels)
    {
        if (index > 0)
            ImGui::SameLine(0.f, gap);
        if (AskButton(label, index == 0, AskButtonWidth(label)))
            pressed = index;
        index++;
    }
    if (returnKey && (ImGui::IsKeyPressed(ImGuiKey_Enter, false) ||
                      ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false)))
        pressed = 0;
    if (ImGui::IsKeyPressed(ImGuiKey_Escape, false))
        pressed = static_cast<int>(labels.size()) - 1;
    return pressed;
}

// The buttons of the question asked, and what each does.
static void DrawQuestionButtons()
{
    switch (g_question.ask)
    {
    case CFC::Ask::StorageLimit:
        if (const int pressed = AskButtons(kStorageLimitButtons); pressed == 0)
        {
            AskNothing();
            ConfirmContentFolderThenClose();
        }
        else if (pressed == 1)
            AskNothing();
        break;
    case CFC::Ask::FolderError:
    case CFC::Ask::MoveError:
        if (AskButtons(kOkButton) == 0)
            AskNothing();
        break;
    case CFC::Ask::Switch:
        if (const int pressed = AskButtons(kSwitchButtons); pressed == 0)
            SaveAndRestart();
        else if (pressed == 1)
        {
            RevertContentFolder();
            AskNothing();
        }
        break;
    case CFC::Ask::Move:
        if (const int pressed = AskButtons(kMoveButtons); pressed == 0)
            StartContentMove();
        else if (pressed == 1)
            SaveAndRestart();
        else if (pressed == 2)
        {
            RevertContentFolder();
            AskNothing();
        }
        break;
    case CFC::Ask::None:
        break;
    }
}

static void DrawAskPopup(float viewportW)
{
    if (!AskingSomething())
        return;
    const char* id = "##settings_ask";
    if (!ImGui::IsPopupOpen(id))
        ImGui::OpenPopup(id);

    const SettingsPalette& palette = Palette();
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, S(10.f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(S(20.f), S(18.f)));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, S(6.f));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(S(8.f), S(10.f)));
    ImGui::PushStyleColor(ImGuiCol_PopupBg, palette.windowBg);
    ImGui::PushStyleColor(ImGuiCol_Border, palette.border);
    ImGui::PushStyleColor(ImGuiCol_Text, palette.text);
    ImGui::PushStyleColor(ImGuiCol_Button, palette.button);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, palette.buttonHovered);
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, palette.buttonActive);
    ImGui::PushStyleColor(ImGuiCol_ModalWindowDimBg, ImVec4(0.f, 0.f, 0.f, 0.25f));
    // Wide enough for the buttons, which are wider in a large font.
    const std::initializer_list<const char*> buttons = CurrentAskButtons();
    const float buttonsWidth = buttons.size() ? AskButtonsWidth(buttons) : 0.f;
    const float width = std::min(std::max(S(440.f), buttonsWidth + 2.f * S(20.f)),
                                 viewportW - S(40.f));
    ImGui::SetNextWindowSize(ImVec2(width, 0.f));
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Always,
                            ImVec2(0.5f, 0.5f));
    if (ImGui::BeginPopupModal(id, nullptr,
                               ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                                   ImGuiWindowFlags_NoMove | ImGuiWindowFlags_AlwaysAutoResize))
    {
        // The title, larger than the bold headings in the settings (17), with room below it.
        ImGui::PushFont(g_boldUiFont, S(21.f));
        ImGui::TextWrapped("%s", g_question.title.c_str());
        ImGui::PopFont();
        ImGui::Dummy(ImVec2(0.f, S(4.f)));
        for (size_t i = 0; i < g_question.paragraphs.size(); i++)
        {
            if (i > 0)
                ImGui::Spacing();
            const CFC::Paragraph& paragraph = g_question.paragraphs[i];
            ImGui::TextWrapped("%s", paragraph.text.c_str());
            if (!paragraph.path.empty())
                DrawPathLine(PathText(paragraph.path));
        }
        ImGui::Spacing();

        switch (g_asking)
        {
        case Asking::Question:
            DrawQuestionButtons();
            break;
        case Asking::Moving:
        {
            ImGui::TextUnformatted(g_move.ProgressText().c_str());
            ImGui::ProgressBar(g_move.Fraction(), ImVec2(-1.f, S(8.f)), "");
            ImGui::BeginDisabled(g_move.Cancelling());
            if (AskButtons(kMovingButtons, /*returnKey=*/false) == 0)
                g_move.Cancel();
            ImGui::EndDisabled();
            if (g_move.Finished())
                FinishContentMove();
            break;
        }
        case Asking::SignOut:
            if (const int pressed = AskButtons(kSignOutButtons); pressed == 0)
            {
                g_asking = Asking::SigningOut;
                g_question = {CFC::Ask::None, "Signing out", {{"Signing out...", {}}}};
                StartSignOut();
            }
            else if (pressed == 1)
                AskNothing();
            break;
        case Asking::SigningOut:
        case Asking::Restarting:
        case Asking::None:
            break;
        }
        if (!AskingSomething())
            ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }
    ImGui::PopStyleColor(7);
    ImGui::PopStyleVar(4);
}
