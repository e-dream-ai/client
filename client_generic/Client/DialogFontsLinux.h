#ifndef _DIALOGFONTSLINUX_H_
#define _DIALOGFONTSLINUX_H_

// Font files for the Linux ImGui dialogs (first-run wizard, Settings).

#include "PlatformUtils.h"

#include <filesystem>
#include <initializer_list>
#include <map>
#include <string>
#include <system_error>

// The first of these font files found, by file name, or "" for none. The usual folders are
// tried first; then everything under the system font folders, since distributions differ:
// Fedora keeps each family in a folder of its own (google-noto-vf/, dejavu-sans-fonts/,
// liberation-sans/), which the folder list missed, so its dialogs fell back to ImGui's 13 px
// ProggyClean (code review L24).
inline std::string FindDialogFont(std::initializer_list<const char*> names)
{
    static const char* const kDirs[] = {
        "/usr/share/fonts/TTF/",
        "/usr/share/fonts/truetype/",
        "/usr/share/fonts/noto/",
        "/usr/share/fonts/truetype/noto/",
        "/usr/share/fonts/truetype/dejavu/",
        "/usr/share/fonts/truetype/liberation/",
        "/usr/share/fonts/truetype/freefont/",
        "/usr/share/fonts/",
    };
    std::error_code ec;
    for (const char* name : names)
        for (const char* dir : kDirs)
        {
            const std::filesystem::path path = std::filesystem::path(dir) / name;
            if (std::filesystem::is_regular_file(path, ec))
                return path.string();
        }

    std::map<std::string, std::string> found;
    for (const char* name : names)
        found[name];
    for (const char* root : {"/usr/share/fonts", "/usr/local/share/fonts"})
    {
        std::filesystem::recursive_directory_iterator it(
            root, std::filesystem::directory_options::skip_permission_denied, ec);
        for (const std::filesystem::recursive_directory_iterator end; !ec && it != end;
             it.increment(ec))
        {
            const auto match = found.find(it->path().filename().string());
            if (match != found.end() && match->second.empty() && it->is_regular_file(ec))
                match->second = it->path().string();
        }
        ec.clear();
    }
    for (const char* name : names)
        if (!found[name].empty())
            return found[name];
    return {};
}

// Lato, which ships next to the binary for the HUD: the dialogs' last resort, better than
// 13 px ProggyClean. "" if it's missing too.
inline std::string BundledDialogFont()
{
    std::error_code ec;
    const std::string path = PlatformUtils::GetWorkingDir() + "Lato-Regular.ttf";
    return std::filesystem::is_regular_file(path, ec) ? path : std::string();
}

#endif
