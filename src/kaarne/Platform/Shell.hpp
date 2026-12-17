// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// Platform::Shell: how this OS runs the
// build tool's generated launcher script.
//
// The build tool never names cmd.exe or /bin/sh itself. It runs the launcher through CommandSpec's
// CommandHost::script (Process.hpp), which renders `cmd.exe /c "<launcher> <mode> ..."` on Windows and the
// argv `/bin/sh <launcher> <mode> ...` on POSIX (no shell string there, so a path or a ninja target is
// never re-parsed by a shell; an `all` chain is the one `/bin/sh -c` line, every word sh-quoted). This
// interface names WHICH launcher that host runs: provisioning writes both (Orchestrator/Worktree.cpp
// write_build_launchers), the build tool picks this OS's one.
//
// win32: kaarne-build.bat; posix: kaarne-build.sh.
#include <string_view>

namespace kaarne::Platform
{
    [[nodiscard]] std::string_view build_launcher_file_name();
} // namespace kaarne::Platform
