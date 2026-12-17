// SPDX-License-Identifier: AGPL-3.0-or-later
// --version and the bare-word commands. Each
// handler forwards to the entry point main.cpp used to call inline.

#include "kaarne/Cli/Handlers.hpp"

#include "kaarne/AdminCli.hpp"
#include "kaarne/Doctor.hpp"
#include "kaarne/ModelHost/Cli.hpp"
#include "kaarne/RemoteAccess/Detect.hpp"
#include "kaarne/SetupWizard.hpp"
#include "kaarne/Mcp/BuildInfo.hpp"

#include <iostream>

namespace kaarne::Cli
{
    namespace
    {
        class VersionHandler final : public CLIHandler
        {
        public:
            std::string_view name() const override { return "--version"; }
            int run(const std::vector<std::string>&) override
            {
                // version + git short sha (+dirty) + build time.
                std::cout << version_line() << std::endl;
                return 0;
            }
        };

        // The user-facing install-story
        // commands are bare words, read as "a thing you run".
        class SetupHandler final : public CLIHandler
        {
        public:
            std::string_view name() const override { return "setup"; }
            int run(const std::vector<std::string>& args) override { return run_setup(args); }
        };

        class ClaudeMdHandler final : public CLIHandler
        {
        public:
            std::string_view name() const override { return "claudemd"; }
            int run(const std::vector<std::string>& args) override { return run_claudemd(args); }
        };

        // The manual runner's ticket verb -- no DB, no daemon.
        class GateHandler final : public CLIHandler
        {
        public:
            std::string_view name() const override { return "gate"; }
            int run(const std::vector<std::string>& args) override { return run_gate(args); }
        };

        // `kaarne storage check [--json]`.
        class StorageHandler final : public CLIHandler
        {
        public:
            std::string_view name() const override { return "storage"; }
            int run(const std::vector<std::string>& args) override { return run_storage(args); }
        };

        // The read-only install report.
        class DoctorHandler final : public CLIHandler
        {
        public:
            std::string_view name() const override { return "doctor"; }
            int run(const std::vector<std::string>& args) override { return run_doctor(args); }
        };

        // The model host role -- no DB, no daemon.
        class ModelHostHandler final : public CLIHandler
        {
        public:
            std::string_view name() const override { return ModelHost::kCommandWord; }
            int run(const std::vector<std::string>& args) override { return ModelHost::run(args, std::cout, std::cerr); }
        };

        // `kaarne remote-access detect [--json]` -- read-only, no DB, no daemon.
        class RemoteAccessHandler final : public CLIHandler
        {
        public:
            std::string_view name() const override { return RemoteAccess::kCommandWord; }
            int run(const std::vector<std::string>& args) override { return RemoteAccess::run(args, std::cout, std::cerr); }
        };
    } // namespace

    void append_tool_handlers(HandlerList& handlers)
    {
        handlers.push_back(std::make_unique<VersionHandler>());
        handlers.push_back(std::make_unique<SetupHandler>());
        handlers.push_back(std::make_unique<ClaudeMdHandler>());
        handlers.push_back(std::make_unique<GateHandler>());
        handlers.push_back(std::make_unique<StorageHandler>());
        handlers.push_back(std::make_unique<DoctorHandler>());
        handlers.push_back(std::make_unique<ModelHostHandler>());
        handlers.push_back(std::make_unique<RemoteAccessHandler>());
    }
} // namespace kaarne::Cli
