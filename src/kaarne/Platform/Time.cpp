// SPDX-License-Identifier: AGPL-3.0-or-later
// Platform::Time -- the portable stamps built on the backend's utc_tm (win32/Time.cpp, posix/Time.cpp).

#include "kaarne/Platform/Time.hpp"

namespace kaarne::Platform
{
    std::string utc_iso8601(std::time_t t)
    {
        char stamp[32] = "unknown-time";
        std::tm utc{};
        if (utc_tm(t, utc))
        {
            std::strftime(stamp, sizeof(stamp), "%Y-%m-%dT%H:%M:%SZ", &utc);
        }
        return stamp;
    }

    std::string utc_iso8601(std::chrono::system_clock::time_point t)
    {
        return utc_iso8601(std::chrono::system_clock::to_time_t(t));
    }

    std::string utc_iso8601_now()
    {
        return utc_iso8601(std::time(nullptr));
    }
} // namespace kaarne::Platform
