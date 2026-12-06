const float leftPadding = S(140.f);
const float topPadding = S(80.f);

ImGui::SetCursorPos(ImVec2(leftPadding, ImGui::GetCursorPosY() + topPadding));
StyledCheckbox("Preserve Aspect Ratio", &g_preserveAR);

ImGui::SetCursorPosX(leftPadding);
StyledCheckbox("Rotate On Portrait Displays", &g_rotatePortrait);

ImGui::SetCursorPosX(leftPadding);
StyledCheckbox("Share video with", &g_spoutOutput);
// "Spout" links to its home page; the checkbox's own text still toggles it.
ImGui::SameLine(0.f, ImGui::GetStyle().ItemInnerSpacing.x);
if (ImGui::TextLink("Spout"))
    PlatformUtils::OpenURLExternally(kUrlSpout);

// Under a line, as on the Mac: the screensaver. The installer puts infinidream.scr in
// Program Files, so the Mac's "Install and update screensaver" has no analog here.
{
    const float lineInset = S(60.f);
    const float lineY = ImGui::GetCursorPosY() + S(10.f);
    const ImVec2 wPos = ImGui::GetWindowPos();
    ImGui::GetWindowDrawList()->AddLine(
        ImVec2(wPos.x + lineInset, wPos.y + lineY),
        ImVec2(wPos.x + ImGui::GetWindowWidth() - lineInset, wPos.y + lineY),
        ImGui::GetColorU32(ImGuiCol_Separator));
    ImGui::SetCursorPos(ImVec2(leftPadding, lineY + S(10.f)));
    StyledCheckbox("Keep screensaver enabled", &g_keepScreensaverEnabled);
}
