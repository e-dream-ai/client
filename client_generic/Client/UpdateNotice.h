//
//  UpdateNotice.h
//  Client
//

#ifndef CLIENT_UPDATE_NOTICE_H
#define CLIENT_UPDATE_NOTICE_H

#include <string>

#include <imgui.h>

#include "PlatformUtils.h"
#include "UpdateChecker.h"

// The update notice in the Settings footer, on Windows and Linux (#1102). It goes in the
// button row, between the help button and Cancel, where nothing else is, so it needs no
// room of its own. Nothing is drawn until UpdateChecker has found a newer version. The
// parts are laid out from the left, and the ones that don't fit before Cancel are left out:
// the sentence, then the link to the release, then the command (winget on Windows).
inline void DrawUpdateNotice(float _leftX, float _rightX, float _centerY)
{
    if (!UpdateChecker::IsUpdateAvailable())
        return;
    const std::string version = UpdateChecker::LatestVersion();
    if (version.empty())
        return;

    const std::string text = "Version " + version + " is available.";
    const char* link = "Download";
    const std::string command = UpdateChecker::UpdateCommand();
    const std::string hint = command.empty() ? std::string() : "or run \"" + command + "\"";

    const float gap = ImGui::GetStyle().ItemInnerSpacing.x;
    const float textW = ImGui::CalcTextSize(text.c_str()).x;
    const float linkW = ImGui::CalcTextSize(link).x;
    const float hintW = hint.empty() ? 0.f : ImGui::CalcTextSize(hint.c_str()).x;
    const float available = _rightX - _leftX;

    const bool showText = textW <= available;
    const bool showLink = showText && textW + gap + linkW <= available;
    const bool showHint = showLink && !hint.empty() && textW + gap + linkW + gap + hintW <= available;
    if (!showText)
        return;

    // Clipped to its stretch of the row, so nothing ever runs under a button.
    const ImVec2 wpos = ImGui::GetWindowPos();
    const float halfLine = ImGui::GetTextLineHeight() * 0.5f;
    ImGui::PushClipRect(ImVec2(wpos.x + _leftX, wpos.y + _centerY - halfLine - 2.f),
                        ImVec2(wpos.x + _rightX, wpos.y + _centerY + halfLine + 2.f), true);
    ImGui::SetCursorPos(ImVec2(_leftX, _centerY - halfLine));

    // Yellow, as the Update indicator in the credits.
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.f, 0.84f, 0.f, 1.f));
    ImGui::TextUnformatted(text.c_str());
    ImGui::PopStyleColor();

    if (showLink)
    {
        ImGui::SameLine(0.f, gap);
        if (ImGui::TextLink(link))
            PlatformUtils::OpenURLExternally(UpdateChecker::kReleasesUrl);
    }
    if (showHint)
    {
        ImGui::SameLine(0.f, gap);
        ImGui::TextDisabled("%s", hint.c_str());
    }

    ImGui::PopClipRect();
}

#endif // CLIENT_UPDATE_NOTICE_H
