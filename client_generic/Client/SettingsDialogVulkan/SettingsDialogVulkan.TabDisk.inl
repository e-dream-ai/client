// Disk tab — mirrors SettingsDialogWin32.TabDisk.inl. The content folder is typed: there's
// no folder picker on Linux yet (#949).

const float contentWidth = ImGui::GetContentRegionAvail().x;
// Two rows: the header with Use Default at its right, then the input.
const float groupTop = S(14.f);
const float stackedButtonGap = S(10.f);
const float fieldRowY = groupTop + ImGui::GetFrameHeight() + stackedButtonGap;
const float groupHeight = fieldRowY + ImGui::GetFrameHeight() + S(16.f);
const float useDefaultWidth = S(118.f);
const float horizontalInset = S(16.f);
const float bottomBorderReserve = S(2.f);  // so the box's bottom border isn't clipped
const float limitBoxH = S(132.f);
// The top section is as tall as the storage limit box, or the text beside it if that's
// taller (a red line or two): as drawn last frame.
static float s_leftColumnBottom = 0.f;
const float cacheGroupHeight = std::max(limitBoxH + S(2.f), s_leftColumnBottom + S(4.f));

ImGui::BeginChild("disk_cache_group", ImVec2(contentWidth, cacheGroupHeight), false,
                  ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);

const float bodyInset = S(18.f);
const float colGap = S(20.f);
const float rightColW = S(200.f);
const float leftColW = contentWidth - rightColW - bodyInset * 2.f - colGap;

const float topY = ImGui::GetCursorPosY();

ImGui::SetCursorPos(ImVec2(bodyInset, topY));
ImGui::PushTextWrapPos(bodyInset + leftColW);
ImGui::TextWrapped("Dreams are stored on your local disk so they can be played many times without redownloading.");
ImGui::PopTextWrapPos();

const double usedCacheGb = Cache::CacheManager::getInstance().getCacheSize();
char usageText[96];
std::snprintf(usageText, sizeof usageText, "It is currently using %.2f GB.", usedCacheGb);

ImGui::SetCursorPosX(bodyInset);
ImGui::SetCursorPosY(ImGui::GetCursorPosY() + S(8.f));
ImGui::TextUnformatted(usageText);

// In red: a disk problem the downloader found, and one with the content folder, the one
// in use or the one just chosen (#603, #925).
const CFC::DiskErrors diskErrors = CurrentDiskErrors();
for (const std::string* error : {&diskErrors.disk, &diskErrors.folder})
{
    if (error->empty())
        continue;
    ImGui::SetCursorPosX(bodyInset);
    ImGui::SetCursorPosY(ImGui::GetCursorPosY() + S(4.f));
    ImGui::PushTextWrapPos(bodyInset + leftColW);
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.86f, 0.18f, 0.16f, 1.f));
    ImGui::TextWrapped("%s", error->c_str());
    ImGui::PopStyleColor();
    ImGui::PopTextWrapPos();
}

s_leftColumnBottom = ImGui::GetCursorPosY();

const float rightX = bodyInset + leftColW + colGap;
const float rowGap = S(10.f);
const float boxInset = S(12.f);

ImGui::SetCursorPos(ImVec2(rightX, topY));
ImGui::BeginChild("disk_usage_limit_box", ImVec2(rightColW, limitBoxH), true,
                  ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);

ImGui::SetCursorPos(ImVec2(boxInset, S(12.f)));
if (g_boldUiFont) ImGui::PushFont(g_boldUiFont);
ImGui::TextUnformatted("Storage limit");
if (g_boldUiFont) ImGui::PopFont();

ImGui::SetCursorPos(ImVec2(boxInset, ImGui::GetCursorPosY() + rowGap));
if (StyledRadioButton("Unlimited", g_unlimitedCache, 0.8f))
    g_unlimitedCache = true;

ImGui::SetCursorPos(ImVec2(boxInset, ImGui::GetCursorPosY() + rowGap));
if (StyledRadioButton("##limited_cache", !g_unlimitedCache, 0.8f))
    g_unlimitedCache = false;
ImGui::SameLine(0.f, S(8.f));
ImGui::AlignTextToFramePadding();
ImGui::BeginDisabled(g_unlimitedCache);
ImGui::PushItemWidth(S(72.f));
ImGui::InputInt("##max_cache_gb", &g_cacheSizeGb, 0, 0, ImGuiInputTextFlags_CharsDecimal);
// At least 1 GB: no dreams at all is what Unlimited's opposite would mean, and isn't offered.
if (g_cacheSizeGb < 1) g_cacheSizeGb = 1;
DrawFocusedInputDecoration(ImGui::IsItemActive() || ImGui::IsItemFocused());
ImGui::PopItemWidth();
ImGui::EndDisabled();
ImGui::SameLine(0.f, S(8.f));
ImGui::AlignTextToFramePadding();
ImGui::TextUnformatted("GB");

ImGui::EndChild();
ImGui::EndChild();

// The content folder box, with as much space above it as below.
{
    const float spacing = ImGui::GetStyle().ItemSpacing.y;
    const float room = ImGui::GetContentRegionAvail().y - groupHeight - bottomBorderReserve;
    const float extra = (room - spacing) * 0.5f;
    if (extra > 0.f)
        ImGui::SetCursorPosY(ImGui::GetCursorPosY() + extra);
}

ImGui::BeginChild("disk_content_folder_group", ImVec2(contentWidth, groupHeight), true,
                  ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
// The header, centred on the Use Default button beside it.
ImGui::SetCursorPos(ImVec2(horizontalInset, groupTop));
if (g_boldUiFont) ImGui::PushFont(g_boldUiFont);
ImGui::AlignTextToFramePadding();
ImGui::TextUnformatted("Storage Location");
if (g_boldUiFont) ImGui::PopFont();

// The input field, the full width.
const float buttonX = contentWidth - horizontalInset - useDefaultWidth;
ImGui::SetCursorPos(ImVec2(horizontalInset, fieldRowY));
ImGui::PushItemWidth(contentWidth - 2.f * horizontalInset);
ImGui::InputText("##content_folder", g_contentDirBuf, sizeof g_contentDirBuf);
DrawFocusedInputDecoration(ImGui::IsItemActive() || ImGui::IsItemFocused());
ImGui::PopItemWidth();

// At the header's right: back to the folder in the data folder that infinidream uses when
// none is chosen. OK then moves the dreams back, or not, as for any other folder.
ImGui::SetCursorPos(ImVec2(buttonX, groupTop));
const std::filesystem::path defaultFolder = Cache::PathManager::defaultRootPath();
const bool isDefaultFolder = g_contentDirBuf[0] != '\0' &&
                             Cache::PathManager::sameFolder(ChosenContentFolder(), defaultFolder);
ImGui::BeginDisabled(isDefaultFolder || g_Settings()->Root() == "?");
if (ImGui::Button("Use Default", ImVec2(useDefaultWidth, 0.f)))
{
    // It may not exist, e.g. on a new install that chose another folder from the start.
    std::error_code ec;
    std::filesystem::create_directories(defaultFolder, ec);
    SetContentFolderField(defaultFolder);
}
ImGui::EndDisabled();

ImGui::EndChild();
