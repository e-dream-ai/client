#pragma once
// The words of the controls help, in one place. Every dialog that shows it reads them from
// here: the settings' Controls tab and the first-time setup's tips panel, on the Mac
// (MacBuild/KeysHelpApple.inl) and on Windows and Linux (KeysHelpImGui.inl and the dialogs
// that include it). Each platform keeps its own layout.

namespace ControlsHelp
{

// Left column: the keyboard, one paragraph each.
static const char* const kKeysParagraphs[] = {
    "Keyboard commands:",
    "Use the left and right arrow keys to navigate the playlist.",
    ("Use the up arrow key to like a dream, and the down arrow key to dislike and delete a "
     "dream, and never see it again."),
    "Infinidream learns from you and from everyone to generate better dreams.",
    "Use the A and D keys to adjust the speed of playback.",
    "Press F1 to see more keyboard controls.",
};

// Right column, top: the playlist browser.
static const char* const kPlaylistText =
    "Change your dreams by selecting a playlist from the browser. Click the button on a "
    "thumbnail to start that playlist.";
static const char* const kPlaylistButton = "Open playlist browser";

// Right column, bottom: the web remote.
static const char* const kRemoteText =
    "You can also use the remote control on your phone or in a web browser. It's good for "
    "controlling the screensaver:";
static const char* const kRemoteButton = "Open web remote";

} // namespace ControlsHelp
