// OK only when something changed, the questions OK may ask first (a lower storage limit,
// a new content folder), moving the content, and restarting to use it (#603, #925). The
// folder checks and the move itself are PathManager's, shared with the Mac and Linux.

// MARK: OK only when something changed

// Every value OK saves, except the email, which signing in saves itself.
static std::string EditableValues()
{
    char numbers[96];
    std::snprintf(numbers, sizeof numbers, "%.3f|%d%d%d%d|%d|%d|%d%d|%d", g_playerFps,
                  g_preserveAR, g_rotatePortrait, g_spoutOutput, g_blackoutMonitors,
                  g_unlimitedCache, g_cacheSizeGb, g_useProxy, g_debugLog,
                  g_keepScreensaverEnabled);
    return std::string(numbers) + "|" + g_contentDirBuf + "|" + g_proxyHostBuf + "|" +
           g_proxyLoginBuf + "|" + g_proxyPasswordBuf + "|" + g_serverBuf;
}

static std::string g_savedValues;          // as loaded or saved: OK is on when they differ
static std::string g_contentDirBaseline;   // the content folder field as loaded

static void RememberSavedValues()
{
    g_savedValues = EditableValues();
}

static bool SettingsChanged()
{
    return EditableValues() != g_savedValues;
}

// The content folder field: the folder chosen in the settings, or the one in use when
// none was chosen (the default).
static void LoadContentFolderField()
{
    if (g_contentDirBuf[0] == '\0' && g_Settings()->Root() != "?")
    {
        const std::string inUse = Cache::PathManager::getInstance().rootPath().string();
        std::strncpy(g_contentDirBuf, inUse.c_str(), sizeof g_contentDirBuf - 1);
        g_contentDirBuf[sizeof g_contentDirBuf - 1] = '\0';
    }
    g_contentDirBaseline = g_contentDirBuf;
}

static std::filesystem::path ChosenContentFolder()
{
    return std::filesystem::path(Utf8ToWidePath(g_contentDirBuf)).lexically_normal();
}

static bool ContentFolderChanged()
{
    return g_contentDirBuf[0] != '\0' && g_contentDirBaseline != g_contentDirBuf;
}

static std::string PathText(const std::filesystem::path& path)
{
    return WideToUtf8Path(path.wstring());
}

// MARK: The red lines on the Disk tab

struct DiskErrors
{
    std::string disk;    // the downloader's: full, or can't write
    std::string folder;  // the content folder in use, or the one just chosen
};

static DiskErrors CurrentDiskErrors()
{
    DiskErrors errors;
    // PathManager reads its folder once: not before the settings storage is up.
    if (g_Settings()->Root() == "?")
        return errors;
    auto& downloader = g_ContentDownloader().m_gDownloader;
    errors.disk = downloader.DiskErrorText();
    if (ContentFolderChanged())
        errors.folder = Cache::PathManager::checkFolder(ChosenContentFolder());
    else if (!Cache::PathManager::sameFolder(ChosenContentFolder(),
                                             Cache::PathManager::getInstance().rootPath()))
        // The problem found at startup, while the setting still names that folder. Once
        // it names the folder in use (e.g. after Use Default), there's nothing wrong. A
        // folder in use that can't be written still shows, as the downloader's line.
        errors.folder = Cache::PathManager::getInstance().folderError();
    // A folder that can't be written is the reason the downloader gives up too: say it once.
    if (!errors.folder.empty() &&
        downloader.GetDiskState() == ContentDownloader::DreamDownloader::DiskState::Unwritable)
        errors.disk.clear();
    return errors;
}

// MARK: Questions, as modal popups over the settings

enum class Ask
{
    None,
    StorageLimit,   // Delete Dreams / Cancel
    FolderError,    // OK
    Switch,         // Switch and Restart / Cancel
    Move,           // Move / Use As Is / Cancel
    Moving,         // progress, Cancel
    MoveError,      // OK
    Restarting,     // no buttons: the app is quitting
};

// A paragraph of the question, and the folder it's about, if any, on its own line below it.
// A path is never part of a sentence: ImGui only wraps at spaces, so a long one would wrap
// at an arbitrary character, and leave the full stop after it alone on the next line.
struct AskParagraph
{
    std::string text;
    std::string path;
};

static Ask g_ask = Ask::None;
static std::string g_askTitle;
static std::vector<AskParagraph> g_askParagraphs;

static bool AskingSomething()
{
    return g_ask != Ask::None;
}

static void AskUser(Ask ask, std::string title, std::vector<AskParagraph> paragraphs)
{
    g_ask = ask;
    g_askTitle = std::move(title);
    g_askParagraphs = std::move(paragraphs);
}

static void AskUser(Ask ask, std::string title, std::string message)
{
    std::vector<AskParagraph> paragraphs;
    if (!message.empty())
        paragraphs.push_back({std::move(message), ""});
    AskUser(ask, std::move(title), std::move(paragraphs));
}

static std::string FormatBytes(std::uintmax_t bytes)
{
    char text[32];
    const double gb = static_cast<double>(bytes) / 1e9;
    if (gb >= 1.0)
        std::snprintf(text, sizeof text, "%.1f GB", gb);
    else
        std::snprintf(text, sizeof text, "%.0f MB", static_cast<double>(bytes) / 1e6);
    return text;
}

// MARK: Moving the content (#603)

struct ContentMove
{
    std::thread thread;
    std::atomic<bool> cancel{false};
    std::atomic<bool> finished{false};
    std::atomic<std::uintmax_t> done{0};
    std::atomic<std::uintmax_t> total{0};
    Cache::PathManager::MoveResult result;  // once finished
    std::pair<std::string, int64_t> playing;  // to play again if it doesn't move
    bool wasDownloading = false;
};
static ContentMove g_move;

// The storage limit the form will save, in bytes; 0 for unlimited.
static std::uintmax_t FormStorageLimitBytes()
{
    if (g_unlimitedCache || g_cacheSizeGb <= 0)
        return 0;
    return static_cast<std::uintmax_t>(g_cacheSizeGb) * 1024ull * 1024ull * 1024ull;
}

// What the move will take: the content, less what a lower storage limit deletes first.
static std::uintmax_t ContentSizeToMove(const std::filesystem::path& from)
{
    const std::uintmax_t size = Cache::PathManager::contentSize(from);
    const std::uintmax_t limit = FormStorageLimitBytes();
    const std::uintmax_t evicted =
        limit ? Cache::CacheManager::getInstance().estimateEviction(limit).bytes : 0;
    return size > evicted ? size - evicted : 0;
}

static void StartContentMove(std::filesystem::path from, std::filesystem::path to)
{
    const std::uintmax_t limit = FormStorageLimitBytes();
    if (g_move.thread.joinable())
        g_move.thread.join();
    g_move.cancel = false;
    g_move.finished = false;
    g_move.done = 0;
    g_move.total = 0;
    g_move.result = {};
    AskUser(Ask::Moving, "Moving dreams", "");

    g_move.thread = std::thread([from = std::move(from), to = std::move(to), limit] {
        // Nothing may write to the folder, or hold a file open in it, while it moves:
        // Windows can't rename or delete an open file.
        auto& downloader = g_ContentDownloader().m_gDownloader;
        g_move.wasDownloading = downloader.IsRunning();
        downloader.StopFindingDreams();
        Cache::PathManager::getInstance().setContentMoving(true);
        g_move.playing = g_Player().ReleaseClips();
        // A lower storage limit, which OK already asked about, deletes dreams before the
        // move rather than after it, so the move takes only what's kept: otherwise it
        // may not fit in the new folder when the dreams to keep would.
        if (limit)
            Cache::CacheManager::getInstance().resizeCache(limit);
        g_move.result = Cache::PathManager::moveContent(
            from, to, [](std::uintmax_t done, std::uintmax_t total) {
                g_move.done = done;
                g_move.total = total;
                return !g_move.cancel.load();
            });
        g_move.finished = true;
    });
}

// MARK: Restarting

static std::wstring Base64(const std::string& bytes)
{
    static const char* digits = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::wstring out;
    for (size_t i = 0; i < bytes.size(); i += 3)
    {
        const uint32_t n = (static_cast<uint8_t>(bytes[i]) << 16) |
                           (i + 1 < bytes.size() ? static_cast<uint8_t>(bytes[i + 1]) << 8 : 0) |
                           (i + 2 < bytes.size() ? static_cast<uint8_t>(bytes[i + 2]) : 0);
        out += digits[(n >> 18) & 63];
        out += digits[(n >> 12) & 63];
        out += i + 1 < bytes.size() ? digits[(n >> 6) & 63] : '=';
        out += i + 2 < bytes.size() ? digits[n & 63] : '=';
    }
    return out;
}

// Starts this program again, with the same arguments, once this copy has exited and let
// go of the instance mutex; otherwise the new copy would find this one still running.
static bool ScheduleRelaunch()
{
    wchar_t exe[MAX_PATH];
    if (!GetModuleFileNameW(nullptr, exe, MAX_PATH))
        return false;
    const auto quoted = [](std::wstring text) {
        for (size_t at = 0; (at = text.find(L'\'', at)) != std::wstring::npos; at += 2)
            text.insert(at, 1, L'\'');
        return L"'" + text + L"'";
    };
    std::wstring script = L"Wait-Process -Id " + std::to_wstring(GetCurrentProcessId()) +
                          L" -ErrorAction SilentlyContinue; Start-Process -FilePath " +
                          quoted(exe);
    const std::wstring args = PathGetArgsW(GetCommandLineW());
    if (!args.empty())
        script += L" -ArgumentList " + quoted(args);
    // -EncodedCommand takes UTF-16LE in base64, which saves quoting the paths for cmd.
    const std::string utf16(reinterpret_cast<const char*>(script.data()),
                            script.size() * sizeof(wchar_t));
    std::wstring command = L"powershell.exe -NoProfile -NonInteractive -WindowStyle Hidden "
                           L"-EncodedCommand " + Base64(utf16);

    STARTUPINFOW startup = {sizeof startup};
    PROCESS_INFORMATION process = {};
    if (!CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                        nullptr, nullptr, &startup, &process))
    {
        g_Log->Error("Couldn't arrange the restart: error %lu", GetLastError());
        return false;
    }
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    return true;
}

static void SaveSettings();

// Saves the settings, the new content folder among them, and restarts to use it: the
// content folder is only read at startup.
static void SaveAndRestart()
{
    SaveSettings();
    g_Log->Info("Content folder changed to %s; restarting", g_contentDirBuf);
    if (!ScheduleRelaunch())
    {
        AskUser(Ask::MoveError, "Restart infinidream",
                "The new content folder is saved. Quit infinidream and open it again to use it.");
        return;
    }
    AskUser(Ask::Restarting, "Restarting", "infinidream is restarting to use the new folder.");
    if (auto* dx = TryGetDx11Display())
        if (HWND hwnd = dx->GetWindowHandle())
            PostMessageW(hwnd, WM_CLOSE, 0, 0);
}

// MARK: What OK asks

static void CloseDialog(bool saveBeforeClose);

// A new content folder takes effect on a restart, after its dreams are moved there or
// not, as the user chooses.
static void ConfirmContentFolderThenClose()
{
    if (!ContentFolderChanged())
    {
        CloseDialog(true);
        return;
    }
    const std::filesystem::path to = ChosenContentFolder();
    const std::filesystem::path from = Cache::PathManager::getInstance().rootPath();
    // The folder in use (the default one, when the chosen one went missing): nothing to
    // move, and no restart needed.
    if (Cache::PathManager::sameFolder(from, to))
    {
        CloseDialog(true);
        return;
    }
    if (const std::string error = Cache::PathManager::checkFolder(to); !error.empty())
    {
        AskUser(Ask::FolderError, "Can't use that content folder", error);
        return;
    }
    if (Cache::PathManager::hasContent(to))
    {
        // Dreams can't be merged into another collection, so it's that folder as it is.
        AskUser(Ask::Switch, "Switch to a folder that already has dreams?",
                {{"This folder already has infinidream dreams in it:", PathText(to)},
                 {"infinidream will restart and use them. Your current dreams stay in:",
                  PathText(from)}});
        return;
    }
    if (const std::string error = Cache::PathManager::checkMoveDestination(from, to);
        !error.empty())
    {
        AskUser(Ask::FolderError, "Can't use that content folder", error);
        return;
    }
    AskUser(Ask::Move, "Move your dreams?",
            {{"\"Move\" takes your downloaded dreams (" +
                  FormatBytes(ContentSizeToMove(from)) + ") to:",
              PathText(to)},
             {"\"Use As Is\" starts fresh there and leaves your current dreams in:", PathText(from)},
             {"Either way, infinidream restarts to use the new folder.", ""}});
}

// OK: asks before a lower storage limit deletes dreams, then before changing the content
// folder. Either can be cancelled, which leaves the settings open.
static void OkPressed()
{
    if (AskingSomething())
        return;
    const bool wasUnlimited = g_Settings()->Get("settings.content.unlimited_cache", false) ||
                              g_Settings()->Get("settings.content.cache_size", 10) <= 0;
    const int oldLimitGb = g_Settings()->Get("settings.content.cache_size", 10);
    // A limit of 0 means unlimited, and only a lower limit deletes anything.
    if (!g_unlimitedCache && g_cacheSizeGb > 0 && (wasUnlimited || g_cacheSizeGb < oldLimitGb))
    {
        const auto estimate = Cache::CacheManager::getInstance().estimateEviction(
            static_cast<std::uintmax_t>(g_cacheSizeGb) * 1024ull * 1024ull * 1024ull);
        if (estimate.dreams > 0)
        {
            char message[256];
            std::snprintf(message, sizeof message,
                          "A storage limit of %d GB deletes about %zu %s (%s), oldest first. "
                          "They download again when they next play.",
                          g_cacheSizeGb, estimate.dreams, estimate.dreams == 1 ? "dream" : "dreams",
                          FormatBytes(estimate.bytes).c_str());
            AskUser(Ask::StorageLimit, "Delete downloaded dreams?", message);
            return;
        }
    }
    ConfirmContentFolderThenClose();
}

static void RevertContentFolder()
{
    std::strncpy(g_contentDirBuf, g_contentDirBaseline.c_str(), sizeof g_contentDirBuf - 1);
    g_contentDirBuf[sizeof g_contentDirBuf - 1] = '\0';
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

static bool AskButton(const char* label, bool primary, float width)
{
    if (primary)
    {
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.00f, 0.48f, 1.00f, 1.00f));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.10f, 0.56f, 1.00f, 1.00f));
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.00f, 0.40f, 0.86f, 1.00f));
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.f, 1.f, 1.f, 1.f));
    }
    const bool pressed = ImGui::Button(label, ImVec2(width, S(26.f)));
    if (primary)
        ImGui::PopStyleColor(4);
    return pressed;
}

// Right-aligned buttons; returns the index pressed, or -1. Return presses the first
// (unless returnKey is false), Escape the last.
static int AskButtons(std::initializer_list<const char*> labels, bool returnKey = true)
{
    const float width = S(118.f);
    const float gap = ImGui::GetStyle().ItemSpacing.x;
    const float all = labels.size() * width + (labels.size() - 1) * gap;
    ImGui::SetCursorPosX(ImGui::GetWindowContentRegionMax().x - all);
    int pressed = -1;
    int index = 0;
    for (const char* label : labels)
    {
        if (index > 0)
            ImGui::SameLine(0.f, gap);
        if (AskButton(label, index == 0, width))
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

static void FinishContentMove()
{
    g_move.thread.join();
    if (g_move.result.ok)
    {
        // The clips are closed, so quitting won't record where playback was: record it
        // here, for the restart to resume from.
        if (!g_move.playing.first.empty())
        {
            g_Settings()->Set("settings.content.last_played_uuid", g_move.playing.first);
            g_Settings()->Set("settings.content.last_played_frame",
                              static_cast<uint64_t>(std::max<int64_t>(0, g_move.playing.second)));
        }
        SaveAndRestart();
        return;
    }
    // Everything is where it was: play again and download again.
    Cache::PathManager::getInstance().setContentMoving(false);
    if (!g_move.playing.first.empty())
        g_Player().EnqueuePlayDream(g_move.playing.first, g_move.playing.second);
    if (g_move.wasDownloading)
        g_ContentDownloader().m_gDownloader.FindDreamsToDownload();
    if (g_move.result.cancelled)
        g_ask = Ask::None;
    else
    {
        const auto& result = g_move.result;
        const char* title = result.noSpace ? "Not Enough Disk Space" : "Couldn't move the dreams";
        if (result.errorLead.empty())
            AskUser(Ask::MoveError, title, result.error);
        else
            AskUser(Ask::MoveError, title,
                    {{result.errorLead, PathText(result.errorPath)}, {result.errorDetail, ""}});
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
    const float width = std::min(S(440.f), viewportW - S(40.f));
    ImGui::SetNextWindowSize(ImVec2(width, 0.f));
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Always,
                            ImVec2(0.5f, 0.5f));
    if (ImGui::BeginPopupModal(id, nullptr,
                               ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                                   ImGuiWindowFlags_NoMove | ImGuiWindowFlags_AlwaysAutoResize))
    {
        // The title, larger than the bold headings in the settings (17), with room below it.
        ImGui::PushFont(g_boldUiFont, S(21.f));
        ImGui::TextWrapped("%s", g_askTitle.c_str());
        ImGui::PopFont();
        ImGui::Dummy(ImVec2(0.f, S(4.f)));
        for (size_t i = 0; i < g_askParagraphs.size(); i++)
        {
            if (i > 0)
                ImGui::Spacing();
            const AskParagraph& paragraph = g_askParagraphs[i];
            ImGui::TextWrapped("%s", paragraph.text.c_str());
            if (!paragraph.path.empty())
                DrawPathLine(paragraph.path);
        }
        ImGui::Spacing();

        const Ask asked = g_ask;
        switch (asked)
        {
        case Ask::StorageLimit:
            if (const int pressed = AskButtons({"Delete Dreams", "Cancel"}); pressed == 0)
            {
                g_ask = Ask::None;
                ConfirmContentFolderThenClose();
            }
            else if (pressed == 1)
                g_ask = Ask::None;
            break;
        case Ask::FolderError:
        case Ask::MoveError:
            if (AskButtons({"OK"}) == 0)
                g_ask = Ask::None;
            break;
        case Ask::Switch:
            if (const int pressed = AskButtons({"Switch and Restart", "Cancel"}); pressed == 0)
                SaveAndRestart();
            else if (pressed == 1)
            {
                RevertContentFolder();
                g_ask = Ask::None;
            }
            break;
        case Ask::Move:
            if (const int pressed = AskButtons({"Move", "Use As Is", "Cancel"}); pressed == 0)
                StartContentMove(Cache::PathManager::getInstance().rootPath(),
                                 ChosenContentFolder());
            else if (pressed == 1)
                SaveAndRestart();
            else if (pressed == 2)
            {
                RevertContentFolder();
                g_ask = Ask::None;
            }
            break;
        case Ask::Moving:
        {
            const std::uintmax_t total = g_move.total.load();
            const std::uintmax_t done = g_move.done.load();
            const bool cancelling = g_move.cancel.load();
            const std::string label = cancelling ? "Cancelling..."
                                      : total ? "Moving dreams... " + FormatBytes(done) + " of " +
                                                    FormatBytes(total)
                                              : "Moving dreams...";
            ImGui::TextUnformatted(label.c_str());
            ImGui::ProgressBar(total ? static_cast<float>(done) / static_cast<float>(total) : 0.f,
                               ImVec2(-1.f, S(8.f)), "");
            ImGui::BeginDisabled(cancelling);
            if (AskButtons({"Cancel"}, /*returnKey=*/false) == 0)
                g_move.cancel = true;
            ImGui::EndDisabled();
            if (g_move.finished.load())
                FinishContentMove();
            break;
        }
        case Ask::Restarting:
        case Ask::None:
            break;
        }
        if (!AskingSomething())
            ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }
    ImGui::PopStyleColor(7);
    ImGui::PopStyleVar(4);
}
