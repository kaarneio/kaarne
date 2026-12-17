// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Platform/Environment.hpp"

#include "kaarne/Platform/ChildProcess.hpp" // inherited_environment(): the one POSIX startup snapshot

// POSIX backend of Platform::Environment. The snapshot is NOT a second one: it is the vector
// Platform::inherited_environment() captured once (std::call_once over `environ`), the same one
// AgentProcess::spawn's child_environment() builds every child from. Names are case-sensitive here.

namespace kaarne::Platform
{
    EnvNameCase native_env_name_case()
    {
        return EnvNameCase::exact;
    }

    void ensure_startup_environment()
    {
        (void)inherited_environment();
    }

    std::vector<EnvEntry> startup_environment()
    {
        std::vector<EnvEntry> entries;
        for (const std::string& raw : inherited_environment())
        {
            if (auto entry = parse_env_entry(raw))
            {
                entries.push_back(std::move(*entry));
            }
        }
        return entries;
    }
} // namespace kaarne::Platform
