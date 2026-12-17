// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace kaarne
{
    // What
    // the top-level `kaarne` command line asks for, decided from argv alone (no
    // environment, no I/O) so it can be unit-tested without starting anything.
    //
    // main.cpp's own if-chain still dispatches every known flag and word; this
    // function is the guard at the bottom of that chain: only StartDaemon may
    // fall through to the daemon start path. Which daemon (stdio, or http when
    // KAARNE_HTTP_PORT holds a valid port) stays main.cpp's own env decision.
    //
    // It is top-level dispatch, not model-host logic, and belongs with the
    // CLIHandler refactor when that lands.
    enum class TopLevelRoute
    {
        StartDaemon,    // no arguments at all
        Flag,           // args[0] starts with '-': the flag chain (an unknown flag is refused there)
        KnownCommand,   // a bare command word main.cpp dispatches (help, setup, claudemd, gate)
        ModelHost,      // "model-host" -> kaarne::ModelHost::run
        UnknownCommand, // any other bare first word, including "": usage on stderr, exit 2
    };

    [[nodiscard]] TopLevelRoute classify_top_level(const std::vector<std::string>& args);

    // The bare command words main.cpp dispatches other than "model-host".
    [[nodiscard]] const std::vector<std::string_view>& known_command_words();
} // namespace kaarne
