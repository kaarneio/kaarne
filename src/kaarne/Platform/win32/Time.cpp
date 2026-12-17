// SPDX-License-Identifier: AGPL-3.0-or-later
// Platform::Time -- Windows backend.

#include "kaarne/Platform/Time.hpp"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <Windows.h>

namespace kaarne::Platform
{
    bool utc_tm(std::time_t t, std::tm& out)
    {
        return gmtime_s(&out, &t) == 0;
    }

    namespace
    {
        [[nodiscard]] std::uint64_t filetime_ticks(const FILETIME& ft)
        {
            return (static_cast<std::uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
        }
    } // namespace

    std::optional<CpuTimes> machine_cpu_times()
    {
        FILETIME idle{};
        FILETIME kernel{};
        FILETIME user{};
        if (!GetSystemTimes(&idle, &kernel, &user))
        {
            return std::nullopt;
        }
        // Kernel time already includes idle time.
        return CpuTimes{.idle = filetime_ticks(idle), .total = filetime_ticks(kernel) + filetime_ticks(user)};
    }
} // namespace kaarne::Platform
