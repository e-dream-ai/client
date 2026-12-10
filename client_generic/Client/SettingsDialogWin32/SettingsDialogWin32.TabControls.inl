// Two columns split by a vertical divider, as on the Mac (ESConfiguration -buildKeysHelp and
// SettingsDialog.xib). The left one explains the keyboard, its text flowing around a picture
// of the arrow keys and one of the A and D keys. The right one is split in two: the
// playlist browser above, the web remote below.
const float panelGap = S(4.f);
const float panelInnerPadding = S(8.f);
const float buttonWidth = S(170.f);
const float buttonHeight = S(30.f);
const float buttonBottomMargin = S(10.f);
const float dividerWidth = S(1.f);
const ImVec4 sectionDividerColor = Palette().sectionDivider;

const float rowStartX = ImGui::GetCursorPosX();
const float rowStartY = ImGui::GetCursorPosY();
const float availWidth = ImGui::GetContentRegionAvail().x;
const float panelWidth = (availWidth - (panelGap * 2.f) - dividerWidth) * 0.5f;
const float dividerX = rowStartX + panelWidth + panelGap;
const float rightX = dividerX + dividerWidth + panelGap;
// The columns run down to the dialog's footer line, which sits one item spacing below
// the bottom of the content region we are drawing in.
const float bottomLineY = ImGui::GetWindowHeight() + ImGui::GetStyle().ItemSpacing.y;
const float columnBottomY = bottomLineY - panelGap;

// Left column: the keyboard (KeysHelpImGui.inl, shared with the first-time setup).
{
    const ImVec2 wPos = ImGui::GetWindowPos();
    const auto tex = [](ID3D11ShaderResourceView* srv) {
        return static_cast<ImTextureID>(reinterpret_cast<uintptr_t>(srv));
    };
    DrawKeysHelp(ImGui::GetWindowDrawList(),
                 ImVec2(wPos.x + rowStartX + panelInnerPadding, wPos.y + rowStartY + panelInnerPadding),
                 panelWidth - 2.f * panelInnerPadding, g_uiScale, tex(g_srvKeysArrows), tex(g_srvKeysSpeed));
}

// A panel of the right column: text at the top (beside an icon, if any), its button at the bottom.
const auto drawPanel = [&](const char* id, float y, float h, const char* text, ID3D11ShaderResourceView* icon,
                           const char* buttonLabel, const char* url) {
    ImGui::SetCursorPos(ImVec2(rightX, y));
    ImGui::BeginChild(id, ImVec2(panelWidth, h), false, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    const float iconW = S(41.f);
    const float iconH = S(44.f);
    float wrapPos = panelWidth - panelInnerPadding;
    if (icon)
        wrapPos -= iconW + S(8.f);
    ImGui::SetCursorPos(ImVec2(panelInnerPadding, panelInnerPadding));
    ImGui::PushTextWrapPos(wrapPos);
    ImGui::TextWrapped("%s", text);
    ImGui::PopTextWrapPos();
    if (icon)
    {
        ImGui::SetCursorPos(ImVec2(panelWidth - iconW - S(6.f), S(32.f)));
        BeginMipmappedImages(ImGui::GetWindowDrawList());
        ImGui::Image(static_cast<ImTextureID>(reinterpret_cast<uintptr_t>(icon)), ImVec2(iconW, iconH));
        EndMipmappedImages(ImGui::GetWindowDrawList());
    }
    ImGui::SetCursorPos(ImVec2((panelWidth - buttonWidth) * 0.5f, h - buttonHeight - buttonBottomMargin));
    if (ImGui::Button(buttonLabel, ImVec2(buttonWidth, buttonHeight)))
        PlatformUtils::OpenURLExternally(url);
    ImGui::EndChild();
};

// Right column, top: the playlist browser. The two panels split the column in equal halves,
// unless the playlist text and button need more than half.
const char* playlistText = ControlsHelp::kPlaylistText;
ID3D11ShaderResourceView* playlistIcon =
    (g_srvPlaylistIcon && g_texPlaylistIconW > 0 && g_texPlaylistIconH > 0) ? g_srvPlaylistIcon : nullptr;
const float playlistWrapW = panelWidth - 2.f * panelInnerPadding - (playlistIcon ? S(41.f) + S(8.f) : 0.f);
const float playlistTextH = ImGui::CalcTextSize(playlistText, nullptr, false, playlistWrapW).y;
const float playlistNeededH = panelInnerPadding + playlistTextH + ImGui::GetStyle().ItemSpacing.y + buttonHeight +
                              buttonBottomMargin;
const float halfH = (columnBottomY - rowStartY - 2.f * panelGap - 1.f) * 0.5f;
const float playlistH = (std::max)(halfH, playlistNeededH);
drawPanel("controls_playlist_panel", rowStartY, playlistH, playlistText, playlistIcon,
          ControlsHelp::kPlaylistButton, kUrlPlaylists);

// Right column, bottom: the web remote, filling the rest of the column.
const float rightLineY = rowStartY + playlistH + panelGap;
drawPanel("controls_remote_panel", rightLineY + 1.f + panelGap, columnBottomY - (rightLineY + 1.f + panelGap),
          ControlsHelp::kRemoteText,
          nullptr, ControlsHelp::kRemoteButton, kUrlWebRemote);

// The dividers: vertical between the columns, horizontal across the right column.
{
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 wPos = ImGui::GetWindowPos();
    const ImU32 col = ImGui::GetColorU32(sectionDividerColor);
    // The vertical divider runs past the bottom of this region toward the footer line,
    // so widen the clip rect to reach it.
    dl->PushClipRect(wPos, ImVec2(wPos.x + ImGui::GetWindowWidth(), wPos.y + bottomLineY), false);
    dl->AddLine(ImVec2(wPos.x + dividerX, wPos.y + rowStartY),
                ImVec2(wPos.x + dividerX, wPos.y + columnBottomY), col, dividerWidth);
    dl->AddLine(ImVec2(wPos.x + rightX, wPos.y + rightLineY),
                ImVec2(wPos.x + ImGui::GetWindowWidth(), wPos.y + rightLineY), col, 1.f);
    dl->PopClipRect();
}
