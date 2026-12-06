// Two columns split by a vertical divider. The left one runs the full height: the keys
// and the web remote, its button at the bottom. The right one is split in two: the
// playlist browser above, the help page below.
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

// Left column: the keys, then the web remote and its button.
ImGui::SetCursorPos(ImVec2(rowStartX + panelInnerPadding, rowStartY + panelInnerPadding));
ImGui::PushTextWrapPos(rowStartX + panelWidth - panelInnerPadding);
ImGui::TextWrapped("%s",
                   "Use the left and right arrow keys to navigate the playlist. Use the up arrow key "
                   "to like a dream, and the down arrow key to dislike and delete a dream, and never "
                   "see it again.");
ImGui::Spacing();
ImGui::SetCursorPosX(rowStartX + panelInnerPadding);
ImGui::TextWrapped("%s",
                   "Use the A and D keys to adjust the speed of playback. Press F1 to see more keyboard "
                   "controls. You can also interact with the remote control installed on your phone, "
                   "or from a web browser:");
ImGui::PopTextWrapPos();

ImGui::SetCursorPos(ImVec2(rowStartX + (panelWidth - buttonWidth) * 0.5f,
                           columnBottomY - buttonBottomMargin - buttonHeight));
if (ImGui::Button("Open web remote", ImVec2(buttonWidth, buttonHeight)))
    PlatformUtils::OpenURLExternally(kUrlWebRemote);

// Right column, top: the playlist browser, as tall as its text and button need.
const char* playlistText =
    "Change your dreams by selecting a playlist from the browser. Click the button on a "
    "thumbnail to start that playlist.";
const bool showPlaylistIcon = g_srvPlaylistIcon && g_texPlaylistIconW > 0 && g_texPlaylistIconH > 0;
const float playlistIconW = S(41.f);
const float playlistIconH = S(44.f);
float playlistWrapPos = panelWidth - panelInnerPadding;
if (showPlaylistIcon)
    playlistWrapPos -= (playlistIconW + S(8.f));
const float playlistTextH =
    ImGui::CalcTextSize(playlistText, nullptr, false, playlistWrapPos - panelInnerPadding).y;
const float sectionHeight = panelInnerPadding + playlistTextH + ImGui::GetStyle().ItemSpacing.y +
                            buttonHeight + buttonBottomMargin;
ImGui::SetCursorPos(ImVec2(rightX, rowStartY));
ImGui::BeginChild("controls_playlist_panel", ImVec2(panelWidth, sectionHeight), false,
                  ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
{
    ImGui::SetCursorPos(ImVec2(panelInnerPadding, panelInnerPadding));
    ImGui::PushTextWrapPos(playlistWrapPos);
    ImGui::TextWrapped("%s", playlistText);
    ImGui::PopTextWrapPos();

    if (showPlaylistIcon)
    {
        ImGui::SetCursorPos(ImVec2(panelWidth - playlistIconW - S(6.f), S(32.f)));
        ImGui::Image(static_cast<ImTextureID>(reinterpret_cast<uintptr_t>(g_srvPlaylistIcon)),
                     ImVec2(playlistIconW, playlistIconH));
    }

    ImGui::SetCursorPos(ImVec2((panelWidth - buttonWidth) * 0.5f,
                               sectionHeight - buttonHeight - buttonBottomMargin));
    if (ImGui::Button("Open playlist browser", ImVec2(buttonWidth, buttonHeight)))
        PlatformUtils::OpenURLExternally(kUrlPlaylists);
}
ImGui::EndChild();

// The dividers: vertical between the columns, horizontal across the right column.
const float rightLineY = rowStartY + sectionHeight + panelGap;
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

// Right column, bottom: the help page, centered between its line and the footer line.
const float helpCenterY = (rightLineY + 1.f + bottomLineY) * 0.5f;
ImGui::SetCursorPos(ImVec2(rightX + (panelWidth - buttonWidth) * 0.5f, helpCenterY - (buttonHeight * 0.5f)));
if (ImGui::Button("Open help page", ImVec2(buttonWidth, buttonHeight)))
    PlatformUtils::OpenURLExternally(kUrlHelp);
