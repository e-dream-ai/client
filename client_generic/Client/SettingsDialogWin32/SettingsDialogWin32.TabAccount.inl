// As on the Mac: the Email row, then the Code row with Send Code (later Validate) at its
// right, the status line, Start again under it, and the signup link. Once signed in, the
// status line and Sign out at the bottom right. The requests run off the UI thread (see
// StartAuthRequest); the controls are off until they come back.
const bool loggedIn = EDreamClient::IsLoggedIn();
const bool busy = g_authBusy.load(std::memory_order_acquire);
const float actionButtonWidth = S(100.f);
const float actionButtonHeight = S(30.f);
const float sidePadding = S(60.f);
const float rowGap = S(10.f);

ImVec4 authColor = ImVec4(0.89f, 0.20f, 0.24f, 1.0f);
std::string authText = "Please sign in.";
if (loggedIn)
{
    authColor = ImVec4(0.18f, 0.72f, 0.29f, 1.0f);
    authText = std::string("Signed in as ") + g_nicknameBuf;
}
else if (busy)
{
    authColor = ImVec4(0.95f, 0.66f, 0.18f, 1.0f);
    authText = g_authJob == AuthJob::SendCode   ? "Sending..."
               : g_authJob == AuthJob::Validate ? "Verifying..."
                                                : "Signing out...";
}
else if (g_sentCode)
{
    authColor = ImVec4(0.95f, 0.66f, 0.18f, 1.0f);
    authText = "Check your email for a 6-digit, one-time code";
}

const float availW = ImGui::GetContentRegionAvail().x;
const float availH = ImGui::GetContentRegionAvail().y;
const float safePanelWidth = (availW < S(300.f)) ? S(300.f) : availW;
const float frameH = ImGui::GetFrameHeight();
const float lineHeight = ImGui::GetTextLineHeight();
const float formHeight = 2.f * frameH + lineHeight + 2.f * actionButtonHeight + 4.f * rowGap + S(10.f);
const float topPad = (availH - formHeight) * 0.5f;
if (topPad > 0.f)
    ImGui::Dummy(ImVec2(0.f, topPad));

ImGui::BeginChild("account_centered_body", ImVec2(safePanelWidth, formHeight), false,
                  ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoBackground);

const float leftX = sidePadding;
const float rightX = safePanelWidth - sidePadding; // the right edge of the fields and buttons
const float contentW = rightX - leftX;

// The coloured dot and the status text, on one line.
const auto statusLine = [&]() {
    ImGui::SetCursorPosX(leftX);
    ImDrawList* drawList = ImGui::GetWindowDrawList();
    const float dotRadius = S(6.f);
    const ImVec2 dotCenter(ImGui::GetCursorScreenPos().x + dotRadius,
                           ImGui::GetCursorScreenPos().y + lineHeight * 0.5f);
    drawList->AddCircleFilled(dotCenter, dotRadius, ImGui::ColorConvertFloat4ToU32(authColor), 24);
    ImGui::Dummy(ImVec2(dotRadius * 2.f, lineHeight));
    ImGui::SameLine(0.f, S(8.f));
    ImGui::TextUnformatted(authText.c_str());
};

// The default (blue) button: Send Code or Validate while signed out, unless just signed out.
const auto pushAccent = [&]() {
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.00f, 0.48f, 1.00f, 1.00f));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.10f, 0.56f, 1.00f, 1.00f));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.00f, 0.40f, 0.86f, 1.00f));
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.f, 1.f, 1.f, 1.f));
    if (g_boldUiFont)
        ImGui::PushFont(g_boldUiFont);
};
const auto popAccent = [&]() {
    if (g_boldUiFont)
        ImGui::PopFont();
    ImGui::PopStyleColor(4);
};

if (loggedIn)
{
    statusLine();

    // Sign out at the bottom right, where Need an account is while signed out.
    ImGui::SetCursorPos(ImVec2(rightX - actionButtonWidth, formHeight - actionButtonHeight - S(2.f)));
    ImGui::BeginDisabled(busy);
    if (ImGui::Button("Sign out", ImVec2(actionButtonWidth, actionButtonHeight)))
    {
        std::strncpy(g_previousLoginEmailBuf, g_nicknameBuf, sizeof g_previousLoginEmailBuf - 1);
        g_previousLoginEmailBuf[sizeof g_previousLoginEmailBuf - 1] = '\0';
        g_hasPreviousLoginEmail = true;
        StartAuthRequest(AuthJob::SignOut);
    }
    ImGui::EndDisabled();
}
else
{
    const float fieldGap = S(10.f);
    const float emailLabelW = ImGui::CalcTextSize("Email:").x;
    const float codeLabelW = ImGui::CalcTextSize("Code:").x;
    const float labelW = (emailLabelW > codeLabelW) ? emailLabelW : codeLabelW;
    const float fieldX = leftX + labelW + fieldGap;
    const float codeInputW = S(96.f); // Match the compact macOS code input.

    // Email.
    ImGui::SetCursorPosX(leftX + labelW - emailLabelW);
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("Email:");
    ImGui::SameLine(0.f, 0.f);
    ImGui::SetCursorPosX(fieldX);
    ImGui::BeginDisabled(g_sentCode || busy);
    ImGui::PushItemWidth(rightX - fieldX);
    // EnterReturnsTrue: pressing Return in the email field triggers Send Code.
    const bool emailEnter = InputTextWithPlaceholder("##email", "eg: john@smith.com", g_nicknameBuf,
                                                     sizeof g_nicknameBuf, ImGuiInputTextFlags_EnterReturnsTrue);
    if (ImGui::IsItemEdited())
        g_justSignedOut = false; // typing an email hands Return back to Send Code
    DrawFocusedInputDecoration(ImGui::IsItemActive() || ImGui::IsItemFocused());
    ImGui::PopItemWidth();
    ImGui::EndDisabled();

    // Code, with Send Code / Validate at the right of the row.
    ImGui::Dummy(ImVec2(0.f, rowGap - ImGui::GetStyle().ItemSpacing.y));
    const float codeRowY = ImGui::GetCursorPosY();
    ImGui::SetCursorPosX(leftX + labelW - codeLabelW);
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("Code:");
    ImGui::SameLine(0.f, 0.f);
    ImGui::SetCursorPosX(fieldX);
    ImGui::BeginDisabled(!g_sentCode || busy);
    ImGui::PushItemWidth(codeInputW);
    // EnterReturnsTrue: pressing Return in the code field triggers Validate.
    const bool codeEnter = InputTextWithPlaceholder("##code", "", g_codeBuf, sizeof g_codeBuf,
                                                    ImGuiInputTextFlags_CallbackCharFilter |
                                                        ImGuiInputTextFlags_CallbackEdit |
                                                        ImGuiInputTextFlags_EnterReturnsTrue,
                                                    FilterDigitsOnly);
    StripNonDigits(g_codeBuf);
    DrawFocusedInputDecoration(ImGui::IsItemActive() || ImGui::IsItemFocused());
    ImGui::PopItemWidth();
    ImGui::EndDisabled();

    const bool accent = !g_justSignedOut;
    ImGui::SetCursorPos(ImVec2(rightX - actionButtonWidth, codeRowY + (frameH - actionButtonHeight) * 0.5f));
    if (!g_sentCode)
    {
        // Off, and plain, until the field holds a valid email, as in the wizard.
        const bool canSend = !busy && IsLikelyEmail(g_nicknameBuf);
        ImGui::BeginDisabled(!canSend);
        if (accent && canSend)
            pushAccent();
        const bool sendClicked = ImGui::Button("Send Code", ImVec2(actionButtonWidth, actionButtonHeight));
        if (accent && canSend)
            popAccent();
        ImGui::EndDisabled();
        if ((sendClicked || emailEnter) && canSend)
        {
            TrimWhitespaceInPlace(g_nicknameBuf);
            g_Settings()->Set("settings.generator.nickname", std::string(g_nicknameBuf));
            g_Settings()->Storage()->Commit();
            g_justSignedOut = false;
            StartAuthRequest(AuthJob::SendCode);
        }
    }
    else
    {
        // Grey until the code has 6 digits, then the accent button: a faded accent didn't
        // show the difference (#1062).
        const bool canValidate = std::strlen(g_codeBuf) == 6 && !busy;
        ImGui::BeginDisabled(!canValidate);
        if (canValidate)
            pushAccent();
        const bool validateClicked = ImGui::Button("Validate", ImVec2(actionButtonWidth, actionButtonHeight));
        if (canValidate)
            popAccent();
        ImGui::EndDisabled();
        if ((validateClicked || codeEnter) && canValidate)
        {
            StripNonDigits(g_codeBuf);
            StartAuthRequest(AuthJob::Validate, std::string(g_codeBuf));
        }
    }

    // The status line, then Start again under it at the right.
    const float statusY = codeRowY + frameH + rowGap;
    ImGui::SetCursorPosY(statusY);
    statusLine();
    // Close under the status line, to leave a gap above the signup link.
    ImGui::SetCursorPos(ImVec2(rightX - actionButtonWidth, statusY + lineHeight + S(4.f)));
    ImGui::BeginDisabled(!g_sentCode || busy);
    if (ImGui::Button("Start again", ImVec2(actionButtonWidth, actionButtonHeight)))
    {
        g_sentCode = false;
        g_codeBuf[0] = '\0';
        SetStatus("Code flow restarted.");
    }
    ImGui::EndDisabled();

    // The signup link, across the bottom.
    ImGui::SetCursorPos(ImVec2(leftX, formHeight - actionButtonHeight - S(2.f)));
    ImGui::PushStyleColor(ImGuiCol_Button, Palette().secondaryButton);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, Palette().secondaryButtonHovered);
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, Palette().secondaryButtonActive);
    ImGui::PushStyleColor(ImGuiCol_Text, Palette().text);
    if (ImGui::Button("Need an account? Create one", ImVec2(contentW, actionButtonHeight)))
        PlatformUtils::OpenURLExternally(kUrlCreateAccount);
    ImGui::PopStyleColor(4);
}

ImGui::EndChild();
