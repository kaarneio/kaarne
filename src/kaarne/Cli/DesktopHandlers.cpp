// SPDX-License-Identifier: AGPL-3.0-or-later
// `kaarne desktop`: the daemon, the model host and the
// shell together. The handler forwards to Desktop::run_desktop (Desktop/Launcher.hpp); `desktop` owns the rest of
// its line (CommandTable.hpp), so its `--stop` never reaches the http daemon's own --stop.

#include "kaarne/Cli/Handlers.hpp"

#include "kaarne/Desktop/Launcher.hpp"

#include <iostream>

namespace kaarne::Cli
{
    namespace
    {
        class DesktopHandler final : public CLIHandler
        {
        public:
            std::string_view name() const override { return "desktop"; }
            int run(const std::vector<std::string>& args) override { return Desktop::run_desktop(args, std::cout, std::cerr); }
        };
    } // namespace

    void append_desktop_handlers(HandlerList& handlers)
    {
        handlers.push_back(std::make_unique<DesktopHandler>());
    }
} // namespace kaarne::Cli
