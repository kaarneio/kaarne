// SPDX-License-Identifier: AGPL-3.0-or-later
// Platform::SystemInfo, POSIX backend -- see SystemInfo.hpp.
#include "kaarne/Platform/SystemInfo.hpp"

#include <unistd.h>

#include <fstream>
#include <iterator>

namespace kaarne::Platform
{
    std::optional<MemoryInfo> system_memory()
    {
        std::ifstream in("/proc/meminfo", std::ios::binary);
        if (!in)
        {
            return std::nullopt;
        }
        const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        return parse_meminfo(text);
    }

    // Not covered on POSIX (see SystemInfo.hpp): Linux overcommit makes the commit numbers advisory.
    std::optional<CommitCharge> system_commit()
    {
        return std::nullopt;
    }

    std::vector<ProcessCommit> top_process_commits(std::size_t)
    {
        return {};
    }

    std::string host_name()
    {
        char name[256] = {};
        if (gethostname(name, sizeof(name) - 1) != 0)
        {
            return {};
        }
        return name;
    }
} // namespace kaarne::Platform
