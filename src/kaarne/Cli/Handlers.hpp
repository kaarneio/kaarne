// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The production handler groups, one file each.
// Every handler is its own final CLIHandler type forwarding to the existing
// run_* entry point; make_default_handlers (Dispatcher.cpp's caller side,
// Handlers.cpp) collects them.

#include "kaarne/Cli/CLIHandler.hpp"
#include "kaarne/Cli/Dispatcher.hpp"

#include <memory>
#include <vector>

namespace kaarne::Cli
{
    using HandlerList = std::vector<std::unique_ptr<CLIHandler>>;

    // AdminHandlers.cpp: principals, workspaces, repos, agent profiles,
    // maintenance and the database reports.
    void append_admin_handlers(HandlerList& handlers);
    // ConfigHandlers.cpp: the config.json setters, --show-roots and the
    // build launcher writers.
    void append_config_handlers(HandlerList& handlers);
    // ToolHandlers.cpp: --version and the bare-word commands (setup,
    // claudemd, gate, storage, doctor, model-host).
    void append_tool_handlers(HandlerList& handlers);
    // DesktopHandlers.cpp: `desktop`.
    void append_desktop_handlers(HandlerList& handlers);
    // DaemonHandlers.cpp: --stop, --restart, --detach, --detached-child, --witness-daemon.
    void append_daemon_handlers(HandlerList& handlers, const DaemonHooks& hooks);
} // namespace kaarne::Cli
