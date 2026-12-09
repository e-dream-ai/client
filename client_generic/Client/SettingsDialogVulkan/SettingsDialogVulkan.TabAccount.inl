// Account tab: mirrors SettingsDialogWin32.TabAccount.inl, and the Mac. Two rows with equal
// space above, between and below them, each row's items spread evenly across it. Signed in:
// the status line, then Manage Account (the account page on the website) and Sign out, which
// asks first, then closes the settings and opens the wizard (AskToSignOut). Signed out: the
// status line and Sign in, which opens the wizard (OpenWizardToSignIn), then the signup link.
// The wizard is the one place to sign in.

const bool loggedIn = EDreamClient::IsLoggedIn();
const bool busy = g_authBusy.load(std::memory_order_acquire);
const float actionButtonWidth = S(110.f);
const float actionButtonHeight = S(36.f);
const float dotRadius = S(10.f);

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
const float panelW = (availW < S(300.f)) ? S(300.f) : availW;
const float panelH = (availH < 3.f * actionButtonHeight) ? 3.f * actionButtonHeight : availH;
ImGui::BeginChild("account_centered_body", ImVec2(panelW, panelH), false,
                  ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoBackground);

// The two rows, with equal space above, between and below them.
const float rowGap = (panelH - 2.f * actionButtonHeight) / 3.f;
const float topRowY = rowGap;
const float bottomRowY = 2.f * rowGap + actionButtonHeight;
const float lineHeight = ImGui::GetTextLineHeight();
const float framePadX = ImGui::GetStyle().FramePadding.x;

// A button wide enough for its label, and at least as wide as Sign in and Sign out.
auto buttonWidth = [&](const char* label) {
    const float fit = ImGui::CalcTextSize(label).x + 2.f * framePadX + S(16.f);
    return fit > actionButtonWidth ? fit : actionButtonWidth;
};
// The x of each of a row's items, spread evenly: equal space before, between and after them.
auto spread = [&](std::initializer_list<float> widths, float* xs) {
    float total = 0.f;
    for (float w : widths)
        total += w;
    float gap = (panelW - total) / static_cast<float>(widths.size() + 1);
    if (gap < 0.f)
        gap = 0.f;
    float x = gap;
    int i = 0;
    for (float w : widths)
    {
        xs[i++] = x;
        x += w + gap;
    }
};

// The status line: the coloured dot and the text, centred in a row.
const float statusW = dotRadius * 2.f + S(8.f) + ImGui::CalcTextSize(authText.c_str()).x;
auto drawStatus = [&](float x, float rowY) {
    ImGui::SetCursorPos(ImVec2(x, rowY + (actionButtonHeight - lineHeight) * 0.5f));
    ImDrawList* drawList = ImGui::GetWindowDrawList();
    const ImVec2 dotCenter(ImGui::GetCursorScreenPos().x + dotRadius,
                           ImGui::GetCursorScreenPos().y + lineHeight * 0.5f);
    drawList->AddCircleFilled(dotCenter, dotRadius, ImGui::ColorConvertFloat4ToU32(authColor), 24);
    ImGui::Dummy(ImVec2(dotRadius * 2.f, lineHeight));
    ImGui::SameLine(0.f, S(8.f));
    ImGui::TextUnformatted(authText.c_str());
};

float xs[2] = {};
if (loggedIn || busy)
{
    // The status line, then Manage Account and Sign out under it. Plain buttons: once
    // signed in, the footer's button is the default (blue, Return).
    spread({statusW}, xs);
    drawStatus(xs[0], topRowY);

    const char* manageLabel = "Manage Account";
    const float manageW = buttonWidth(manageLabel);
    spread({manageW, actionButtonWidth}, xs);
    ImGui::BeginDisabled(AskingSomething());
    ImGui::SetCursorPos(ImVec2(xs[0], bottomRowY));
    if (ImGui::Button(manageLabel, ImVec2(manageW, actionButtonHeight)))
        PlatformUtils::OpenURLExternally(kUrlMyAccount);
    ImGui::EndDisabled();
    ImGui::BeginDisabled(busy || AskingSomething());
    ImGui::SetCursorPos(ImVec2(xs[1], bottomRowY));
    if (ImGui::Button("Sign out", ImVec2(actionButtonWidth, actionButtonHeight)))
        AskToSignOut();
    ImGui::EndDisabled();
}
else
{
    // The status line and Sign in side by side, then the signup link under them.
    spread({statusW, actionButtonWidth}, xs);
    drawStatus(xs[0], topRowY);

    // Sign in, the default button (blue, Return) while signed out.
    ImGui::SetCursorPos(ImVec2(xs[1], topRowY));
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

    const char* signupLabel = "Need an account? Create one";
    const float signupW = buttonWidth(signupLabel);
    spread({signupW}, xs);
    ImGui::SetCursorPos(ImVec2(xs[0], bottomRowY));
    ImGui::PushStyleColor(ImGuiCol_Button, Palette().secondaryButton);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, Palette().secondaryButtonHovered);
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, Palette().secondaryButtonActive);
    ImGui::PushStyleColor(ImGuiCol_Text, Palette().text);
    if (ImGui::Button(signupLabel, ImVec2(signupW, actionButtonHeight)))
        PlatformUtils::OpenURLExternally(kUrlCreateAccount);
    ImGui::PopStyleColor(4);
}

ImGui::EndChild();
