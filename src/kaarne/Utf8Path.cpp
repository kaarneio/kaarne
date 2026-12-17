// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Utf8Path.hpp"

namespace kaarne
{
    std::filesystem::path path_from_utf8(std::string_view utf8_bytes)
    {
        return std::filesystem::path(std::u8string(reinterpret_cast<const char8_t*>(utf8_bytes.data()), utf8_bytes.size()));
    }

    std::string utf8_string(const std::filesystem::path& p)
    {
        const std::u8string u8 = p.u8string();
        return std::string(u8.begin(), u8.end());
    }
} // namespace kaarne
