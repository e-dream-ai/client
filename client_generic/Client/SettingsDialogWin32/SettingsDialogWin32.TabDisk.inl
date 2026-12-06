const float contentWidth = ImGui::GetContentRegionAvail().x;
// Box titles are labels above their boxes, as on the Mac, not inside them.
const float boxLabelH = ImGui::GetTextLineHeight();
const float boxLabelGap = S(4.f);
// Storage Location: two rows in its box, the input across the whole width, then Use Default
// and Choose... under it at the right.
const float fieldRowY = S(10.f);
const float fieldRowGap = S(8.f);
const float buttonRowY = fieldRowY + ImGui::GetFrameHeight() + fieldRowGap;
const float groupHeight = buttonRowY + ImGui::GetFrameHeight() + S(10.f);
const float locationSectionH = boxLabelH + boxLabelGap + groupHeight;
const float chooseButtonWidth = S(98.f);
const float horizontalInset = S(14.f);
const float bottomBorderReserve = S(10.f);
const float limitBoxH = S(84.f); // two radio rows + padding
const float limitSectionH = boxLabelH + boxLabelGap + limitBoxH;

// In red: a disk problem the downloader found, in the left column; and one with the content
// folder, the one in use or the one just chosen, under the Storage Location box (#603, #925).
const CFC::DiskErrors diskErrors = CurrentDiskErrors();
const ImVec4 errorRed(0.86f, 0.18f, 0.16f, 1.f);
// The red lines are set smaller than the rest, as on the Mac (its small system font).
const float errorFontSize = ImGui::GetFontSize() * 0.85f;
const float folderErrorGap = S(4.f);
float folderErrorH = 0.f;
if (!diskErrors.folder.empty())
{
    ImGui::PushFont(nullptr, errorFontSize);
    folderErrorH = folderErrorGap + ImGui::CalcTextSize(diskErrors.folder.c_str(), nullptr, false, contentWidth).y;
    ImGui::PopFont();
}

float cacheGroupHeight = ImGui::GetContentRegionAvail().y - locationSectionH - folderErrorH - bottomBorderReserve;
if (cacheGroupHeight < limitSectionH + S(12.f))
    cacheGroupHeight = limitSectionH + S(12.f);

ImGui::BeginChild("disk_cache_group", ImVec2(contentWidth, cacheGroupHeight), false,
                  ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);

const float bodyInset = S(18.f);
const float colGap = S(20.f);
// Right column wide enough for the "Storage Limit" header, "Unlimited" radio,
// and the "[NN] GB" radio + input row.
const float rightColW = S(200.f);
const float leftColW = contentWidth - rightColW - bodyInset * 2.f - colGap;

const float topY = ImGui::GetCursorPosY();

// Left column: explanatory copy + current usage line.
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

if (!diskErrors.disk.empty())
{
    ImGui::SetCursorPosX(bodyInset);
    ImGui::SetCursorPosY(ImGui::GetCursorPosY() + S(4.f));
    ImGui::PushTextWrapPos(bodyInset + leftColW);
    ImGui::PushFont(nullptr, errorFontSize);
    ImGui::PushStyleColor(ImGuiCol_Text, errorRed);
    ImGui::TextWrapped("%s", diskErrors.disk.c_str());
    ImGui::PopStyleColor();
    ImGui::PopFont();
    ImGui::PopTextWrapPos();
}

// Right column: bordered group containing the disk usage limit controls.
const float rightX = bodyInset + leftColW + colGap;
const float rowGap = S(6.f);
const float boxInset = S(10.f);

ImGui::SetCursorPos(ImVec2(rightX, topY));
if (g_boldUiFont)
    ImGui::PushFont(g_boldUiFont);
ImGui::TextUnformatted("Storage Limit");
if (g_boldUiFont)
    ImGui::PopFont();

ImGui::SetCursorPos(ImVec2(rightX, topY + boxLabelH + boxLabelGap));
ImGui::BeginChild("disk_usage_limit_box", ImVec2(rightColW, limitBoxH), true,
                  ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);

ImGui::SetCursorPos(ImVec2(boxInset, S(10.f)));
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
if (g_cacheSizeGb < 1)
    g_cacheSizeGb = 1;
DrawFocusedInputDecoration(ImGui::IsItemActive() || ImGui::IsItemFocused());
ImGui::PopItemWidth();
ImGui::EndDisabled();
ImGui::SameLine(0.f, S(8.f));
ImGui::AlignTextToFramePadding();
ImGui::TextUnformatted("GB");

ImGui::EndChild();

ImGui::EndChild();

if (g_boldUiFont)
    ImGui::PushFont(g_boldUiFont);
ImGui::TextUnformatted("Storage Location");
if (g_boldUiFont)
    ImGui::PopFont();
ImGui::SetCursorPosY(ImGui::GetCursorPosY() - ImGui::GetStyle().ItemSpacing.y + boxLabelGap);

ImGui::BeginChild("disk_content_folder_group", ImVec2(contentWidth, groupHeight), true,
                  ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
// The input field, the full width.
const float buttonX = contentWidth - horizontalInset - chooseButtonWidth;
const float useDefaultX = buttonX - fieldRowGap - chooseButtonWidth;
ImGui::SetCursorPos(ImVec2(horizontalInset, fieldRowY));
ImGui::PushItemWidth(contentWidth - 2.f * horizontalInset);
ImGui::InputText("##content_folder", g_contentDirBuf, sizeof g_contentDirBuf);
DrawFocusedInputDecoration(ImGui::IsItemActive() || ImGui::IsItemFocused());
ImGui::PopItemWidth();

// Under the field, beside Choose...: back to the folder in the data folder that infinidream
// uses when none is chosen. OK then moves the dreams back, or not, as for any other folder.
ImGui::SetCursorPos(ImVec2(useDefaultX, buttonRowY));
const std::filesystem::path defaultFolder = Cache::PathManager::defaultRootPath();
const bool isDefaultFolder = g_contentDirBuf[0] != '\0' &&
                             Cache::PathManager::sameFolder(ChosenContentFolder(), defaultFolder);
ImGui::BeginDisabled(isDefaultFolder || g_Settings()->Root() == "?");
if (ImGui::Button("Use Default", ImVec2(chooseButtonWidth, 0.f)))
{
    // It may not exist, e.g. on a new install that chose another folder from the start.
    std::error_code ec;
    std::filesystem::create_directories(defaultFolder, ec);
    SetContentFolderField(defaultFolder);
    SetStatus("Storage location set to the default.");
}
ImGui::EndDisabled();

ImGui::SetCursorPos(ImVec2(buttonX, buttonRowY));
if (ImGui::Button("Choose...", ImVec2(chooseButtonWidth, 0.f)))
{
    if (ChooseContentFolder(g_contentDirBuf, sizeof g_contentDirBuf))
        SetStatus("Storage location updated.");
}
ImGui::EndChild();

// In red, under the box: what is wrong with the content folder.
if (!diskErrors.folder.empty())
{
    ImGui::SetCursorPosY(ImGui::GetCursorPosY() - ImGui::GetStyle().ItemSpacing.y + folderErrorGap);
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + contentWidth);
    ImGui::PushFont(nullptr, errorFontSize);
    ImGui::PushStyleColor(ImGuiCol_Text, errorRed);
    ImGui::TextWrapped("%s", diskErrors.folder.c_str());
    ImGui::PopStyleColor();
    ImGui::PopFont();
    ImGui::PopTextWrapPos();
}
