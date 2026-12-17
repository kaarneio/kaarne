// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/TextUtils.hpp"

namespace kaarne
{
    std::string truncate_utf8_safe(std::string_view s, std::size_t max_bytes)
    {
        if (s.size() <= max_bytes)
        {
            return std::string(s);
        }
        std::size_t cut = max_bytes;
        while (cut > 0 && (static_cast<unsigned char>(s[cut]) & 0xC0) == 0x80)
        {
            --cut;
        }
        return std::string(s.substr(0, cut));
    }
} // namespace kaarne
