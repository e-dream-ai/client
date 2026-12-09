// Account tab: mirrors SettingsDialogWin32.TabAccount.inl. Signed in: the status line and
// Sign out, which asks first, then closes the settings and opens the wizard (AskToSignOut).
// Signed out: the status line, Sign in, which opens the wizard (OpenWizardToSignIn), and the
// signup link. The wizard is the one place to sign in.

const bool busy = g_authBusy.load(std::memory_order_acquire);
const bool loggedIn = EDreamClient::IsLoggedIn();
const float actionButtonWidth = S(110.f);
const float actionButtonHeight = S(36.f);
const float sidePadding = S(60.f);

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

const float formHeight = (loggedIn || busy) ? S(100.f) : S(160.f);
const float topPad = (availH - formHeight) * 0.5f;
if (topPad > 0.f)
    ImGui::Dummy(ImVec2(0.f, topPad));

ImGui::BeginChild("account_centered_body", ImVec2(safePanelWidth, formHeight), false,
                  ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoBackground);

// Single row: [dot status]  ...  [Sign out] or [Sign in...]
// The text baseline is vertically centred within the button height.
const float dotRadius  = S(10.f);
const float lineHeight = ImGui::GetTextLineHeight();
const float rowY       = ImGui::GetCursorPosY() + S(4.f); // small top guard
const float textY      = rowY + (actionButtonHeight - lineHeight) * 0.5f;

ImGui::SetCursorPos(ImVec2(sidePadding, textY));
{
    ImDrawList* drawList = ImGui::GetWindowDrawList();
    const ImVec2 dotCenter(ImGui::GetCursorScreenPos().x + dotRadius,
                           ImGui::GetCursorScreenPos().y + lineHeight * 0.5f);
    drawList->AddCircleFilled(dotCenter, dotRadius, ImGui::ColorConvertFloat4ToU32(authColor), 24);
    ImGui::Dummy(ImVec2(dotRadius * 2.f, lineHeight));
    ImGui::SameLine(0.f, S(8.f));
    ImGui::TextUnformatted(authText.c_str());
}

const float actionX = safePanelWidth - sidePadding - actionButtonWidth;
ImGui::SetCursorPos(ImVec2(actionX, rowY));
if (loggedIn || busy)
{
    // Plain button: once signed in, Close in the footer is the default (blue, Return).
    ImGui::BeginDisabled(busy || AskingSomething());
    if (ImGui::Button("Sign out", ImVec2(actionButtonWidth, actionButtonHeight)))
        AskToSignOut();
    ImGui::EndDisabled();
}
else
{
    // Sign in, the default button (blue, Return) while signed out.
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.00f, 0.48f, 1.00f, 1.00f));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.10f, 0.56f, 1.00f, 1.00f));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.00f, 0.40f, 0.86f, 1.00f));
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.f, 1.f, 1.f, 1.f));
    if (g_boldUiFont) ImGui::PushFont(g_boldUiFont);
    const bool returnPressed = !AskingSomething() && !ImGui::GetIO().WantTextInput &&
                               (ImGui::IsKeyPressed(ImGuiKey_Enter, false) ||
                                ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false));
    ImGui::BeginDisabled(AskingSomething());
    if (ImGui::Button("Sign in...", ImVec2(actionButtonWidth, actionButtonHeight)) || returnPressed)
        OpenWizardToSignIn();
    ImGui::EndDisabled();
    if (g_boldUiFont) ImGui::PopFont();
    ImGui::PopStyleColor(4);

    // The signup link, across the bottom.
    ImGui::SetCursorPos(ImVec2(sidePadding, formHeight - actionButtonHeight - S(2.f)));
    ImGui::PushStyleColor(ImGuiCol_Button, Palette().secondaryButton);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, Palette().secondaryButtonHovered);
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, Palette().secondaryButtonActive);
    ImGui::PushStyleColor(ImGuiCol_Text, Palette().text);
    if (ImGui::Button("Need an account? Create one",
                      ImVec2(safePanelWidth - sidePadding * 2.f, actionButtonHeight)))
        PlatformUtils::OpenURLExternally(kUrlCreateAccount);
    ImGui::PopStyleColor(4);
}

ImGui::EndChild();
