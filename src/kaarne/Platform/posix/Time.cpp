// SPDX-License-Identifier: AGPL-3.0-or-later
// Platform::Time -- POSIX backend.

#include "kaarne/Platform/Time.hpp"

#include <fstream>
#include <sstream>
#include <string>

namespace kaarne::Platform
{
    bool utc_tm(std::time_t t, std::tm& out)
    {
        return gmtime_r(&t, &out) != nullptr;
    }

    std::optional<CpuTimes> machine_cpu_times()
    {
        // "cpu  user nice system idle iowait irq softirq steal ..." -- idle = idle + iowait.
        std::ifstream stat("/proc/stat");
        std::string line;
        if (!stat || !std::getline(stat, line))
        {
            return std::nullopt;
        }
        std::istringstream in(line);
        std::string label;
        in >> label;
        if (label != "cpu")
        {
            return std::nullopt;
        }
        std::uint64_t fields[8] = {};
        for (auto& field : fields)
        {
            if (!(in >> field))
            {
                break;
            }
        }
        std::uint64_t total = 0;
        for (const auto field : fields)
        {
            total += field;
        }
        return CpuTimes{.idle = fields[3] + fields[4], .total = total};
    }
} // namespace kaarne::Platform
