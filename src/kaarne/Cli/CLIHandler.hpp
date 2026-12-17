// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The top-level
// `kaarne` command line is a set of commands, each one a CLIHandler. main.cpp
// only hands argv to Cli::run_command_line (Dispatcher.hpp); which commands
// exist, in what order they run and whether they need an admin principal is
// the constexpr table in CommandTable.hpp. A handler is a thin forwarder to
// the existing run_* entry point -- it holds no logic of its own.

#include <string_view>
#include <string>
#include <vector>

namespace kaarne::Cli
{
    class CLIHandler
    {
    public:
        virtual ~CLIHandler() = default;
        CLIHandler(const CLIHandler&) = delete;
        CLIHandler& operator=(const CLIHandler&) = delete;

        // The command token exactly as the table's CommandSpec::name spells
        // it ("--add-principal", "setup"); the dispatcher pairs a handler
        // with its table row by this name.
        [[nodiscard]] virtual std::string_view name() const = 0;

        // `args` is this command's own segment of the command line: every
        // token after the command token up to the next command (see
        // Dispatcher.hpp for how the line is partitioned). Returns the exit
        // code; non-zero stops the rest of the sequence.
        [[nodiscard]] virtual int run(const std::vector<std::string>& args) = 0;

    protected:
        CLIHandler() = default;
    };
} // namespace kaarne::Cli
