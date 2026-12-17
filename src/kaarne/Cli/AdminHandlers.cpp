// SPDX-License-Identifier: AGPL-3.0-or-later
// The offline admin flags that work on the Kaarne
// database: principals, workspaces, repos, agent profiles, maintenance and
// the database reports. Each handler forwards to its AdminCli.hpp run_*.

#include "kaarne/Cli/Handlers.hpp"

#include "kaarne/AdminCli.hpp"
#include "kaarne/Cli/AdoptBuildFolders.hpp"

#include <iostream>

namespace kaarne::Cli
{
    namespace
    {
        class AddPrincipalHandler final : public CLIHandler
        {
        public:
            std::string_view name() const override { return "--add-principal"; }
            int run(const std::vector<std::string>& args) override { return run_add_principal(args); }
        };

        class RemovePrincipalHandler final : public CLIHandler
        {
        public:
            std::string_view name() const override { return "--remove-principal"; }
            int run(const std::vector<std::string>& args) override { return run_remove_principal(args); }
        };

        class ListPrincipalsHandler final : public CLIHandler
        {
        public:
            std::string_view name() const override { return "--list-principals"; }
            int run(const std::vector<std::string>& args) override { return run_list_principals(args); }
        };

        class AddWorkspaceHandler final : public CLIHandler
        {
        public:
            std::string_view name() const override { return "--add-workspace"; }
            int run(const std::vector<std::string>& args) override { return run_add_workspace(args); }
        };

        class SetMemberHandler final : public CLIHandler
        {
        public:
            std::string_view name() const override { return "--set-member"; }
            int run(const std::vector<std::string>& args) override { return run_set_member(args); }
        };

        class AddRepoHandler final : public CLIHandler
        {
        public:
            std::string_view name() const override { return "--add-repo"; }
            int run(const std::vector<std::string>& args) override { return run_add_repo(args); }
        };

        class AssignRepoHandler final : public CLIHandler
        {
        public:
            std::string_view name() const override { return "--assign-repo"; }
            int run(const std::vector<std::string>& args) override { return run_assign_repo(args); }
        };

        class RebindRepoRootHandler final : public CLIHandler
        {
        public:
            std::string_view name() const override { return "--rebind-repo-root"; }
            int run(const std::vector<std::string>& args) override { return run_rebind_repo_root(args); }
        };

        class MoveRootHandler final : public CLIHandler
        {
        public:
            std::string_view name() const override { return "move-root"; }
            int run(const std::vector<std::string>& args) override { return run_move_root(args); }
        };

        class RenamePathHandler final : public CLIHandler
        {
        public:
            std::string_view name() const override { return "rename-path"; }
            int run(const std::vector<std::string>& args) override { return run_rename_path(args); }
        };

        class RenameSymbolsHandler final : public CLIHandler
        {
        public:
            std::string_view name() const override { return "rename-symbols"; }
            int run(const std::vector<std::string>& args) override { return run_rename_symbols(args); }
        };

        class RenameWorkspaceHandler final : public CLIHandler
        {
        public:
            std::string_view name() const override { return "rename-workspace"; }
            int run(const std::vector<std::string>& args) override { return run_rename_workspace(args); }
        };

        class MergeWorkspaceHandler final : public CLIHandler
        {
        public:
            std::string_view name() const override { return "merge-workspace"; }
            int run(const std::vector<std::string>& args) override { return run_merge_workspace(args); }
        };

        class SetAutoRepairHandler final : public CLIHandler
        {
        public:
            std::string_view name() const override { return "--set-auto-repair"; }
            int run(const std::vector<std::string>& args) override { return run_set_auto_repair(args); }
        };

        class AddAgentProfileHandler final : public CLIHandler
        {
        public:
            std::string_view name() const override { return "--add-agent-profile"; }
            int run(const std::vector<std::string>& args) override { return run_add_agent_profile(args); }
        };

        class EditAgentProfileHandler final : public CLIHandler
        {
        public:
            std::string_view name() const override { return "--edit-agent-profile"; }
            int run(const std::vector<std::string>& args) override { return run_edit_agent_profile(args); }
        };

        class ImportProfilesHandler final : public CLIHandler
        {
        public:
            std::string_view name() const override { return "--import-profiles"; }
            int run(const std::vector<std::string>& args) override { return run_import_profiles(args); }
        };

        class ImportBriefsHandler final : public CLIHandler
        {
        public:
            std::string_view name() const override { return "--import-briefs"; }
            int run(const std::vector<std::string>& args) override { return run_import_briefs(args); }
        };

        // Offline macro lint -- no database.
        class LintMacrosHandler final : public CLIHandler
        {
        public:
            std::string_view name() const override { return "--lint-macros"; }
            int run(const std::vector<std::string>& args) override { return run_lint_macros(args); }
        };

        class ExportProfilesHandler final : public CLIHandler
        {
        public:
            std::string_view name() const override { return "--export-profiles"; }
            int run(const std::vector<std::string>& args) override { return run_export_profiles(args); }
        };

        class CheckProfileParityHandler final : public CLIHandler
        {
        public:
            std::string_view name() const override { return "--check-profile-parity"; }
            int run(const std::vector<std::string>& args) override { return run_check_profile_parity(args); }
        };

        class BackupHandler final : public CLIHandler
        {
        public:
            std::string_view name() const override { return "--backup"; }
            int run(const std::vector<std::string>& args) override { return run_backup(args); }
        };

        class ResetCodeIndexHandler final : public CLIHandler
        {
        public:
            std::string_view name() const override { return "--reset-code-index"; }
            int run(const std::vector<std::string>& args) override { return run_reset_code_index(args); }
        };

        class ReapWorktreesHandler final : public CLIHandler
        {
        public:
            std::string_view name() const override { return "--reap-worktrees"; }
            int run(const std::vector<std::string>& args) override { return run_reap_worktrees(args); }
        };

        class ReapQuickChatHandler final : public CLIHandler
        {
        public:
            std::string_view name() const override { return "--reap-quick-chat"; }
            int run(const std::vector<std::string>& args) override { return run_reap_quick_chat(args); }
        };

        class AdoptBuildFoldersHandler final : public CLIHandler
        {
        public:
            std::string_view name() const override { return "--adopt-build-folders"; }
            int run(const std::vector<std::string>& args) override { return run_adopt_build_folders(args, std::cout, std::cerr); }
        };

        class MemoryHandler final : public CLIHandler
        {
        public:
            std::string_view name() const override { return "memory"; }
            int run(const std::vector<std::string>& args) override { return run_memory(args); }
        };

        class ListBuildCandidatesHandler final : public CLIHandler
        {
        public:
            std::string_view name() const override { return "--list-build-candidates"; }
            int run(const std::vector<std::string>& args) override { return run_list_build_candidates(args); }
        };

        class ToolCallStatsHandler final : public CLIHandler
        {
        public:
            std::string_view name() const override { return "--tool-call-stats"; }
            int run(const std::vector<std::string>& args) override { return run_tool_call_stats(args); }
        };
    } // namespace

    void append_admin_handlers(HandlerList& handlers)
    {
        handlers.push_back(std::make_unique<AddPrincipalHandler>());
        handlers.push_back(std::make_unique<RemovePrincipalHandler>());
        handlers.push_back(std::make_unique<ListPrincipalsHandler>());
        handlers.push_back(std::make_unique<AddWorkspaceHandler>());
        handlers.push_back(std::make_unique<SetMemberHandler>());
        handlers.push_back(std::make_unique<AddRepoHandler>());
        handlers.push_back(std::make_unique<AssignRepoHandler>());
        handlers.push_back(std::make_unique<RebindRepoRootHandler>());
        handlers.push_back(std::make_unique<MoveRootHandler>());
        handlers.push_back(std::make_unique<RenamePathHandler>());
        handlers.push_back(std::make_unique<RenameSymbolsHandler>());
        handlers.push_back(std::make_unique<RenameWorkspaceHandler>());
        handlers.push_back(std::make_unique<MergeWorkspaceHandler>());
        handlers.push_back(std::make_unique<SetAutoRepairHandler>());
        handlers.push_back(std::make_unique<AddAgentProfileHandler>());
        handlers.push_back(std::make_unique<EditAgentProfileHandler>());
        handlers.push_back(std::make_unique<ImportProfilesHandler>());
        handlers.push_back(std::make_unique<ExportProfilesHandler>());
        handlers.push_back(std::make_unique<CheckProfileParityHandler>());
        handlers.push_back(std::make_unique<ImportBriefsHandler>());
        handlers.push_back(std::make_unique<LintMacrosHandler>());
        handlers.push_back(std::make_unique<BackupHandler>());
        handlers.push_back(std::make_unique<ResetCodeIndexHandler>());
        handlers.push_back(std::make_unique<ReapWorktreesHandler>());
        handlers.push_back(std::make_unique<ReapQuickChatHandler>());
        handlers.push_back(std::make_unique<AdoptBuildFoldersHandler>());
        handlers.push_back(std::make_unique<MemoryHandler>());
        handlers.push_back(std::make_unique<ListBuildCandidatesHandler>());
        handlers.push_back(std::make_unique<ToolCallStatsHandler>());
    }
} // namespace kaarne::Cli
