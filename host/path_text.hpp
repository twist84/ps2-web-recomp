#pragma once

#include <filesystem>
#include <string>
#include <string_view>

// Paths as UTF-8 whatever the platform's own encoding is.
inline std::string path_text(const std::filesystem::path& path)
{
    const auto text = path.u8string();
    return {text.begin(), text.end()};
}

inline std::filesystem::path text_path(std::string_view text)
{
    return {std::u8string(text.begin(), text.end())};
}
