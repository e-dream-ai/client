// OK only when something changed, and the hooks the shared content-folder
// flow needs (SettingsDialogImGui.ContentFolder.inl, shared with Windows): the questions OK
// may ask first (a lower storage limit, a new content folder), moving the content, and
// restarting to use it (#603, #925).

// MARK: Hooks for the shared flow

static std::filesystem::path PathFromText(const char* utf8)
{
    return std::filesystem::path(utf8);
}

static std::string PathText(const std::filesystem::path& path)
{
    return path.string();
}

// Closes the app once the restart is arranged.
static void QuitToRestart()
{
    ESRequestQuit();
}

#include "../SettingsDialogImGui.ContentFolder.inl"

// MARK: OK only when something changed

// Every value OK saves, except the email, which signing in saves itself.
static std::string EditableValues()
{
    char numbers[96];
    std::snprintf(numbers, sizeof numbers, "%.3f|%d%d|%d|%d|%d%d", g_playerFps, g_preserveAR,
                  g_rotatePortrait, g_unlimitedCache, g_cacheSizeGb, g_useProxy, g_debugLog);
    return std::string(numbers) + "|" + g_contentDirBuf + "|" + g_proxyHostBuf + "|" +
           g_proxyLoginBuf + "|" + g_proxyPasswordBuf + "|" + g_serverBuf;
}

static std::string g_savedValues;  // as loaded or saved: OK is on when they differ

static void RememberSavedValues()
{
    g_savedValues = EditableValues();
}

static bool SettingsChanged()
{
    return EditableValues() != g_savedValues;
}
