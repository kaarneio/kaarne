// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Orchestrator/EnvironmentSnapshot.hpp"

#ifdef _WIN32
#include "kaarne/Platform/Environment.hpp"
#include "kaarne/Platform/win32/Environment.hpp"

// The one-time set-then-snapshot (std::call_once, the
// process-wide mutex, the single GetEnvironmentStringsW) lives unchanged in Platform/win32/Environment.cpp,
// so the Platform::Environment seam (child env NAMES, name semantics, allow-list construction) and every
// child block AgentProcess::spawn builds read ONE snapshot. This API is unchanged and forwards to it.

namespace kaarne::Orchestrator::EnvironmentSnapshot
{
    void ensure_initialized()
    {
        Platform::ensure_startup_environment();
    }

    std::vector<std::wstring> snapshot_entries()
    {
        return Platform::win32::startup_environment_wide();
    }
} // namespace kaarne::Orchestrator::EnvironmentSnapshot

#endif
