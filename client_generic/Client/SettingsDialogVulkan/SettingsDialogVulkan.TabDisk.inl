// Disk tab — mirrors SettingsDialogWin32.TabDisk.inl. The content folder is typed: there's
// no folder picker on Linux yet (#949).

const float contentWidth = ImGui::GetContentRegionAvail().x;
// Box titles are labels above their boxes, as on the Mac and Windows, not inside them.
const float boxLabelH = ImGui::GetTextLineHeight();
const float boxLabelGap = S(4.f);
// Storage Location: one row in its box, the input with Use Default on its right.
const float fieldRowY = S(10.f);
const float groupHeight = fieldRowY + ImGui::GetFrameHeight() + S(10.f);
const float locationSectionH = boxLabelH + boxLabelGap + groupHeight;
const float useDefaultWidth = S(118.f);
const float horizontalInset = S(16.f);
const float bottomBorderReserve = S(2.f);  // so the box's bottom border isn't clipped
// The storage limit box is sized to its two radio rows, whatever the font and frame
// padding make them, so they can't overflow it.
const float rowGap = S(6.f);
const float boxInset = S(12.f);
const float limitFieldW = S(72.f);
const float limitItemGap = S(8.f);
const float limitBoxH = 2.f * S(10.f) + 2.f * ImGui::GetFrameHeight() + ImGui::GetStyle().ItemSpacing.y + rowGap;
const float limitSectionH = boxLabelH + boxLabelGap + limitBoxH;
// The top section is as tall as the storage limit box, or the text beside it if that's
// taller (a red line or two): as drawn last frame.
static float s_leftColumnBottom = 0.f;
const float cacheGroupHeight = std::max(limitSectionH + S(2.f), s_leftColumnBottom + S(4.f));

ImGui::BeginChild("disk_cache_group", ImVec2(contentWidth, cacheGroupHeight), false,
                  ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);

const float bodyInset = S(18.f);
const float colGap = S(20.f);
// Wide enough for the longer row: the radio button, the field and "GB".
const float limitRowW = ImGui::GetFrameHeight() + limitItemGap + limitFieldW + limitItemGap +
                        ImGui::CalcTextSize("GB").x;
const float rightColW = std::max(S(200.f), limitRowW + 2.f * boxInset);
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

ImGui::SetCursorPos(ImVec2(rightX, topY));
if (g_boldUiFont) ImGui::PushFont(g_boldUiFont);
ImGui::TextUnformatted("Storage limit");
if (g_boldUiFont) ImGui::PopFont();

ImGui::SetCursorPos(ImVec2(rightX, topY + boxLabelH + boxLabelGap));
ImGui::BeginChild("disk_usage_limit_box", ImVec2(rightColW, limitBoxH), true,
                  ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);

ImGui::SetCursorPos(ImVec2(boxInset, S(10.f)));
if (StyledRadioButton("Unlimited", g_unlimitedCache, 0.8f))
    g_unlimitedCache = true;

ImGui::SetCursorPos(ImVec2(boxInset, ImGui::GetCursorPosY() + rowGap));
if (StyledRadioButton("##limited_cache", !g_unlimitedCache, 0.8f))
    g_unlimitedCache = false;
ImGui::SameLine(0.f, limitItemGap);
ImGui::AlignTextToFramePadding();
ImGui::BeginDisabled(g_unlimitedCache);
ImGui::PushItemWidth(limitFieldW);
ImGui::InputInt("##max_cache_gb", &g_cacheSizeGb, 0, 0, ImGuiInputTextFlags_CharsDecimal);
// At least 1 GB: no dreams at all is what Unlimited's opposite would mean, and isn't offered.
if (g_cacheSizeGb < 1) g_cacheSizeGb = 1;
DrawFocusedInputDecoration(ImGui::IsItemActive() || ImGui::IsItemFocused());
ImGui::PopItemWidth();
ImGui::EndDisabled();
ImGui::SameLine(0.f, limitItemGap);
ImGui::AlignTextToFramePadding();
ImGui::TextUnformatted("GB");

ImGui::EndChild();
ImGui::EndChild();

// The content folder box, with as much space above it as below.
{
    const float spacing = ImGui::GetStyle().ItemSpacing.y;
    const float room = ImGui::GetContentRegionAvail().y - locationSectionH - bottomBorderReserve;
    const float extra = (room - spacing) * 0.5f;
    if (extra > 0.f)
        ImGui::SetCursorPosY(ImGui::GetCursorPosY() + extra);
}

if (g_boldUiFont) ImGui::PushFont(g_boldUiFont);
ImGui::TextUnformatted("Storage Location");
if (g_boldUiFont) ImGui::PopFont();
ImGui::SetCursorPosY(ImGui::GetCursorPosY() - ImGui::GetStyle().ItemSpacing.y + boxLabelGap);

ImGui::BeginChild("disk_content_folder_group", ImVec2(contentWidth, groupHeight), true,
                  ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
// The input field, as wide as it can be, with Use Default on its right.
const float fieldRowGap = S(8.f);
const float buttonX = contentWidth - horizontalInset - useDefaultWidth;
ImGui::SetCursorPos(ImVec2(horizontalInset, fieldRowY));
ImGui::PushItemWidth(buttonX - fieldRowGap - horizontalInset);
ImGui::InputText("##content_folder", g_contentDirBuf, sizeof g_contentDirBuf);
DrawFocusedInputDecoration(ImGui::IsItemActive() || ImGui::IsItemFocused());
ImGui::PopItemWidth();

// Beside the field: back to the folder in the data folder that infinidream uses when
// none is chosen. OK then moves the dreams back, or not, as for any other folder.
ImGui::SetCursorPos(ImVec2(buttonX, fieldRowY));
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
