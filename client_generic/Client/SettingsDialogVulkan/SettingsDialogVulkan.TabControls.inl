// Controls tab — mirrors SettingsDialogWin32.TabControls.inl.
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

// Left column: the keyboard. Each line is as wide as the column, less any picture beside it.
{
    struct Box
    {
        float x0, y0, x1, y1;
    };
    static const char* const kParagraphs[] = {
        "Keyboard commands:",
        "Use the left and right arrow keys to navigate the playlist.",
        "Use the up arrow key to like a dream, and the down arrow key to dislike and delete a "
        "dream, and never see it again.",
        "Infinidream learns from you and from everyone to generate better dreams.",
        "Use the A and D keys to adjust the speed of playback.",
        "Press F1 to see more keyboard controls.",
    };
    const float pictureGap = S(8.f);
    const float paragraphSpacing = S(8.f);
    const float lineH = ImGui::GetTextLineHeight();
    const float textLeft = rowStartX + panelInnerPadding;
    const float textRight = rowStartX + panelWidth - panelInnerPadding;
    const float textTop = rowStartY + panelInnerPadding;
    const ImVec2 arrowsSize(S(84.f), S(84.f));
    const ImVec2 speedSize(S(96.f), S(48.f));
    const Box arrows{textRight - arrowsSize.x, textTop + S(3.f), textRight, textTop + S(3.f) + arrowsSize.y};
    Box speed{textRight - speedSize.x, 0.f, textRight, 0.f};
    // DialogImage picks a mip no smaller than the size given in both directions, so pass
    // the picture's shorter side.
    const ImTextureID arrowsTex = DialogImage("keys-arrows.png", arrowsSize.y);
    const ImTextureID speedTex = DialogImage("keys-speed.png", speedSize.y);
    const bool showArrows = arrowsTex != ImTextureID_Invalid;
    const bool showSpeed = speedTex != ImTextureID_Invalid;

    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 wPos = ImGui::GetWindowPos();
    const ImU32 textCol = ImGui::GetColorU32(ImGuiCol_Text);

    // Lays the paragraphs out, drawing them when `draw`; returns where the text ends.
    const auto flow = [&](bool withSpeed, bool draw) {
        float y = textTop;
        for (const char* paragraph : kParagraphs)
        {
            const char* p = paragraph;
            while (*p)
            {
                float right = textRight;
                const auto narrow = [&](const Box& b) {
                    if (y < b.y1 && y + lineH > b.y0)
                        right = (std::min)(right, b.x0 - pictureGap);
                };
                if (showArrows)
                    narrow(arrows);
                if (withSpeed && showSpeed)
                    narrow(speed);

                // As many whole words as fit, and at least one.
                const char* lineEnd = p;
                const char* scan = p;
                while (*scan)
                {
                    const char* wordEnd = scan;
                    while (*wordEnd == ' ')
                        ++wordEnd;
                    while (*wordEnd && *wordEnd != ' ')
                        ++wordEnd;
                    if (lineEnd != p && ImGui::CalcTextSize(p, wordEnd).x > right - textLeft)
                        break;
                    lineEnd = scan = wordEnd;
                }
                if (draw)
                    dl->AddText(ImVec2(wPos.x + textLeft, wPos.y + y), textCol, p, lineEnd);
                y += lineH;
                p = lineEnd;
                while (*p == ' ')
                    ++p;
            }
            y += paragraphSpacing;
        }
        return y - paragraphSpacing;
    };

    // The speed picture sits at the bottom right of the text, but moving it changes how the
    // last lines wrap, and so where the text ends: place it, lay out again, until it stays put.
    float bottom = flow(false, false);
    for (int pass = 0; pass < 4; pass++)
    {
        speed.y0 = (std::max)(bottom - speedSize.y, arrows.y1 + pictureGap);
        speed.y1 = speed.y0 + speedSize.y;
        const float newBottom = flow(true, false);
        if (std::fabs(newBottom - bottom) < 0.5f)
            break;
        bottom = newBottom;
    }
    flow(true, true);

    const auto picture = [&](ImTextureID tex, const Box& b) {
        dl->AddImage(tex, ImVec2(wPos.x + b.x0, wPos.y + b.y0), ImVec2(wPos.x + b.x1, wPos.y + b.y1));
    };
    if (showArrows)
        picture(arrowsTex, arrows);
    if (showSpeed)
        picture(speedTex, speed);
}

// A panel of the right column: text at the top (beside an icon, if any), its button at the bottom.
const auto drawPanel = [&](const char* id, float y, float h, const char* text, ImTextureID icon,
                           const char* buttonLabel, const char* url) {
    ImGui::SetCursorPos(ImVec2(rightX, y));
    ImGui::BeginChild(id, ImVec2(panelWidth, h), false, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    const float iconW = S(41.f);
    const float iconH = S(44.f);
    const bool showIcon = icon != ImTextureID_Invalid;
    float wrapPos = panelWidth - panelInnerPadding;
    if (showIcon)
        wrapPos -= iconW + S(8.f);
    ImGui::SetCursorPos(ImVec2(panelInnerPadding, panelInnerPadding));
    ImGui::PushTextWrapPos(wrapPos);
    ImGui::TextWrapped("%s", text);
    ImGui::PopTextWrapPos();
    if (showIcon)
    {
        ImGui::SetCursorPos(ImVec2(panelWidth - iconW - S(6.f), S(32.f)));
        ImGui::Image(icon, ImVec2(iconW, iconH));
    }
    ImGui::SetCursorPos(ImVec2((panelWidth - buttonWidth) * 0.5f, h - buttonHeight - buttonBottomMargin));
    if (ImGui::Button(buttonLabel, ImVec2(buttonWidth, buttonHeight)))
        PlatformUtils::OpenURLExternally(url);
    ImGui::EndChild();
};

// Right column, top: the playlist browser, as tall as its text and button need.
const char* playlistText =
    "Change your dreams by selecting a playlist from the browser. Click the button on a "
    "thumbnail to start that playlist.";
const ImTextureID playlistIcon = DialogImage("play-playlist.png", S(44.f));
const float playlistWrapW = panelWidth - 2.f * panelInnerPadding - (playlistIcon != ImTextureID_Invalid ? S(41.f) + S(8.f) : 0.f);
const float playlistTextH = ImGui::CalcTextSize(playlistText, nullptr, false, playlistWrapW).y;
const float playlistH = panelInnerPadding + playlistTextH + ImGui::GetStyle().ItemSpacing.y + buttonHeight +
                        buttonBottomMargin;
drawPanel("controls_playlist_panel", rowStartY, playlistH, playlistText, playlistIcon,
          "Open playlist browser", kUrlPlaylists);

// Right column, bottom: the web remote, filling the rest of the column.
const float rightLineY = rowStartY + playlistH + panelGap;
drawPanel("controls_remote_panel", rightLineY + 1.f + panelGap, columnBottomY - (rightLineY + 1.f + panelGap),
          "You can also use the remote control on your phone or in a web browser. It's good for "
          "controlling the screensaver:",
          ImTextureID_Invalid, "Open web remote", kUrlWebRemote);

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
