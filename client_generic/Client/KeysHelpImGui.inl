// What the keyboard does, for the settings' Controls tab and the first-time setup's last
// panel (as KeysHelpApple.inl is on the Mac): six short paragraphs, the text flowing around
// a picture of the arrow keys at the top right and one of the A and D keys beside its end.
// ImGui can't wrap text around anything, so the lines are laid out here, each as wide as the
// column less any picture beside it. Included by the Windows and the Linux dialogs
// (SettingsDialogWin32.cpp, FirstTimeSetupWin32.cpp, SettingsDialogVulkan.cpp and
// FirstTimeSetupVulkan.cpp), each with its own textures (Runtime/keys-arrows.png and
// keys-speed.png).

#include <algorithm>
#include <cmath>

/// Draws the help in the current font into `dl`, its top left at `origin` (screen
/// coordinates), `width` wide; `scale` sizes the pictures and gaps. Either texture may be
/// null, and is then left out. Returns the height used; with `draw` false it only measures.
static float DrawKeysHelp(ImDrawList* dl, ImVec2 origin, float width, float scale, ImTextureID arrowsTex,
                          ImTextureID speedTex, bool draw = true)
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
    const float pictureGap = 8.f * scale;
    const float paragraphSpacing = 8.f * scale;
    const float lineH = ImGui::GetTextLineHeight();
    const ImVec2 arrowsSize(84.f * scale, 84.f * scale);
    const ImVec2 speedSize(96.f * scale, 48.f * scale);
    // Measured from the top left of the help.
    const Box arrows{width - arrowsSize.x, 3.f * scale, width, 3.f * scale + arrowsSize.y};
    Box speed{width - speedSize.x, 0.f, width, 0.f};
    const bool showArrows = arrowsTex != ImTextureID{};
    const bool showSpeed = speedTex != ImTextureID{};
    const ImU32 textCol = ImGui::GetColorU32(ImGuiCol_Text);

    // Lays the paragraphs out, drawing them when `draw`; returns where the text ends.
    const auto flow = [&](bool withSpeed, bool draw) {
        float y = 0.f;
        for (const char* paragraph : kParagraphs)
        {
            const char* p = paragraph;
            while (*p)
            {
                float right = width;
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
                    if (lineEnd != p && ImGui::CalcTextSize(p, wordEnd).x > right)
                        break;
                    lineEnd = scan = wordEnd;
                }
                if (draw)
                    dl->AddText(ImVec2(origin.x, origin.y + y), textCol, p, lineEnd);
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
    if (draw)
        flow(true, true);

    const auto picture = [&](ImTextureID tex, const Box& b) {
        dl->AddImage(tex, ImVec2(origin.x + b.x0, origin.y + b.y0), ImVec2(origin.x + b.x1, origin.y + b.y1));
    };
    float used = bottom;
    if (showArrows)
    {
        if (draw)
            picture(arrowsTex, arrows);
        used = (std::max)(used, arrows.y1);
    }
    if (showSpeed)
    {
        if (draw)
            picture(speedTex, speed);
        used = (std::max)(used, speed.y1);
    }
    return used;
}
