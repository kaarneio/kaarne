// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include <ostream>
#include <stop_token>
#include <string>
#include <vector>

// The model-host verbs.
// The process itself is ModelHostProcess.hpp; detach / stop / the singleton
// are DaemonControl's, by kind (DaemonControl::ProcessKind::model_host).
namespace kaarne::ModelHost
{
    // `kaarne model-host run [--config <path>] [--detach]`: the long-lived
    // process (foreground, or relaunched detached like the daemon). One per
    // KAARNE_HOME: a second one exits kExitSingleton (3).
    [[nodiscard]] int run_host(const std::vector<std::string>& args, std::ostream& out, std::ostream& err);

    // `kaarne model-host status`: prints <KAARNE_HOME>/model-host-status.json.
    // Exit 0 when the file exists, 3 when there is none.
    [[nodiscard]] int run_status(const std::vector<std::string>& args, std::ostream& out, std::ostream& err);

    // `kaarne model-host stop`: this KAARNE_HOME's model host stops its
    // servers, then exits. Exit 0 stopped, 3 nothing to stop, 1 failed.
    [[nodiscard]] int run_stop(const std::vector<std::string>& args, std::ostream& out, std::ostream& err);

    // `kaarne model-host register --server <url> --token-env <NAME>`
    // (ModelHostClient.hpp): stores where this host's Kaarne server is and,
    // in the per-machine secret store, the runner token read once from NAME.
    // Exit 0 stored, 2 usage / variable unset, 1 could not store.
    [[nodiscard]] int run_register(const std::vector<std::string>& args, std::ostream& out, std::ostream& err);

    // `kaarne model-host key <name> [--rotate] [--config <path>]` (ServerKey.hpp): shows the host-made key of a generateKey
    // llama_server entry once. Exit 0 shown, 1 refused, 2 usage, 3 no such entry.
    [[nodiscard]] int run_key(const std::vector<std::string>& args, std::ostream& out, std::ostream& err);

    // main.cpp hands its process stop token (console ctrl events, POSIX
    // SIGTERM/SIGINT/SIGHUP) to `run` here once, before dispatching.
    void set_process_stop_token(std::stop_token token);

    // The flag the --detach parent gives its child (never typed by a person).
    inline constexpr const char* kDetachedChildFlag = "--detached-child";
} // namespace kaarne::ModelHost
