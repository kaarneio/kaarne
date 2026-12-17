// SPDX-License-Identifier: AGPL-3.0-or-later
// daemon control
// (restart). DaemonControl's entry points take the whole
// command including its own flag, so each handler puts its flag back in
// front of its segment. --detached-child (what --detach relaunches) runs the
// http daemon, whose lifecycle main.cpp owns; it is reached through
// DaemonHooks.

#include "kaarne/Cli/Handlers.hpp"

#include "kaarne/DaemonControl.hpp"

#include <iostream>
#include <utility>

namespace kaarne::Cli
{
    namespace
    {
        [[nodiscard]] std::vector<std::string> with_flag(std::string_view flag, const std::vector<std::string>& args)
        {
            std::vector<std::string> full;
            full.reserve(args.size() + 1);
            full.emplace_back(flag);
            full.insert(full.end(), args.begin(), args.end());
            return full;
        }

        class StopHandler final : public CLIHandler
        {
        public:
            std::string_view name() const override { return DaemonControl::kStopFlag; }
            int run(const std::vector<std::string>& args) override { return DaemonControl::run_stop(with_flag(name(), args)); }
        };

        class RestartHandler final : public CLIHandler
        {
        public:
            std::string_view name() const override { return DaemonControl::kRestartFlag; }
            int run(const std::vector<std::string>& args) override { return DaemonControl::run_restart(with_flag(name(), args)); }
        };

        class DetachHandler final : public CLIHandler
        {
        public:
            std::string_view name() const override { return DaemonControl::kDetachFlag; }
            int run(const std::vector<std::string>& args) override { return DaemonControl::run_detach(with_flag(name(), args)); }
        };

        // The ordinary http daemon, with its port from --port (else
        // KAARNE_HTTP_PORT) and daemon-process.json saying detached=true.
        // stdout/stderr are already the log file.
        class DetachedChildHandler final : public CLIHandler
        {
        public:
            explicit DetachedChildHandler(DaemonHooks hooks) : hooks_(std::move(hooks)) {}

            std::string_view name() const override { return DaemonControl::kDetachedChildFlag; }

            int run(const std::vector<std::string>& args) override
            {
                std::string error;
                const auto port_option = DaemonControl::parse_port_option(args, error);
                const auto port = port_option ? port_option : DaemonControl::port_from_env();
                if (!error.empty() || !port)
                {
                    const std::string detail = !error.empty() ? error : "no port (KAARNE_HTTP_PORT unset or invalid, no --port)";
                    std::cerr << "Kaarne --detached-child: " << detail << std::endl;
                    if (hooks_.write_server_log_line)
                    {
                        hooks_.write_server_log_line("stopped transport=http reason=startup_error stage=detached_child_args " + detail);
                    }
                    return 2;
                }
                if (!hooks_.run_detached_http_daemon)
                {
                    std::cerr << "Kaarne --detached-child: internal error: no daemon entry point" << std::endl;
                    return 1;
                }
                return hooks_.run_detached_http_daemon(*port);
            }

        private:
            DaemonHooks hooks_;
        };
        // `--witness-daemon <pid> <creationTime>`,
        // what --detach starts beside the daemon. Its arguments are the segment after
        // the flag.
        class WitnessHandler final : public CLIHandler
        {
        public:
            std::string_view name() const override { return DaemonControl::kWitnessFlag; }
            int run(const std::vector<std::string>& args) override { return DaemonControl::run_witness_command(args); }
        };
        // `--detach-relay <envFile> <resultFile> <stdoutLog> <mode> <childArgs...>`,
        // what --detach asks WMI to start when the launcher's job forbids breakaway (DaemonControl.hpp).
        class DetachRelayHandler final : public CLIHandler
        {
        public:
            std::string_view name() const override { return DaemonControl::kDetachRelayFlag; }
            int run(const std::vector<std::string>& args) override { return DaemonControl::run_detach_relay_command(args); }
        };
    } // namespace

    void append_daemon_handlers(HandlerList& handlers, const DaemonHooks& hooks)
    {
        handlers.push_back(std::make_unique<StopHandler>());
        handlers.push_back(std::make_unique<RestartHandler>());
        handlers.push_back(std::make_unique<DetachHandler>());
        handlers.push_back(std::make_unique<DetachedChildHandler>(hooks));
        handlers.push_back(std::make_unique<WitnessHandler>());
        handlers.push_back(std::make_unique<DetachRelayHandler>());
    }

    std::vector<std::unique_ptr<CLIHandler>> make_default_handlers(const DaemonHooks& hooks)
    {
        HandlerList handlers;
        append_tool_handlers(handlers);
        append_admin_handlers(handlers);
        append_config_handlers(handlers);
        append_desktop_handlers(handlers);
        append_daemon_handlers(handlers, hooks);
        return handlers;
    }
} // namespace kaarne::Cli
