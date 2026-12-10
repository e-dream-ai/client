#pragma once

// Double-click selects the word under the mouse in an ImGui text field (#1098).
//
// ImGui's own double-click selects from the word start left of the click to the next one
// right of it, with only a few separators: '@' isn't one, and the selection runs on past a
// '.'. In "someone@example.com" a double-click on "example" selected "someone@example.".
// Here a word is a run of letters, digits, '_' and non-ASCII characters; a double-click on
// spaces selects the spaces, and on any other character just that character, as native
// fields do. Triple-click, drag and the keyboard are ImGui's.

#include <imgui.h>
#include <imgui_internal.h>

namespace ImGuiWordSelect
{

namespace Detail
{

struct Click
{
    bool  pending = false;
    float x       = 0.f; // the mouse, from the text's left edge, in pixels
};

// 0: space, 1: part of a word, 2: anything else (punctuation, a run of one).
inline int CharClass(unsigned char c)
{
    if (c == ' ' || c == '\t')
        return 0;
    if (c >= 0x80 || c == '_' || (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'))
        return 1;
    return 2;
}

inline int NextChar(const char* s, int i, int len)
{
    ++i;
    while (i < len && (static_cast<unsigned char>(s[i]) & 0xC0) == 0x80)
        ++i;
    return i;
}

inline int Callback(ImGuiInputTextCallbackData* data)
{
    Click* click = static_cast<Click*>(data->UserData);
    if (data->EventFlag != ImGuiInputTextFlags_CallbackAlways || !click->pending)
        return 0;
    click->pending = false;
    const char* s  = data->Buf;
    const int len  = data->BufTextLen;
    if (len == 0)
        return 0;

    // The character under the mouse: the last one if the click is past the end.
    int hit = 0;
    for (int i = 0; i < len;)
    {
        const int next = NextChar(s, i, len);
        hit            = i;
        if (ImGui::CalcTextSize(s, s + next).x > click->x)
            break;
        i = next;
    }

    const int cls = CharClass(static_cast<unsigned char>(s[hit]));
    int start     = hit;
    int end       = NextChar(s, hit, len);
    if (cls != 2)
    {
        while (start > 0 && CharClass(static_cast<unsigned char>(s[start - 1])) == cls)
            --start;
        while (end < len && CharClass(static_cast<unsigned char>(s[end])) == cls)
            ++end;
    }
    data->SelectionStart = start;
    data->SelectionEnd   = end;
    data->CursorPos      = end;
    return 0;
}

} // namespace Detail

// ImGui::InputTextWithHint, with the double-click above. Takes no callback of its own.
inline bool InputTextWithHint(const char* label, const char* hint, char* buf, size_t bufSize,
                              ImGuiInputTextFlags flags = 0)
{
    static Detail::Click click;
    ImGuiContext& g      = *ImGui::GetCurrentContext();
    const ImGuiIO& io    = ImGui::GetIO();
    const ImGuiID id     = ImGui::GetID(label);
    const ImVec2 min     = ImGui::GetCursorScreenPos();
    const ImVec2 max(min.x + ImGui::CalcItemWidth(), min.y + ImGui::GetFrameHeight());

    // The second click of a double-click, on this field while it's being edited: ImGui does
    // its own word selection, and the callback, later in the same call, replaces it.
    click.pending = false;
    if (g.ActiveId == id && io.MouseClicked[0] && io.MouseClickedCount[0] == 2 && !io.KeyShift &&
        ImGui::IsMouseHoveringRect(min, max))
    {
        const ImGuiInputTextState* state = ImGui::GetInputTextState(id);
        click.pending = true;
        click.x = io.MousePos.x - min.x - g.Style.FramePadding.x + (state ? state->Scroll.x : 0.f);
    }
    return ImGui::InputTextWithHint(label, hint, buf, bufSize, flags | ImGuiInputTextFlags_CallbackAlways,
                                    Detail::Callback, &click);
}

} // namespace ImGuiWordSelect
