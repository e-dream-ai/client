// Minimal stand-in for TupleStorage/Settings.h: a data folder and string settings.
#pragma once
#include <map>
#include <string>
#include <string_view>

namespace content_folder_test
{
struct Settings
{
    std::string root;  // ends with a separator, like the real Root()
    std::map<std::string, std::string, std::less<>> values;

    std::string Root() const { return root; }
    std::string Get(std::string_view key, const std::string& fallback)
    {
        auto it = values.find(key);
        return it == values.end() ? fallback : it->second;
    }
};
inline Settings g_settings;
} // namespace content_folder_test

inline content_folder_test::Settings* g_Settings() { return &content_folder_test::g_settings; }
