// SPDX-License-Identifier: AGPL-3.0-or-later
// Platform::Paths -- the portable half (no OS API): the ASCII fold rule and the list joiner. The
// per-OS half is win32/Paths.cpp or posix/Paths.cpp (chosen in CMakeLists.txt).

#include "kaarne/Platform/Paths.hpp"

#include <cctype>

namespace kaarne::Platform
{
    std::string path_key_fold_ascii(std::string text)
    {
        // std::tolower(unsigned char): ASCII-only fold, locale-independent in the "C" locale this
        // process runs in; a UTF-8 continuation byte is never in a-z/A-Z so it passes through.
        for (char& c : text)
        {
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
        return text;
    }

    std::string join_path_list(const std::vector<std::string>& parts, char separator)
    {
        std::string joined;
        for (std::size_t i = 0; i < parts.size(); ++i)
        {
            if (i > 0)
            {
                joined += separator;
            }
            joined += parts[i];
        }
        return joined;
    }
} // namespace kaarne::Platform
