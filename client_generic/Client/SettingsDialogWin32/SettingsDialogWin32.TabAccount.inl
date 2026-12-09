// Signed in: the status line, and Sign out at the bottom right, which asks first, then closes
// the settings and opens the wizard (AskToSignOut). Signed out: the status line, Sign in, which
// opens the wizard (OpenWizardToSignIn), and the signup link. The wizard is the one place to
// sign in.
const bool loggedIn = EDreamClient::IsLoggedIn();
const bool busy = g_authBusy.load(std::memory_order_acquire);
const float actionButtonWidth = S(100.f);
const float actionButtonHeight = S(30.f);
const float sidePadding = S(60.f);
const float rowGap = S(10.f);

ImVec4 authColor = ImVec4(0.89f, 0.20f, 0.24f, 1.0f);
std::string authText = "Not signed in.";
if (busy)
{
    authColor = ImVec4(0.95f, 0.66f, 0.18f, 1.0f);
    authText = "Signing out...";
}
else if (loggedIn)
{
    authColor = ImVec4(0.18f, 0.72f, 0.29f, 1.0f);
    authText = std::string("Signed in as ") + g_nicknameBuf;
}

const float availW = ImGui::GetContentRegionAvail().x;
const float availH = ImGui::GetContentRegionAvail().y;
const float safePanelWidth = (availW < S(300.f)) ? S(300.f) : availW;
const float lineHeight = ImGui::GetTextLineHeight();
const float formHeight = lineHeight + 2.f * actionButtonHeight + 4.f * rowGap + S(10.f);
const float topPad = (availH - formHeight) * 0.5f;
if (topPad > 0.f)
    ImGui::Dummy(ImVec2(0.f, topPad));

ImGui::BeginChild("account_centered_body", ImVec2(safePanelWidth, formHeight), false,
                  ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoBackground);

const float leftX = sidePadding;
const float rightX = safePanelWidth - sidePadding; // the right edge of the buttons
const float contentW = rightX - leftX;

// The coloured dot and the status text, on one line.
{
    ImGui::SetCursorPosX(leftX);
    ImDrawList* drawList = ImGui::GetWindowDrawList();
    const float dotRadius = S(6.f);
    const ImVec2 dotCenter(ImGui::GetCursorScreenPos().x + dotRadius,
                           ImGui::GetCursorScreenPos().y + lineHeight * 0.5f);
    drawList->AddCircleFilled(dotCenter, dotRadius, ImGui::ColorConvertFloat4ToU32(authColor), 24);
    ImGui::Dummy(ImVec2(dotRadius * 2.f, lineHeight));
    ImGui::SameLine(0.f, S(8.f));
    ImGui::TextUnformatted(authText.c_str());
}

const float bottomY = formHeight - actionButtonHeight - S(2.f);
if (loggedIn || busy)
{
    // Sign out at the bottom right, where Need an account is while signed out.
    ImGui::SetCursorPos(ImVec2(rightX - actionButtonWidth, bottomY));
    ImGui::BeginDisabled(busy || AskingSomething());
    if (ImGui::Button("Sign out", ImVec2(actionButtonWidth, actionButtonHeight)))
        AskToSignOut();
    ImGui::EndDisabled();
}
else
{
    // Sign in, the default button (blue, Return), under the status line at the right.
    ImGui::SetCursorPos(ImVec2(rightX - actionButtonWidth, lineHeight + rowGap));
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.00f, 0.48f, 1.00f, 1.00f));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.10f, 0.56f, 1.00f, 1.00f));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.00f, 0.40f, 0.86f, 1.00f));
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.f, 1.f, 1.f, 1.f));
    if (g_boldUiFont)
        ImGui::PushFont(g_boldUiFont);
    const bool returnPressed = !AskingSomething() && !ImGui::GetIO().WantTextInput &&
                               (ImGui::IsKeyPressed(ImGuiKey_Enter, false) ||
                                ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false));
    ImGui::BeginDisabled(AskingSomething());
    if (ImGui::Button("Sign in...", ImVec2(actionButtonWidth, actionButtonHeight)) || returnPressed)
        OpenWizardToSignIn();
    ImGui::EndDisabled();
    if (g_boldUiFont)
        ImGui::PopFont();
    ImGui::PopStyleColor(4);

    // The signup link, across the bottom.
    ImGui::SetCursorPos(ImVec2(leftX, bottomY));
    ImGui::PushStyleColor(ImGuiCol_Button, Palette().secondaryButton);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, Palette().secondaryButtonHovered);
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, Palette().secondaryButtonActive);
    ImGui::PushStyleColor(ImGuiCol_Text, Palette().text);
    if (ImGui::Button("Need an account? Create one", ImVec2(contentW, actionButtonHeight)))
        PlatformUtils::OpenURLExternally(kUrlCreateAccount);
    ImGui::PopStyleColor(4);
}

ImGui::EndChild();
