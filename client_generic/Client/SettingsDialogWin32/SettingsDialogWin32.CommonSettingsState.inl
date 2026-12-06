static void CopySettingToBuf(const char* key, std::string_view fallback, char* outBuf, size_t outSize)
{
    const std::string value = g_Settings()->Get(key, std::string(fallback));
    std::strncpy(outBuf, value.c_str(), outSize - 1);
    outBuf[outSize - 1] = '\0';
}

static void LoadSettingsForShow()
{
    CopySettingToBuf("settings.generator.nickname", std::string(), g_nicknameBuf, sizeof g_nicknameBuf);
    g_codeBuf[0] = '\0';
    g_sentCode = false;
    g_justSignedOut = false;
    g_previousLoginEmailBuf[0] = '\0';
    g_hasPreviousLoginEmail = false;
    g_versionText = PlatformUtils::GetVersionLine();

    g_playerFps = g_Settings()->Get("settings.player.player_fps", 23.0);
    g_preserveAR = g_Settings()->Get("settings.player.preserve_AR", false);
    g_rotatePortrait = g_Settings()->Get("settings.player.rotate_portrait", false);
    g_spoutOutput = g_Settings()->Get("settings.player.spout_output", false);
    g_blackoutMonitors = g_Settings()->Get("settings.player.blackout_monitors", true);

    CopySettingToBuf("settings.content.sheepdir", std::string(), g_contentDirBuf, sizeof g_contentDirBuf);
    g_unlimitedCache = g_Settings()->Get("settings.content.unlimited_cache", false);
    g_cacheSizeGb = g_Settings()->Get("settings.content.cache_size", 10);
    if (g_cacheSizeGb <= 0)
    {
        g_cacheSizeGb = 10;
        g_unlimitedCache = true;
    }

    g_useProxy = g_Settings()->Get("settings.content.use_proxy", false);
    CopySettingToBuf("settings.content.proxy", std::string(), g_proxyHostBuf, sizeof g_proxyHostBuf);
    CopySettingToBuf("settings.content.proxy_username", std::string(), g_proxyLoginBuf, sizeof g_proxyLoginBuf);
    CopySettingToBuf("settings.content.proxy_password", std::string(), g_proxyPasswordBuf, sizeof g_proxyPasswordBuf);
    g_debugLog = g_Settings()->Get("settings.app.log", false);
    CopySettingToBuf("settings.content.server", ServerConfig::DEFAULT_DREAM_SERVER, g_serverBuf, sizeof g_serverBuf);

    g_keepScreensaverEnabled = g_Settings()->Get("settings.app.keep_screensaver_enabled", true);

    g_statusBuf[0] = '\0';
    AskNothing();
    LoadContentFolderField();
    RememberSavedValues();
}

static void SaveSettings()
{
    if (g_playerFps < 0.1)
        g_playerFps = 20.0;
    // A limit of 0 reads back as unlimited (LoadSettingsForShow): don't delete
    // everything for it, as raising it to 1 GB here did.

    g_Settings()->Set("settings.player.player_fps", g_playerFps);
    g_Settings()->Set("settings.player.DisplayMode", 2);
    g_Settings()->Set("settings.player.preserve_AR", g_preserveAR);
    g_Settings()->Set("settings.player.rotate_portrait", g_rotatePortrait);
    g_Settings()->Set("settings.player.spout_output", g_spoutOutput);
    g_Settings()->Set("settings.player.blackout_monitors", g_blackoutMonitors);

    // A new folder is used from the restart, which applies the storage limit there; a move
    // already applied it before moving. Applying it here would trim the old folder: gone
    // after a move, and no longer in use after Use As Is.
    const bool contentFolderChanged = ContentFolderChanged();

    // The field shows the folder in use when none was chosen: save it only if it changed.
    // The default folder is saved as none chosen, so it stays the default.
    if (ContentFolderChanged())
        g_Settings()->Set("settings.content.sheepdir", ContentFolderSetting());
    g_Settings()->Set("settings.content.unlimited_cache", g_unlimitedCache);
    g_Settings()->Set("settings.content.cache_size", g_cacheSizeGb);

    g_Settings()->Set("settings.content.use_proxy", g_useProxy);
    g_Settings()->Set("settings.content.proxy", std::string(g_proxyHostBuf));
    g_Settings()->Set("settings.content.proxy_username", std::string(g_proxyLoginBuf));
    g_Settings()->Set("settings.content.proxy_password", std::string(g_proxyPasswordBuf));
    g_Settings()->Set("settings.app.log", g_debugLog);
    g_Settings()->Set("settings.content.server", std::string(g_serverBuf));

    const bool keptScreensaverEnabled =
        g_Settings()->Get("settings.app.keep_screensaver_enabled", true);
    g_Settings()->Set("settings.app.keep_screensaver_enabled", g_keepScreensaverEnabled);
    g_Settings()->Set("settings.generator.nickname", std::string(g_nicknameBuf));
    g_Settings()->Storage()->Commit();

    // Turning it on takes effect now, not at the next app start (#892). Turning it off
    // leaves the system screensaver as it is: the app just stops reasserting it.
    if (g_keepScreensaverEnabled && !keptScreensaverEnabled && g_onKeepScreensaverEnabled)
        g_onKeepScreensaverEnabled();

    g_contentDirBaseline = g_contentDirBuf;
    RememberSavedValues();

    if (!contentFolderChanged && !g_unlimitedCache && g_cacheSizeGb > 0)
    {
        const std::uintmax_t cacheSize = static_cast<std::uintmax_t>(g_cacheSizeGb) * 1024ull * 1024ull * 1024ull;
        Cache::CacheManager::getInstance().resizeCache(cacheSize);
    }
}

static void ResetFormForShow()
{
    LoadSettingsForShow();
}
