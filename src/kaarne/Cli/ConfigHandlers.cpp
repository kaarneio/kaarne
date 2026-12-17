// SPDX-License-Identifier: AGPL-3.0-or-later
// The offline admin flags that persist config.json
// settings (no Kaarne database opened by the command itself), --show-roots
// and the build launcher writers. Each handler forwards to its AdminCli.hpp
// run_*.

#include "kaarne/Cli/Handlers.hpp"

#include "kaarne/AdminCli.hpp"

namespace kaarne::Cli
{
    namespace
    {
        class SetRootHandler final : public CLIHandler
        {
        public:
            std::string_view name() const override { return "--set-root"; }
            int run(const std::vector<std::string>& args) override { return run_set_root(args); }
        };

        class ShowRootsHandler final : public CLIHandler
        {
        public:
            std::string_view name() const override { return "--show-roots"; }
            int run(const std::vector<std::string>& args) override { return run_show_roots(args); }
        };

        class SetStorageHandler final : public CLIHandler
        {
        public:
            std::string_view name() const override { return "--set-storage"; }
            int run(const std::vector<std::string>& args) override { return run_set_storage(args); }
        };

        class SetCacheBackendHandler final : public CLIHandler
        {
        public:
            std::string_view name() const override { return "--set-cache-backend"; }
            int run(const std::vector<std::string>& args) override { return run_set_cache_backend(args); }
        };

        class SetBuildBudgetHandler final : public CLIHandler
        {
        public:
            std::string_view name() const override { return "--set-build-budget"; }
            int run(const std::vector<std::string>& args) override { return run_set_build_budget(args); }
        };

        class SetBuildReapHandler final : public CLIHandler
        {
        public:
            std::string_view name() const override { return "--set-build-reap"; }
            int run(const std::vector<std::string>& args) override { return run_set_build_reap(args); }
        };

        class SetBuildReapHoursHandler final : public CLIHandler
        {
        public:
            std::string_view name() const override { return "--set-build-reap-hours"; }
            int run(const std::vector<std::string>& args) override { return run_set_build_reap_hours(args); }
        };

        class SetMaxWorktreesHandler final : public CLIHandler
        {
        public:
            std::string_view name() const override { return "--set-max-worktrees"; }
            int run(const std::vector<std::string>& args) override { return run_set_max_worktrees(args); }
        };

        class SetCensusIntervalHandler final : public CLIHandler
        {
        public:
            std::string_view name() const override { return "--set-census-interval"; }
            int run(const std::vector<std::string>& args) override { return run_set_census_interval(args); }
        };

        class SetSessionReapHandler final : public CLIHandler
        {
        public:
            std::string_view name() const override { return "--set-session-reap"; }
            int run(const std::vector<std::string>& args) override { return run_set_session_reap(args); }
        };

        class SetSessionReapHoursHandler final : public CLIHandler
        {
        public:
            std::string_view name() const override { return "--set-session-reap-hours"; }
            int run(const std::vector<std::string>& args) override { return run_set_session_reap_hours(args); }
        };

        class SetReapIntervalHandler final : public CLIHandler
        {
        public:
            std::string_view name() const override { return "--set-reap-interval"; }
            int run(const std::vector<std::string>& args) override { return run_set_reap_interval(args); }
        };

        class SetIndexMaxDepthHandler final : public CLIHandler
        {
        public:
            std::string_view name() const override { return "--set-index-max-depth"; }
            int run(const std::vector<std::string>& args) override { return run_set_index_max_depth(args); }
        };

        class SetIndexWalkBudgetHandler final : public CLIHandler
        {
        public:
            std::string_view name() const override { return "--set-index-walk-budget"; }
            int run(const std::vector<std::string>& args) override { return run_set_index_walk_budget(args); }
        };

        class SetTestConcurrencyHandler final : public CLIHandler
        {
        public:
            std::string_view name() const override { return "--set-test-concurrency"; }
            int run(const std::vector<std::string>& args) override { return run_set_test_concurrency(args); }
        };

        class SetBuildConcurrencyHandler final : public CLIHandler
        {
        public:
            std::string_view name() const override { return "--set-build-concurrency"; }
            int run(const std::vector<std::string>& args) override { return run_set_build_concurrency(args); }
        };

        class WriteBuildPresetsHandler final : public CLIHandler
        {
        public:
            std::string_view name() const override { return "--write-build-presets"; }
            int run(const std::vector<std::string>& args) override { return run_write_build_presets(args); }
        };

        class WriteBuildLaunchersHandler final : public CLIHandler
        {
        public:
            std::string_view name() const override { return "--write-build-launchers"; }
            int run(const std::vector<std::string>& args) override { return run_write_build_launchers(args); }
        };
    } // namespace

    void append_config_handlers(HandlerList& handlers)
    {
        handlers.push_back(std::make_unique<SetRootHandler>());
        handlers.push_back(std::make_unique<ShowRootsHandler>());
        handlers.push_back(std::make_unique<SetStorageHandler>());
        handlers.push_back(std::make_unique<SetCacheBackendHandler>());
        handlers.push_back(std::make_unique<SetBuildBudgetHandler>());
        handlers.push_back(std::make_unique<SetBuildReapHandler>());
        handlers.push_back(std::make_unique<SetBuildReapHoursHandler>());
        handlers.push_back(std::make_unique<SetMaxWorktreesHandler>());
        handlers.push_back(std::make_unique<SetCensusIntervalHandler>());
        handlers.push_back(std::make_unique<SetSessionReapHandler>());
        handlers.push_back(std::make_unique<SetSessionReapHoursHandler>());
        handlers.push_back(std::make_unique<SetReapIntervalHandler>());
        handlers.push_back(std::make_unique<SetIndexMaxDepthHandler>());
        handlers.push_back(std::make_unique<SetIndexWalkBudgetHandler>());
        handlers.push_back(std::make_unique<SetTestConcurrencyHandler>());
        handlers.push_back(std::make_unique<SetBuildConcurrencyHandler>());
        handlers.push_back(std::make_unique<WriteBuildPresetsHandler>());
        handlers.push_back(std::make_unique<WriteBuildLaunchersHandler>());
    }
} // namespace kaarne::Cli
