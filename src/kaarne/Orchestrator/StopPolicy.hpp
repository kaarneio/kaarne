// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The process-STOP POLICY, moved out of the
// Windows arm of ProcessSupervisor.cpp so every OS applies the same rules. Mechanisms (how a process is
// enumerated, identified and signalled) live in src/kaarne/Platform/**; WHICH images may never be stopped is
// policy and lives here, as data per OS.
//
// Every list here is a REFUSAL list or a narrowing allow-list over candidates that a trust-respecting walk
// already produced. Nothing in this file ever SELECTS a process to stop, and nothing anywhere in Kaarne stops
// a process by name or pattern (the standing rule: PID plus verified identity only).
//
// Matching: the basename of an image path (or a bare file name). Windows compares ASCII case-insensitively
// (the old `_wcsicmp` in the C locale); Linux compares exactly (file names are case-sensitive there).
// Both OS tables are always compiled and are callable on every OS (`os` parameter), so the lists are
// pinned by tests everywhere; the overloads without `os` use the build's own OS.

#include <string_view>

namespace kaarne::Orchestrator::StopPolicy
{
    enum class Os
    {
        windows,
        linux_os, // not `linux`: GCC predefines that name as a macro in gnu++ modes
    };

    // The OS this build runs on.
    [[nodiscard]] Os current_os();

    // The file-name part of `image` (after the last '/' or '\\').
    [[nodiscard]] std::string_view image_basename(std::string_view image);

    // The absolute floor: never stopped, whatever any other signal says (browsers, the desktop shell and
    // display server, terminals and their hosts, IDEs, login/session infrastructure, kaarne-desktop).
    [[nodiscard]] bool is_hard_blocked_image(std::string_view image, Os os);
    [[nodiscard]] bool is_hard_blocked_image(std::string_view image);

    // Kaarne's own binaries, the test suite's established stand-ins and the tools Kaarne legitimately spawns.
    // Only ever narrows a candidate list a trust-respecting walk already produced.
    [[nodiscard]] bool is_trusted_standin_image(std::string_view image, Os os);
    [[nodiscard]] bool is_trusted_standin_image(std::string_view image);

    // Shared build servers a session may have started but other work depends on (sccache, mspdbsrv).
    [[nodiscard]] bool is_shared_server_image(std::string_view image, Os os);
    [[nodiscard]] bool is_shared_server_image(std::string_view image);

    // Console-subsystem plumbing that exits with its last client (conhost/OpenConsole on Windows; none on
    // Linux): walked through, never returned as a descendant, never stopped.
    [[nodiscard]] bool is_console_host_image(std::string_view image, Os os);
    [[nodiscard]] bool is_console_host_image(std::string_view image);
} // namespace kaarne::Orchestrator::StopPolicy
