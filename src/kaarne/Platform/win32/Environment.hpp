// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// WINDOWS ONLY: include it from `#ifdef _WIN32` code (like win32/ChildStdio.hpp).
// The raw wide form of Platform::Environment's startup snapshot, for the one consumer that must hand
// CreateProcessW the exact bytes it captured: Orchestrator::EnvironmentSnapshot (AgentProcess::spawn's
// environment block). A round trip through UTF-8 would not be byte-exact for a value holding an unpaired
// surrogate, so the wide entries are exposed as they were read. Everything else uses Environment.hpp.

#include <string>
#include <vector>

namespace kaarne::Platform::win32
{
    // A private COPY of the startup snapshot's raw "name=value" entries -- exactly what one
    // GetEnvironmentStringsW() returned after NoDefaultCurrentDirectoryInExePath was set (both once, under
    // std::call_once). Calls ensure_startup_environment() itself. Empty only if the snapshot failed.
    [[nodiscard]] std::vector<std::wstring> startup_environment_wide();
} // namespace kaarne::Platform::win32
