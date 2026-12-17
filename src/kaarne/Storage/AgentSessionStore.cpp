// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/AgentSessionStore.hpp"

#include "kaarne/Brand.hpp" // is_mcp_tool_in_history: a stored row is read under the active key only
#include "kaarne/LogPath.hpp"
#include "kaarne/Orchestrator/ProcessSupervisor.hpp"
#include "kaarne/Storage/MessageThreadStore.hpp" // auto_close_threads_for_ended_session
#include "kaarne/Storage/MetaStore.hpp" // The per-lineage wake tally (kaarne_meta, no schema step)
#include "kaarne/Storage/OrgChartStore.hpp" // A deleted session's last usage reaches the budget ledger
#include "kaarne/Storage/RolePolicyStore.hpp" // v98 birth binding
#include "kaarne/Storage/Statement.hpp"
#include "kaarne/Storage/ToolCallStore.hpp" // tool_call_close_open_for_session at session end
#include "kaarne/Storage/TranscriptStore.hpp" // latest_transcript_event_id, the wake tally cursor
#include "kaarne/Storage/UsageIngest.hpp" // flush_session_usage at session end
#include "kaarne/Storage/WakeEventStore.hpp" // A child ending wakes its lead
#include "kaarne/Storage/WorkStore.hpp"
#include "kaarne/Utf8Path.hpp"

// stop_by_pid's own OS-level guard
// (OpenProcess/QueryFullProcessImageNameW/TerminateProcess) needs the real
// Win32 API, same #ifdef _WIN32 + WIN32_LEAN_AND_MEAN/NOMINMAX shape
// Orchestrator/ProcessSupervisor.cpp already established for exactly this
// reason. Calling OS process APIs directly here is a plain OS
// dependency, not a new dependency on the Orchestrator:: MODULE (see
// stop_by_pid's own header comment on why the guard itself couldn't live
// there instead).
//
// The #include above (kaarne/Orchestrator/ProcessSupervisor.hpp) IS a real,
// deliberate exception to that same standing "Storage:: has no Orchestrator
// dependency" boundary — narrowly scoped to the one free function
// kill_descendant_tree (that header's own comment), never AgentProcess
// itself. Safe in the direction that matters: Orchestrator has no Storage
// dependency of its own (this comment's own point above, and CMakeLists.txt's
// kaarne_core target comment), so this is a one-way edge, not a cycle. No
// CMakeLists.txt change was needed to compile or link this — every
// executable target that enables Storage:: already links kaarne_orchestrator
// too (it's unconditional there, per that same kaarne_core comment), and
// kill_descendant_tree's own declaring header needs no Windows.h of its own
// to be included here (Storage:: already brought that in, just above, for
// this file's own pid-reuse guard). Reusing the shared helper instead of a
// second hand-rolled TH32CS_SNAPPROCESS walk here is deliberate
// — see stop_by_pid's own call site below.
//
// The OS calls themselves (OpenProcess/QueryFullProcessImageNameW/TerminateProcess and the
// Toolhelp "is this pid listed at all" walk) moved to Platform::ProcessTable (ProcessHandle, process_listed) --
// same calls, same order, same log and error text on Windows; a pidfd + /proc start token on POSIX. This file no
// longer includes Windows.h.
#include "kaarne/Platform/PlatformName.hpp"
#include "kaarne/Platform/ProcessTable.hpp"
#include "kaarne/Platform/Time.hpp" // utc_tm: a launch grant's expiry in a refusal
#include "kaarne/Storage/SessionProcessStore.hpp" // the recorded start token stop_by_pid proves on POSIX


#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <cwchar>
#include <iostream>
#include <map>
#include <mutex>
#include <optional>
#include <utility>

#include <nlohmann/json.hpp>

namespace kaarne::Storage
{
    namespace
    {
        [[nodiscard]] std::expected<void, Error> bind_text_or_null(Statement& stmt, int index, std::string_view value)
        {
            if (value.empty())
            {
                return stmt.bind_null(index);
            }
            return stmt.bind(index, value);
        }

        [[nodiscard]] std::expected<void, Error> bind_int_or_null(Statement& stmt, int index, const std::optional<std::int64_t>& value)
        {
            if (!value)
            {
                return stmt.bind_null(index);
            }
            return stmt.bind(index, *value);
        }

        // stop_by_pid's own distinct trail. Same
        // fopen/fprintf/fclose shape as Database.cpp's write_database_close_log,
        // PeriodicBackup.cpp's write_backup_log, and WriteQueue.cpp's
        // write_queue_log — deliberately duplicated, not shared, per those
        // files' own established "Storage:: must not depend on
        // Mcp::write_lifecycle_log" precedent.
        void write_stop_by_pid_log(std::string_view line)
        {
            // Routed through the shared root
            // resolver (kaarne/LogPath.hpp) instead of a bare cwd-relative
            // fopen(".kaarne/server.log").
            kaarne::append_server_log_line(line);
        }

        // stop_by_pid's before-terminate test seam (header comment).
        std::mutex& stop_by_pid_before_terminate_hook_mutex()
        {
            static std::mutex mutex;
            return mutex;
        }

        StopByPidBeforeTerminateHook& stop_by_pid_before_terminate_hook()
        {
            static StopByPidBeforeTerminateHook hook;
            return hook;
        }

        void run_stop_by_pid_before_terminate_hook(std::int64_t pid)
        {
            StopByPidBeforeTerminateHook hook;
            {
                const std::lock_guard lock(stop_by_pid_before_terminate_hook_mutex());
                hook = stop_by_pid_before_terminate_hook();
            }
            if (hook)
            {
                hook(pid);
            }
        }


        [[nodiscard]] AgentSessionRow row_from_statement(Statement& stmt)
        {
            AgentSessionRow row;
            row.session_id = stmt.column_text(0);
            row.workspace_id = stmt.column_int64(1);
            if (!stmt.column_is_null(2))
            {
                row.repo_id = stmt.column_int64(2);
            }
            if (!stmt.column_is_null(3))
            {
                row.external_session_id = stmt.column_text(3);
            }
            if (!stmt.column_is_null(4))
            {
                row.harness = stmt.column_text(4);
            }
            if (!stmt.column_is_null(5))
            {
                row.runner = stmt.column_text(5);
            }
            row.status = stmt.column_text(6);
            if (!stmt.column_is_null(7))
            {
                row.title = stmt.column_text(7);
            }
            if (!stmt.column_is_null(8))
            {
                row.author_id = stmt.column_int64(8);
            }
            row.created_at = stmt.column_text(9);
            row.updated_at = stmt.column_text(10);
            if (!stmt.column_is_null(11))
            {
                row.closed_at = stmt.column_text(11);
            }
            if (!stmt.column_is_null(12))
            {
                row.exit_code = static_cast<int>(stmt.column_int64(12));
            }
            if (!stmt.column_is_null(13))
            {
                row.model = stmt.column_text(13);
            }
            if (!stmt.column_is_null(14))
            {
                row.permission_mode = stmt.column_text(14);
            }
            if (!stmt.column_is_null(15))
            {
                row.effort = stmt.column_text(15);
            }
            if (!stmt.column_is_null(16))
            {
                row.working_dir = stmt.column_text(16);
            }
            if (!stmt.column_is_null(17))
            {
                row.endpoint_id = stmt.column_text(17);
            }
            if (!stmt.column_is_null(18))
            {
                row.credential_id = stmt.column_text(18);
            }
            row.is_quick = stmt.column_int64(19) != 0;
            if (!stmt.column_is_null(20))
            {
                row.role = stmt.column_text(20);
            }
            row.turn_count = stmt.column_int64(21);
            row.tool_call_count = stmt.column_int64(22);
            row.files_touched = stmt.column_int64(23);
            row.counters_synced_event_id = stmt.column_int64(24);
            if (!stmt.column_is_null(25))
            {
                row.os_pid = stmt.column_int64(25);
            }
            if (!stmt.column_is_null(26))
            {
                row.reported_at = stmt.column_text(26);
            }
            if (!stmt.column_is_null(27))
            {
                row.report_outcome = stmt.column_text(27);
            }
            // Appended as the LAST select
            // column rather than interleaved with the pre-existing 0-27
            // indices above, so every prior column index in this function
            // (and every other reader of kAgentSessionSelect) stays
            // untouched by this addition.
            row.enable_permission_prompts = stmt.column_int64(28) != 0;
            // Same
            // "appended last, no prior index disturbed" convention as
            // v63's own column just above. NOT NULL DEFAULT 0, so no
            // column_is_null guard needed.
            row.report_seq = stmt.column_int64(29);
            // Same "appended last" rule; all
            // NOT NULL DEFAULT 0.
            row.usage.turns = stmt.column_int64(30);
            row.usage.input_tokens = stmt.column_int64(31);
            row.usage.cache_creation_tokens = stmt.column_int64(32);
            row.usage.cache_read_tokens = stmt.column_int64(33);
            row.usage.output_tokens = stmt.column_int64(34);
            row.usage.context_tokens = stmt.column_int64(35);
            // Appended last; all nullable.
            if (!stmt.column_is_null(36))
            {
                row.lineage_id = stmt.column_text(36);
            }
            if (!stmt.column_is_null(37))
            {
                row.rotation_iteration = stmt.column_int64(37);
            }
            if (!stmt.column_is_null(38))
            {
                row.rotated_from_session_id = stmt.column_text(38);
            }
            if (!stmt.column_is_null(39))
            {
                row.rotated_at_tokens = stmt.column_int64(39);
            }
            // Appended last; both NOT NULL DEFAULT.
            row.instruction_mode = stmt.column_text(40);
            row.launch_context = stmt.column_text(41);
            // Appended last; all three nullable.
            if (!stmt.column_is_null(42))
            {
                row.codex_approval_policy = stmt.column_text(42);
            }
            if (!stmt.column_is_null(43))
            {
                row.codex_sandbox = stmt.column_text(43);
            }
            if (!stmt.column_is_null(44))
            {
                row.codex_cli_version = stmt.column_text(44);
            }
            // Appended last; all nullable.
            if (!stmt.column_is_null(45))
            {
                row.policy_id = stmt.column_text(45);
            }
            row.policy_revision = stmt.column_is_null(46) ? 0 : stmt.column_int64(46);
            if (!stmt.column_is_null(47))
            {
                row.variant_id = stmt.column_text(47);
            }
            row.variant_revision = stmt.column_is_null(48) ? 0 : stmt.column_int64(48);
            if (!stmt.column_is_null(49))
            {
                row.selected_by = stmt.column_text(49);
            }
            // Appended last; nullable.
            if (!stmt.column_is_null(50))
            {
                row.scope_repo_id = stmt.column_int64(50);
            }
            // Appended last.
            if (!stmt.column_is_null(51))
            {
                row.rotation_state = stmt.column_text(51);
            }
            row.rotation_attempts = stmt.column_int64(52);
            if (!stmt.column_is_null(53))
            {
                row.rotation_last_error = stmt.column_text(53);
            }
            if (!stmt.column_is_null(54))
            {
                row.rotation_last_attempt_at = stmt.column_text(54);
            }
            if (!stmt.column_is_null(55))
            {
                row.rotation_next_attempt_at = stmt.column_text(55);
            }
            row.rotation_report_seq = stmt.column_int64(56);
            // Appended last; nullable.
            if (!stmt.column_is_null(57))
            {
                row.prompt_resolution = stmt.column_text(57);
            }
            // Appended last; nullable.
            if (!stmt.column_is_null(58))
            {
                row.metered_grant = stmt.column_text(58);
            }
            // Appended last; nullable.
            if (!stmt.column_is_null(59))
            {
                row.slept_at = stmt.column_text(59);
            }
            if (!stmt.column_is_null(60))
            {
                row.sleep_requested_at = stmt.column_text(60);
            }
            // Appended last; nullable.
            if (!stmt.column_is_null(61))
            {
                row.org_chart_id = stmt.column_int64(61);
            }
            if (!stmt.column_is_null(62))
            {
                row.org_chart_revision = stmt.column_int64(62);
            }
            if (!stmt.column_is_null(63))
            {
                row.org_node = stmt.column_text(63);
            }
            if (!stmt.column_is_null(64))
            {
                row.org_chart_warnings = stmt.column_text(64);
            }
            // Appended last; nullable.
            if (!stmt.column_is_null(65))
            {
                row.org_bound_by = stmt.column_text(65);
            }
            if (!stmt.column_is_null(66))
            {
                row.org_bound_at = stmt.column_text(66);
            }
            // Appended last; the row read carries them (no extra query).
            const auto opt_column = [&stmt](int index) -> std::optional<std::string> {
                return stmt.column_is_null(index) ? std::nullopt : std::optional<std::string>(stmt.column_text(index));
            };
            row.api_resume_state = opt_column(67);
            row.api_resume_attempts = stmt.column_int64(68);
            row.api_resume_class = opt_column(69);
            row.api_resume_first_error_at = opt_column(70);
            row.api_resume_next_at = opt_column(71);
            row.api_resume_last_error = opt_column(72);
            row.api_resume_day_count = stmt.column_int64(73);
            row.api_resume_day = opt_column(74);
            return row;
        }

        constexpr std::string_view kAgentSessionSelect =
            "SELECT session_id, workspace_id, repo_id, external_session_id, harness, runner, status, title, "
            "author_id, created_at, updated_at, closed_at, exit_code, model, permission_mode, effort, working_dir, "
            "endpoint_id, credential_id, is_quick, role, turn_count, tool_call_count, files_touched, "
            "counters_synced_event_id, os_pid, reported_at, report_outcome, enable_permission_prompts, report_seq, "
            "usage_turns, usage_input_tokens, usage_cache_creation_tokens, usage_cache_read_tokens, usage_output_tokens, "
            "usage_context_tokens, lineage_id, rotation_iteration, rotated_from_session_id, rotated_at_tokens, "
            "instruction_mode, launch_context, codex_approval_policy, codex_sandbox, codex_cli_version, "
            "policy_id, policy_revision, variant_id, variant_revision, selected_by, scope_repo_id, "
            "rotation_state, rotation_attempts, rotation_last_error, rotation_last_attempt_at, rotation_next_attempt_at, "
            "rotation_report_seq, prompt_resolution, metered_grant, slept_at, sleep_requested_at, "
            "org_chart_id, org_chart_revision, org_node, org_chart_warnings, org_bound_by, org_bound_at, "
            "api_resume_state, api_resume_attempts, api_resume_class, api_resume_first_error_at, api_resume_next_at, "
            "api_resume_last_error, api_resume_day_count, api_resume_day "
            "FROM agent_session ";

        // Shared by list_agent_sessions and list_agent_sessions_for_workspaces —
        // the AgentSessionFilter fragment is
        // identical either way, only the workspace scoping differs; kept in
        // one place so the two query paths can't silently drift on what
        // `status`/`ad_hoc_only`/`include_quick` mean.
        void append_agent_session_filters(std::string& sql, const AgentSessionFilter& filter)
        {
            if (filter.status)
            {
                sql += " AND status = ?";
            }
            if (filter.ad_hoc_only)
            {
                sql +=
                    " AND NOT EXISTS (SELECT 1 FROM work_link wl WHERE wl.target_kind = 'session' AND wl.target_id = "
                    "agent_session.session_id)";
            }
            if (!filter.include_quick)
            {
                sql += " AND is_quick = 0";
            }
            if (filter.heads_only)
            {
                sql +=
                    " AND NOT EXISTS (SELECT 1 FROM agent_session succ WHERE succ.rotated_from_session_id = "
                    "agent_session.session_id)";
            }
        }

        [[nodiscard]] std::expected<void, Error> bind_agent_session_filters(Statement& stmt, int& index, const AgentSessionFilter& filter)
        {
            if (filter.status)
            {
                if (auto r = stmt.bind(index++, *filter.status); !r)
                {
                    return std::unexpected(r.error());
                }
            }
            return {};
        }

        // LIMIT/OFFSET, appended AFTER `ORDER BY` at each call site
        // (not folded into append_agent_session_filters above, which only
        // ever emits WHERE fragments) since SQL clause order matters here.
        // `offset` is only ever appended alongside a real `limit` —
        // "OFFSET with no LIMIT" is legal SQLite but a meaningless request
        // this function's own caller (AgentSessionFilter) never produces.
        void append_agent_session_limit(std::string& sql, const AgentSessionFilter& filter)
        {
            if (filter.limit)
            {
                sql += " LIMIT ?";
                if (filter.offset)
                {
                    sql += " OFFSET ?";
                }
            }
        }

        [[nodiscard]] std::expected<void, Error> bind_agent_session_limit(Statement& stmt, int& index, const AgentSessionFilter& filter)
        {
            if (filter.limit)
            {
                if (auto r = stmt.bind(index++, *filter.limit); !r)
                {
                    return std::unexpected(r.error());
                }
                if (filter.offset)
                {
                    if (auto r = stmt.bind(index++, *filter.offset); !r)
                    {
                        return std::unexpected(r.error());
                    }
                }
            }
            return {};
        }
    } // namespace

    std::expected<void, Error> create_agent_session(
        Database& db,
        std::string_view session_id,
        std::string_view title,
        std::string_view harness,
        std::string_view runner,
        std::string_view external_session_id,
        const AgentSessionOrigin& origin,
        const AgentSessionProvenance& provenance,
        const AgentSessionSpawnSettings& settings,
        bool is_quick)
    {
        if (session_id.empty())
        {
            return std::unexpected(Error{.code = 0, .message = "agent_session: session_id must not be empty"});
        }
        if (origin.owner_kind.empty() != origin.owner_id.empty())
        {
            return std::unexpected(Error{
                .code = 0,
                .message = "agent_session origin: owner_kind and owner_id must be given together, or both left empty (ad-hoc)"});
        }
        if (settings.instruction_mode != "replace" && settings.instruction_mode != "append")
        {
            return std::unexpected(Error{.code = 0, .message = "agent_session: instruction_mode must be replace or append"});
        }

        auto transaction = Transaction::begin(db);
        if (!transaction)
        {
            return std::unexpected(transaction.error());
        }

        // A recorded scope repo must be a repo of the
        // session's own workspace -- a scope naming another workspace's repo
        // would contradict the workspace it rides beside. Checked inside the
        // insert's transaction.
        if (provenance.scope_repo_id)
        {
            auto check = Statement::create(db, "SELECT 1 FROM repo WHERE repo_id = ?1 AND workspace_id = ?2");
            if (!check)
            {
                return std::unexpected(check.error());
            }
            if (auto r = check->bind(1, *provenance.scope_repo_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = check->bind(2, provenance.workspace_id); !r)
            {
                return std::unexpected(r.error());
            }
            auto found = check->step();
            if (!found)
            {
                return std::unexpected(found.error());
            }
            if (!*found)
            {
                return std::unexpected(Error{
                    .code = 0,
                    .message = "agent_session: scope repo " + std::to_string(*provenance.scope_repo_id) +
                        " is not a repo of the session's workspace"});
            }
        }

        auto insert = Statement::create(
            db,
            "INSERT INTO agent_session (session_id, workspace_id, repo_id, external_session_id, harness, runner, "
            "status, title, author_id, created_at, updated_at, closed_at, exit_code, model, permission_mode, effort, working_dir, "
            "endpoint_id, credential_id, is_quick, role, enable_permission_prompts, instruction_mode, launch_context, "
            "codex_approval_policy, codex_sandbox, policy_id, policy_revision, variant_id, variant_revision, selected_by, scope_repo_id, "
            "prompt_resolution, metered_grant, org_chart_id, org_chart_revision, org_node, org_chart_warnings, org_bound_by, org_bound_at) "
            "VALUES (?, ?, ?, ?, ?, ?, 'running', ?, ?, {NOW}, {NOW}, NULL, NULL, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, "
            "?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)");
        if (!insert)
        {
            return std::unexpected(insert.error());
        }
        if (auto r = insert->bind(1, session_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(2, provenance.workspace_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_int_or_null(*insert, 3, provenance.repo_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_text_or_null(*insert, 4, external_session_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_text_or_null(*insert, 5, harness); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_text_or_null(*insert, 6, runner); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_text_or_null(*insert, 7, title); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_int_or_null(*insert, 8, provenance.author_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_text_or_null(*insert, 9, settings.model); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_text_or_null(*insert, 10, settings.permission_mode); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_text_or_null(*insert, 11, settings.effort); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_text_or_null(*insert, 12, provenance.working_dir); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_text_or_null(*insert, 13, provenance.endpoint_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_text_or_null(*insert, 14, provenance.credential_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(15, static_cast<std::int64_t>(is_quick ? 1 : 0)); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_text_or_null(*insert, 16, provenance.role); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(17, static_cast<std::int64_t>(settings.enable_permission_prompts ? 1 : 0)); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(18, settings.instruction_mode); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(19, settings.launch_context); !r)
        {
            return std::unexpected(r.error());
        }
        // nullopt and "" both store NULL (a Claude launch).
        if (auto r = bind_text_or_null(*insert, 20, settings.codex_approval_policy.value_or("")); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_text_or_null(*insert, 21, settings.codex_sandbox.value_or("")); !r)
        {
            return std::unexpected(r.error());
        }
        // The launch binding, NULL for an ad-hoc launch.
        // Every launch route resolves it (Mcp/RoleBinding.hpp) and passes it
        // in. A caller that names only a role LABEL (a direct store caller)
        // gets that label's live variant at its CURRENT revisions, resolved
        // here, once, at birth and recorded like any other binding -- gates
        // never look a name up later. A label that resolves to nothing stays
        // NULL, which every gate treats as unresolved (fail-closed).
        PolicyBindingIds birth_binding{
            .policy_id = provenance.policy_id,
            .policy_revision = provenance.policy_revision,
            .variant_id = provenance.variant_id,
            .variant_revision = provenance.variant_revision,
        };
        std::string selected_by = provenance.selected_by;
        if (birth_binding.policy_id.empty() && !provenance.role.empty())
        {
            auto variant = find_live_variant_by_label(db, provenance.workspace_id, provenance.role);
            if (!variant)
            {
                return std::unexpected(variant.error());
            }
            if (variant->has_value())
            {
                auto current = load_current_binding(db, (*variant)->variant_id);
                if (!current)
                {
                    return std::unexpected(current.error());
                }
                if (current->has_value())
                {
                    birth_binding = PolicyBindingIds{
                        .policy_id = (*current)->policy.policy_id,
                        .policy_revision = (*current)->policy_revision.revision,
                        .variant_id = (*current)->variant.variant_id,
                        .variant_revision = (*current)->variant_revision.revision,
                    };
                    selected_by = std::string(kSelectedByLegacyName);
                }
            }
        }
        const bool bound = !birth_binding.policy_id.empty();
        if (auto r = bind_text_or_null(*insert, 22, birth_binding.policy_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bound ? insert->bind(23, birth_binding.policy_revision) : insert->bind_null(23); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_text_or_null(*insert, 24, birth_binding.variant_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bound ? insert->bind(25, birth_binding.variant_revision) : insert->bind_null(25); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_text_or_null(*insert, 26, bound ? std::string_view(selected_by) : std::string_view()); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_int_or_null(*insert, 27, provenance.scope_repo_id); !r)
        {
            return std::unexpected(r.error());
        }
        // The snapshot string, verbatim; nullopt and "" store NULL.
        if (auto r = bind_text_or_null(*insert, 28, settings.prompt_resolution.value_or("")); !r)
        {
            return std::unexpected(r.error());
        }
        // "" stores NULL (not metered).
        if (auto r = bind_text_or_null(*insert, 29, provenance.metered_grant); !r)
        {
            return std::unexpected(r.error());
        }
        // The chart binding; no chart = all four NULL.
        if (auto r = bind_int_or_null(*insert, 30, provenance.org_chart_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_int_or_null(*insert, 31,
                provenance.org_chart_id ? std::optional<std::int64_t>(provenance.org_chart_revision) : std::nullopt);
            !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_text_or_null(*insert, 32, provenance.org_node); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_text_or_null(*insert, 33, provenance.org_chart_warnings); !r)
        {
            return std::unexpected(r.error());
        }
        // Who assigned the node after a launch; only a rotation successor of such a session
        // carries them at birth.
        if (auto r = bind_text_or_null(*insert, 34, provenance.org_bound_by); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_text_or_null(*insert, 35, provenance.org_bound_at); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->step(); !r)
        {
            return std::unexpected(r.error());
        }

        if (!origin.owner_kind.empty())
        {
            // add_work_links validates owner_kind is plan/task/question
            // AND that owner_id names a real row — the exact same "no
            // silent creates" guarantee every other provenance write in
            // this codebase carries. A bad origin rolls back the
            // agent_session insert too (same transaction).
            auto linked = add_work_links(
                db, origin.owner_kind, origin.owner_id,
                {WorkLink{.target_kind = "session", .target_id = std::string(session_id), .relation = "spawned"}});
            if (!linked)
            {
                return std::unexpected(linked.error());
            }
        }

        if (auto r = transaction->commit(); !r)
        {
            return std::unexpected(r.error());
        }
        return {};
    }

    std::expected<void, Error> update_agent_session(Database& db, std::string_view session_id, const AgentSessionUpdate& update)
    {
        // A status
        // transition to exited/killed IS "session end" (this function is
        // the one choke point every end path -- reap, stop, kill, delete
        // cascade, reconcile_runner_sessions after a daemon restart -- goes
        // through; it refuses a second transition). That session's message
        // threads auto-close below, atomically with the status write: when
        // the caller already has a transaction open (reconcile_runner_
        // sessions does), both statements simply join it (Transaction does
        // not nest); otherwise this call opens its own, so a failure (or a
        // WriteQueue BUSY retry of the whole job) never leaves "status
        // written, threads not closed" -- a retry would find the status
        // already terminal and refuse. Same sqlite3_get_autocommit probe
        // SymbolStoreInternal.cpp already uses.
        std::optional<Transaction> own_transaction;
        if (update.status && !db.in_transaction())
        {
            auto begun = Transaction::begin(db);
            if (!begun)
            {
                return std::unexpected(begun.error());
            }
            own_transaction.emplace(std::move(*begun));
        }

        auto current = get_agent_session(db, session_id);
        if (!current)
        {
            return std::unexpected(current.error());
        }
        if (!current->has_value())
        {
            return std::unexpected(Error{.code = 0, .message = "agent_session: no session with id `" + std::string(session_id) + "`"});
        }
        const AgentSessionRow& row = **current;

        if (update.status)
        {
            if (*update.status != "exited" && *update.status != "killed")
            {
                return std::unexpected(Error{
                    .code = 0,
                    .message = "agent_session status: must be \"exited\" or \"killed\" — \"running\" is only ever a birth state"});
            }
            if (row.status != "running" && !(row.status == "sleeping" && update.from_sleeping))
            {
                return std::unexpected(Error{
                    .code = 0,
                    .message = "agent_session status: session `" + std::string(session_id) + "` is already " + row.status +
                        " — a closed session's status cannot change again"});
            }
        }

        if (update.external_session_id && !row.external_session_id.empty() && *update.external_session_id != row.external_session_id)
        {
            return std::unexpected(Error{
                .code = 0,
                .message = "agent_session external_session_id: session `" + std::string(session_id) +
                    "` is already attached to a different external id — this is an attach, not a rename"});
        }

        // ?1 (status) is deliberately reused in both the `status` and
        // `closed_at` assignments — SQLite's numbered-parameter binding
        // (same convention resolve_work_id/list_backlinks already use)
        // means it only needs binding once. When nullopt, ?1 binds NULL:
        // COALESCE leaves status untouched, and `NULL IN (...)` is NULL
        // (falsy in a CASE WHEN), leaving closed_at untouched too.
        auto update_stmt = Statement::create(
            db,
            "UPDATE agent_session SET "
            "status = COALESCE(?1, status), "
            "closed_at = CASE WHEN ?1 IN ('exited', 'killed') THEN {NOW} ELSE closed_at END, "
            "exit_code = COALESCE(?2, exit_code), "
            "external_session_id = COALESCE(?3, external_session_id), "
            "updated_at = {NOW} "
            "WHERE session_id = ?4");
        if (!update_stmt)
        {
            return std::unexpected(update_stmt.error());
        }
        if (update.status)
        {
            if (auto r = update_stmt->bind(1, *update.status); !r)
            {
                return std::unexpected(r.error());
            }
        }
        else if (auto r = update_stmt->bind_null(1); !r)
        {
            return std::unexpected(r.error());
        }
        if (update.exit_code)
        {
            if (auto r = update_stmt->bind(2, static_cast<std::int64_t>(*update.exit_code)); !r)
            {
                return std::unexpected(r.error());
            }
        }
        else if (auto r = update_stmt->bind_null(2); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_text_or_null(*update_stmt, 3, update.external_session_id.value_or("")); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = update_stmt->bind(4, session_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = update_stmt->step(); !r)
        {
            return std::unexpected(r.error());
        }

        if (update.status)
        {
            // See this function's own top comment.
            if (auto closed = auto_close_threads_for_ended_session(db, session_id); !closed)
            {
                return std::unexpected(closed.error());
            }
            // A tool call the session
            // never closed (exit mid-call) is closed with the exit, marker
            // 'session-exited', same transaction as the status write. Only
            // this session's open rows; ContextRotation's in-flight read is
            // about live sessions, which this never touches.
            if (auto closed_calls = tool_call_close_open_for_session(db, session_id, kToolCallEndedSessionExited); !closed_calls)
            {
                return std::unexpected(closed_calls.error());
            }
            // The child ended (exited / killed): wake its lead.
            // Best-effort (the store logs and swallows a failure); a root
            // session has no lead and records nothing.
            if (!update.no_child_wake)
            {
                wake_lead(db, session_id, "child", session_id, "child " + std::string(session_id) + " " + *update.status);
            }
        }
        if (own_transaction)
        {
            if (auto committed = own_transaction->commit(); !committed)
            {
                return std::unexpected(committed.error());
            }
        }
        if (update.status)
        {
            // session end is the third flush
            // trigger for the coalesced usage counters (UsageIngest.hpp):
            // whatever the last < 10 s of a mid-turn exit accumulated lands
            // now. Best effort, after the status write is committed: a
            // failure keeps the deltas in memory, never fails the end.
            (void)flush_session_usage(db, session_id, /*forget=*/true);
        }
        return {};
    }

    // ---- See the header.
    std::expected<void, Error> request_agent_session_sleep(Database& db, std::string_view session_id)
    {
        auto update = Statement::create(
            db, "UPDATE agent_session SET sleep_requested_at = {NOW}, updated_at = {NOW} WHERE session_id = ?1 AND status = 'running'");
        if (!update)
        {
            return std::unexpected(update.error());
        }
        if (auto r = update->bind(1, session_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = update->step(); !r)
        {
            return std::unexpected(r.error());
        }
        auto row = get_agent_session(db, session_id);
        if (!row)
        {
            return std::unexpected(row.error());
        }
        if (!row->has_value() || (*row)->status != "running")
        {
            return std::unexpected(Error{
                .code = 0,
                .message = "agent_session: session `" + std::string(session_id) + "` is " + (row->has_value() ? (*row)->status : std::string("gone")) +
                    " — only a running session can ask to sleep"});
        }
        return {};
    }

    std::expected<std::vector<std::string>, Error> list_pending_sleep_sessions(Database& db)
    {
        auto stmt = Statement::create(
            db, "SELECT session_id FROM agent_session WHERE status = 'running' AND sleep_requested_at IS NOT NULL "
                "ORDER BY sleep_requested_at, session_id");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        std::vector<std::string> out;
        for (;;)
        {
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                return out;
            }
            out.push_back(stmt->column_text(0));
        }
    }

    namespace
    {
        [[nodiscard]] std::expected<std::vector<std::string>, Error> list_session_ids_where(Database& db, std::string_view sql)
        {
            auto stmt = Statement::create(db, std::string(sql));
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            std::vector<std::string> out;
            while (true)
            {
                auto row = stmt->step();
                if (!row)
                {
                    return std::unexpected(row.error());
                }
                if (!*row)
                {
                    return out;
                }
                out.push_back(stmt->column_text(0));
            }
        }
    } // namespace

    namespace
    {
        // ---- The per-lineage wake tally, kept at each sleep ----
        //
        // kaarne_meta "<kWakeLineageMetaPrefix><lineage root>" = {"wakes":n,"noopWakes":m,
        // "cursorSession":"<id>","cursorEventId":k}: the cursor is the transcript row the
        // lineage's last sleep ended at, so the next sleep looks only at its own period.
        struct LineageWakeTally
        {
            std::int64_t wakes = 0;
            std::int64_t noop_wakes = 0;
            std::string cursor_session;
            std::int64_t cursor_event_id = 0;
        };

        [[nodiscard]] LineageWakeTally parse_wake_tally(const std::optional<std::string>& stored)
        {
            LineageWakeTally tally;
            if (!stored)
            {
                return tally;
            }
            const auto parsed = nlohmann::json::parse(*stored, nullptr, /*allow_exceptions=*/false);
            if (!parsed.is_object())
            {
                return tally;
            }
            const auto number = [&](const char* key) {
                const auto it = parsed.find(key);
                return it != parsed.end() && it->is_number_integer() ? it->get<std::int64_t>() : std::int64_t{0};
            };
            tally.wakes = number("wakes");
            tally.noop_wakes = number("noopWakes");
            tally.cursor_event_id = number("cursorEventId");
            if (const auto it = parsed.find("cursorSession"); it != parsed.end() && it->is_string())
            {
                tally.cursor_session = it->get<std::string>();
            }
            return tally;
        }

        [[nodiscard]] std::string lineage_root_of(const AgentSessionRow& row)
        {
            return row.lineage_id && !row.lineage_id->empty() ? *row.lineage_id : row.session_id;
        }

        // The daemon's `wake_started` note among the first kWakeNoteScanRows short
        // transcript rows after `after_event_id`: its created_at, or nullopt when there
        // is none or a `wake_failed` note followed it (the wake never got a turn).
        constexpr std::int64_t kWakeNoteScanRows = 200;
        [[nodiscard]] std::expected<std::optional<std::string>, Error> wake_started_after(
            Database& db, std::string_view session_id, std::int64_t after_event_id)
        {
            auto stmt = Statement::create(
                db, "SELECT body, created_at FROM agent_transcript_event WHERE session_id = ?1 AND event_id > ?2 "
                    "AND length(body) <= 4096 ORDER BY event_id LIMIT ?3");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, session_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = stmt->bind(2, after_event_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = stmt->bind(3, kWakeNoteScanRows); !r)
            {
                return std::unexpected(r.error());
            }
            std::optional<std::string> started;
            while (true)
            {
                auto row = stmt->step();
                if (!row)
                {
                    return std::unexpected(row.error());
                }
                if (!*row)
                {
                    return started;
                }
                const std::string body = stmt->column_blob(0);
                if (body.find("\"kaarne_context_note\"") == std::string::npos)
                {
                    continue;
                }
                if (body.find("\"phase\":\"wake_started\"") != std::string::npos)
                {
                    started = stmt->column_text(1);
                }
                else if (started && body.find("\"phase\":\"wake_failed\"") != std::string::npos)
                {
                    started.reset();
                }
            }
        }

        // Did the session make any tool call since `since` other than `orchestrator sleep`?
        [[nodiscard]] std::expected<bool, Error> acted_since(Database& db, std::string_view session_id, const std::string& since)
        {
            auto stmt = Statement::create(
                db, "SELECT name, parameters FROM tool_call WHERE session_id = ?1 AND started_at >= ?2 ORDER BY started_at, id");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, session_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = stmt->bind(2, std::string_view(since)); !r)
            {
                return std::unexpected(r.error());
            }
            while (true)
            {
                auto row = stmt->step();
                if (!row)
                {
                    return std::unexpected(row.error());
                }
                if (!*row)
                {
                    return false;
                }
                if (!is_mcp_tool_in_history(stmt->column_text(0), "orchestrator"))
                {
                    return true;
                }
                const auto parameters = nlohmann::json::parse(
                    stmt->column_is_null(1) ? std::string() : stmt->column_text(1), nullptr, /*allow_exceptions=*/false);
                const auto action = parameters.is_object() ? parameters.find("action") : parameters.end();
                if (!parameters.is_object() || action == parameters.end() || !action->is_string() || action->get<std::string>() != "sleep")
                {
                    return true;
                }
            }
        }

        // At a sleep: did this awake period begin with a wake, and was it a no-op (no
        // tool call but `orchestrator sleep` between the wake and this sleep)? Adds it
        // to the lineage's tally and moves the cursor to the transcript's end.
        [[nodiscard]] std::expected<void, Error> tally_wake_at_sleep(Database& db, const AgentSessionRow& row)
        {
            const std::string key = std::string(kWakeLineageMetaPrefix) + lineage_root_of(row);
            auto stored = get_meta(db, key);
            if (!stored)
            {
                return std::unexpected(stored.error());
            }
            LineageWakeTally tally = parse_wake_tally(*stored);
            const std::int64_t after = tally.cursor_session == row.session_id ? tally.cursor_event_id : 0;
            auto woken_at = wake_started_after(db, row.session_id, after);
            if (!woken_at)
            {
                return std::unexpected(woken_at.error());
            }
            if (*woken_at)
            {
                ++tally.wakes;
                auto acted = acted_since(db, row.session_id, **woken_at);
                if (!acted)
                {
                    return std::unexpected(acted.error());
                }
                if (!*acted)
                {
                    ++tally.noop_wakes;
                }
            }
            auto latest = latest_transcript_event_id(db, row.session_id);
            if (!latest)
            {
                return std::unexpected(latest.error());
            }
            tally.cursor_session = row.session_id;
            tally.cursor_event_id = std::max(after, *latest);
            const nlohmann::json value{{"wakes", tally.wakes}, {"noopWakes", tally.noop_wakes}, {"cursorSession", tally.cursor_session},
                {"cursorEventId", tally.cursor_event_id}};
            return set_meta(db, key, value.dump());
        }
    } // namespace

    std::expected<std::vector<std::string>, Error> list_sleeping_agent_sessions(Database& db)
    {
        return list_session_ids_where(db, "SELECT session_id FROM agent_session WHERE status = 'sleeping' ORDER BY slept_at, session_id");
    }

    std::expected<std::vector<std::string>, Error> list_running_agent_session_ids(Database& db)
    {
        return list_session_ids_where(db, "SELECT session_id FROM agent_session WHERE status = 'running' ORDER BY session_id");
    }

    std::expected<bool, Error> mark_agent_session_sleeping(Database& db, std::string_view session_id, bool at_safe_point)
    {
        auto current = get_agent_session(db, session_id);
        if (!current)
        {
            return std::unexpected(current.error());
        }
        if (!current->has_value() || (*current)->status != "running")
        {
            return false;
        }
        // Same reasoning as update_agent_session: a BUSY retry of the whole
        // job must never find "status written, tool calls still open".
        std::optional<Transaction> own_transaction;
        if (!db.in_transaction())
        {
            auto begun = Transaction::begin(db);
            if (!begun)
            {
                return std::unexpected(begun.error());
            }
            own_transaction.emplace(std::move(*begun));
        }
        auto update = Statement::create(
            db, "UPDATE agent_session SET status = 'sleeping', slept_at = {NOW}, sleep_requested_at = NULL, updated_at = {NOW} "
                "WHERE session_id = ?1 AND status = 'running'");
        if (!update)
        {
            return std::unexpected(update.error());
        }
        if (auto r = update->bind(1, session_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = update->step(); !r)
        {
            return std::unexpected(r.error());
        }
        // Without this a lead's first wake is for its own awake
        // period (every message and report it already handled sits there ready).
        // Per row, against what the lead read (retire_stale_wake_events).
        // The open calls are closed first, with an error: a wait the process died
        // inside showed it nothing, so it is no read.
        if (auto closed_calls = tool_call_close_open_for_session(db, session_id, kToolCallEndedSessionExited); !closed_calls)
        {
            return std::unexpected(closed_calls.error());
        }
        if (auto retired = retire_stale_wake_events(db, session_id, (*current)->sleep_requested_at, at_safe_point); !retired)
        {
            return std::unexpected(retired.error());
        }
        // count the wake this period began with, and whether it was a
        // no-op. A board counter: a failure is logged, it never holds the sleep.
        if (auto tallied = tally_wake_at_sleep(db, **current); !tallied)
        {
            std::cerr << "Kaarne: wake tally for session " << session_id << " failed (" << tallied.error().message
                      << "); the sleep is recorded either way" << std::endl;
        }
        if (own_transaction)
        {
            if (auto committed = own_transaction->commit(); !committed)
            {
                return std::unexpected(committed.error());
            }
        }
        // The process is about to go: same third flush trigger as a session
        // end (UsageIngest.hpp). Best effort, after the commit.
        (void)flush_session_usage(db, session_id, /*forget=*/true);
        return true;
    }

    std::expected<std::unordered_map<std::string, LineageWakeCounts>, Error> lineage_wake_counts(
        Database& db, const std::vector<std::string>& lineage_roots)
    {
        std::unordered_map<std::string, LineageWakeCounts> out;
        if (lineage_roots.empty())
        {
            return out;
        }
        // The members are the root itself and every row carrying its lineage_id
        // (agent_session_lineage_idx); their reports through session_report_session_idx.
        auto handoffs = Statement::create(
            db, "SELECT (SELECT COUNT(*) FROM session_report r WHERE r.outcome = 'handoff' AND r.reporter_session_id IS NULL "
                "AND r.author_id IS NULL AND r.session_id IN (SELECT s.session_id FROM agent_session s WHERE s.session_id = ?1 OR s.lineage_id = ?1)), "
                "(SELECT COUNT(*) FROM agent_session s WHERE (s.session_id = ?1 OR s.lineage_id = ?1) AND s.rotation_state = ?2)");
        if (!handoffs)
        {
            return std::unexpected(handoffs.error());
        }
        for (const auto& root : lineage_roots)
        {
            if (root.empty() || out.contains(root))
            {
                continue;
            }
            LineageWakeCounts counts;
            auto stored = get_meta(db, std::string(kWakeLineageMetaPrefix) + root);
            if (!stored)
            {
                return std::unexpected(stored.error());
            }
            const LineageWakeTally tally = parse_wake_tally(*stored);
            counts.wakes = tally.wakes;
            counts.noop_wakes = tally.noop_wakes;
            if (auto r = handoffs->bind(1, std::string_view(root)); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = handoffs->bind(2, kRotationStateDoneSynthetic); !r)
            {
                return std::unexpected(r.error());
            }
            auto row = handoffs->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (*row)
            {
                counts.daemon_handoffs = handoffs->column_int64(0) + handoffs->column_int64(1);
            }
            if (auto r = handoffs->reset(); !r)
            {
                return std::unexpected(r.error());
            }
            out.emplace(root, counts);
        }
        return out;
    }

    std::expected<void, Error> cancel_agent_session_sleep(Database& db, std::string_view session_id)
    {
        auto update = Statement::create(
            db, "UPDATE agent_session SET sleep_requested_at = NULL, updated_at = {NOW} "
                "WHERE session_id = ?1 AND status = 'running' AND sleep_requested_at IS NOT NULL");
        if (!update)
        {
            return std::unexpected(update.error());
        }
        if (auto r = update->bind(1, session_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = update->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return {};
    }

    std::expected<bool, Error> revert_agent_session_sleep(Database& db, std::string_view session_id)
    {
        auto current = get_agent_session(db, session_id);
        if (!current)
        {
            return std::unexpected(current.error());
        }
        if (!current->has_value() || (*current)->status != "sleeping")
        {
            return false;
        }
        auto update = Statement::create(
            db, "UPDATE agent_session SET status = 'running', slept_at = NULL, sleep_requested_at = {NOW}, updated_at = {NOW} "
                "WHERE session_id = ?1 AND status = 'sleeping'");
        if (!update)
        {
            return std::unexpected(update.error());
        }
        if (auto r = update->bind(1, session_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = update->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return true;
    }

    std::expected<std::optional<AgentSessionRow>, Error> get_agent_session(Database& db, std::string_view session_id)
    {
        auto stmt = Statement::create(db, std::string(kAgentSessionSelect) + "WHERE session_id = ?");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, session_id); !r)
        {
            return std::unexpected(r.error());
        }
        auto row = stmt->step();
        if (!row)
        {
            return std::unexpected(row.error());
        }
        if (!*row)
        {
            return std::optional<AgentSessionRow>{};
        }
        return std::optional<AgentSessionRow>{row_from_statement(*stmt)};
    }

    std::expected<AgentSessionUsageRollup, Error> sum_agent_session_usage_for_origin(
        Database& db, std::string_view owner_kind, std::string_view owner_id)
    {
        auto stmt = Statement::create(
            db,
            "SELECT COUNT(*), COALESCE(SUM(s.usage_turns), 0), COALESCE(SUM(s.usage_input_tokens), 0), "
            "COALESCE(SUM(s.usage_cache_creation_tokens), 0), COALESCE(SUM(s.usage_cache_read_tokens), 0), "
            "COALESCE(SUM(s.usage_output_tokens), 0) "
            "FROM work_link wl JOIN agent_session s ON s.session_id = wl.target_id "
            "WHERE wl.owner_kind = ?1 AND wl.owner_id = ?2 AND wl.target_kind = 'session' AND wl.relation = 'spawned'");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, owner_kind); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(2, owner_id); !r)
        {
            return std::unexpected(r.error());
        }
        auto row = stmt->step();
        if (!row)
        {
            return std::unexpected(row.error());
        }
        AgentSessionUsageRollup out;
        if (*row)
        {
            out.sessions = stmt->column_int64(0);
            out.usage.turns = stmt->column_int64(1);
            out.usage.input_tokens = stmt->column_int64(2);
            out.usage.cache_creation_tokens = stmt->column_int64(3);
            out.usage.cache_read_tokens = stmt->column_int64(4);
            out.usage.output_tokens = stmt->column_int64(5);
        }

        // Plus the archived usage of owner_id's sessions
        // already deleted from the board (delete_agent_session folds each
        // one in), so a finished task keeps its cost.
        auto archived = Statement::create(
            db,
            "SELECT sessions, usage_turns, usage_input_tokens, usage_cache_creation_tokens, usage_cache_read_tokens, "
            "usage_output_tokens FROM usage_archive WHERE owner_kind = ?1 AND owner_id = ?2");
        if (!archived)
        {
            return std::unexpected(archived.error());
        }
        if (auto r = archived->bind(1, owner_kind); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = archived->bind(2, owner_id); !r)
        {
            return std::unexpected(r.error());
        }
        auto archived_row = archived->step();
        if (!archived_row)
        {
            return std::unexpected(archived_row.error());
        }
        if (*archived_row)
        {
            out.sessions += archived->column_int64(0);
            out.usage.turns += archived->column_int64(1);
            out.usage.input_tokens += archived->column_int64(2);
            out.usage.cache_creation_tokens += archived->column_int64(3);
            out.usage.cache_read_tokens += archived->column_int64(4);
            out.usage.output_tokens += archived->column_int64(5);
        }
        return out;
    }

    std::expected<std::optional<std::string>, Error> resolve_agent_session_by_external_id(
        Database& db, std::string_view external_session_id, std::int64_t workspace_id)
    {
        auto stmt = Statement::create(
            db, "SELECT session_id FROM agent_session WHERE workspace_id = ? AND external_session_id = ?");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, workspace_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(2, external_session_id); !r)
        {
            return std::unexpected(r.error());
        }
        auto row = stmt->step();
        if (!row)
        {
            return std::unexpected(row.error());
        }
        if (!*row)
        {
            return std::optional<std::string>{};
        }
        return std::optional<std::string>{stmt->column_text(0)};
    }

    std::expected<std::vector<AgentSessionRow>, Error> list_agent_sessions(
        Database& db, std::int64_t workspace_id, const AgentSessionFilter& filter)
    {
        std::string sql = std::string(kAgentSessionSelect) + "WHERE workspace_id = ?";
        append_agent_session_filters(sql, filter);
        sql += " ORDER BY updated_at DESC, session_id";
        append_agent_session_limit(sql, filter);

        auto stmt = Statement::create(db, sql);
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        int index = 1;
        if (auto r = stmt->bind(index++, workspace_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_agent_session_filters(*stmt, index, filter); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_agent_session_limit(*stmt, index, filter); !r)
        {
            return std::unexpected(r.error());
        }

        std::vector<AgentSessionRow> out;
        while (true)
        {
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                break;
            }
            out.push_back(row_from_statement(*stmt));
        }
        return out;
    }

    std::expected<std::vector<AgentSessionRow>, Error> list_agent_sessions_for_workspaces(
        Database& db, const std::optional<std::vector<std::int64_t>>& workspace_ids, const AgentSessionFilter& filter)
    {
        // A principal with zero memberships is a real, valid caller (not
        // an error) — "IN ()" is invalid SQLite syntax, so this is the one
        // case worth short-circuiting before ever building a statement.
        if (workspace_ids && workspace_ids->empty())
        {
            return std::vector<AgentSessionRow>{};
        }

        std::string sql = std::string(kAgentSessionSelect) + "WHERE 1 = 1";
        if (workspace_ids)
        {
            sql += " AND workspace_id IN (";
            for (std::size_t i = 0; i < workspace_ids->size(); ++i)
            {
                sql += (i == 0) ? "?" : ", ?";
            }
            sql += ")";
        }
        append_agent_session_filters(sql, filter);
        sql += " ORDER BY updated_at DESC, session_id";
        append_agent_session_limit(sql, filter);

        auto stmt = Statement::create(db, sql);
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        int index = 1;
        if (workspace_ids)
        {
            for (const auto workspace_id : *workspace_ids)
            {
                if (auto r = stmt->bind(index++, workspace_id); !r)
                {
                    return std::unexpected(r.error());
                }
            }
        }
        if (auto r = bind_agent_session_filters(*stmt, index, filter); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_agent_session_limit(*stmt, index, filter); !r)
        {
            return std::unexpected(r.error());
        }

        std::vector<AgentSessionRow> out;
        while (true)
        {
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                break;
            }
            out.push_back(row_from_statement(*stmt));
        }
        return out;
    }

    std::expected<bool, Error> delete_agent_session(Database& db, std::string_view session_id)
    {
        auto current = get_agent_session(db, session_id);
        if (!current)
        {
            return std::unexpected(current.error());
        }
        if (!current->has_value())
        {
            return false;
        }

        // Land whatever the in-memory
        // coalescer still holds so the archive below sees the final counters
        // (a session deleted without ever reaching a terminal status).
        (void)flush_session_usage(db, session_id, /*forget=*/true);

        auto transaction = Transaction::begin(db);
        if (!transaction)
        {
            return std::unexpected(transaction.error());
        }

        // Growth the budget ledger has not seen yet goes on
        // today's row before the counters it is computed from are gone.
        if (current->value().org_chart_id)
        {
            if (auto accrued = accrue_org_node_usage_of_session(db, session_id, org_usage_day(std::time(nullptr))); !accrued)
            {
                return std::unexpected(accrued.error());
            }
        }

        // Fold this session's usage into the per-owner archive BEFORE its
        // work_links (the only link from owner to session) and the row
        // itself are deleted -- see kSchemaDdl's usage_archive comment.
        {
            auto archive = Statement::create(
                db,
                "INSERT INTO usage_archive (owner_kind, owner_id, sessions, usage_turns, usage_input_tokens, "
                "usage_cache_creation_tokens, usage_cache_read_tokens, usage_output_tokens) "
                "SELECT wl.owner_kind, wl.owner_id, 1, s.usage_turns, s.usage_input_tokens, s.usage_cache_creation_tokens, "
                "s.usage_cache_read_tokens, s.usage_output_tokens "
                "FROM work_link wl JOIN agent_session s ON s.session_id = wl.target_id "
                "WHERE wl.target_kind = 'session' AND wl.target_id = ?1 AND wl.relation = 'spawned' "
                "AND wl.owner_kind IN ('plan','task','question') "
                "ON CONFLICT(owner_kind, owner_id) DO UPDATE SET sessions = usage_archive.sessions + 1, "
                "usage_turns = usage_archive.usage_turns + excluded.usage_turns, "
                "usage_input_tokens = usage_archive.usage_input_tokens + excluded.usage_input_tokens, "
                "usage_cache_creation_tokens = usage_archive.usage_cache_creation_tokens + excluded.usage_cache_creation_tokens, "
                "usage_cache_read_tokens = usage_archive.usage_cache_read_tokens + excluded.usage_cache_read_tokens, "
                "usage_output_tokens = usage_archive.usage_output_tokens + excluded.usage_output_tokens");
            if (!archive)
            {
                return std::unexpected(archive.error());
            }
            if (auto r = archive->bind(1, session_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = archive->step(); !r)
            {
                return std::unexpected(r.error());
            }
        }

        auto delete_transcript = Statement::create(db, "DELETE FROM agent_transcript_event WHERE session_id = ?");
        if (!delete_transcript)
        {
            return std::unexpected(delete_transcript.error());
        }
        if (auto r = delete_transcript->bind(1, session_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = delete_transcript->step(); !r)
        {
            return std::unexpected(r.error());
        }

        // The deleted session's delegation children must not become depth-0
        // orphans. The link delete below removes every spawned_by link the
        // session OWNS (its children's only parent edge), so hand each child to
        // the deleted row's rotation successor when it has one (the child stays
        // under the same lineage; a whole-lineage delete runs oldest-first and
        // so walks the children up to the head), else to the deleted row's own
        // parent (the lead that delegated it -- so a lead can still reach and
        // delete them), else they become roots (operator-launched world; the
        // operator can delete those). Same transaction as the purge.
        {
            auto new_owner = Statement::create(
                db,
                "SELECT COALESCE("
                "(SELECT s.session_id FROM agent_session s WHERE s.rotated_from_session_id = ?1 LIMIT 1), "
                "(SELECT l.owner_id FROM work_link l WHERE l.owner_kind = 'session' AND l.target_kind = 'session' "
                "AND l.relation = 'spawned_by' AND l.target_id = ?1 LIMIT 1))");
            if (!new_owner)
            {
                return std::unexpected(new_owner.error());
            }
            if (auto r = new_owner->bind(1, session_id); !r)
            {
                return std::unexpected(r.error());
            }
            auto stepped = new_owner->step();
            if (!stepped)
            {
                return std::unexpected(stepped.error());
            }
            if (*stepped && !new_owner->column_is_null(0))
            {
                const std::string target_owner = new_owner->column_text(0);
                if (target_owner != session_id)
                {
                    // Not UPDATE OR IGNORE: the NOT EXISTS skips
                    // exactly the rows OR IGNORE skipped -- a child the new
                    // owner already holds a spawned_by link to (the work_link
                    // PK under ?2); the matched rows differ only by target_id,
                    // so they cannot collide with each other. The skipped
                    // duplicate goes with the link delete below, as before.
                    auto reparent = Statement::create(
                        db,
                        "UPDATE work_link SET owner_id = ?2 WHERE owner_kind = 'session' AND owner_id = ?1 "
                        "AND target_kind = 'session' AND relation = 'spawned_by' AND target_id != ?2 "
                        "AND NOT EXISTS (SELECT 1 FROM work_link x WHERE x.owner_kind = 'session' AND x.owner_id = ?2 "
                        "AND x.target_kind = 'session' AND x.target_id = work_link.target_id AND x.relation = 'spawned_by')");
                    if (!reparent)
                    {
                        return std::unexpected(reparent.error());
                    }
                    if (auto r = reparent->bind(1, session_id); !r)
                    {
                        return std::unexpected(r.error());
                    }
                    if (auto r = reparent->bind(2, std::string_view(target_owner)); !r)
                    {
                        return std::unexpected(r.error());
                    }
                    if (auto r = reparent->step(); !r)
                    {
                        return std::unexpected(r.error());
                    }
                }
            }
        }

        // The lineage owns its message
        // threads, so a deleted iteration's threads stay readable AND owned by
        // the lineage -- re-pointed at its rotation successor, else at its own
        // predecessor, before the row goes (otherwise the v86 ON DELETE SET
        // NULL would orphan them out of the lineage). A session outside any
        // lineage has neither, which writes NULL -- exactly what SET NULL does.
        // The sender role/title snapshot on the thread is untouched.
        {
            auto repoint = Statement::create(
                db,
                "UPDATE message_thread SET origin_session_id = COALESCE("
                "(SELECT s.session_id FROM agent_session s WHERE s.rotated_from_session_id = ?1 LIMIT 1), "
                "(SELECT p.session_id FROM agent_session p WHERE p.session_id = "
                "(SELECT d.rotated_from_session_id FROM agent_session d WHERE d.session_id = ?1))) "
                "WHERE origin_session_id = ?1");
            if (!repoint)
            {
                return std::unexpected(repoint.error());
            }
            if (auto r = repoint->bind(1, session_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = repoint->step(); !r)
            {
                return std::unexpected(r.error());
            }
        }

        auto delete_links = Statement::create(
            db,
            "DELETE FROM work_link WHERE (target_kind = 'session' AND target_id = ?1) OR (owner_kind = 'session' AND owner_id = ?1)");
        if (!delete_links)
        {
            return std::unexpected(delete_links.error());
        }
        if (auto r = delete_links->bind(1, session_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = delete_links->step(); !r)
        {
            return std::unexpected(r.error());
        }

        auto delete_session = Statement::create(db, "DELETE FROM agent_session WHERE session_id = ?");
        if (!delete_session)
        {
            return std::unexpected(delete_session.error());
        }
        if (auto r = delete_session->bind(1, session_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = delete_session->step(); !r)
        {
            return std::unexpected(r.error());
        }

        // Lineage splice: the deleted row is gone (so the UNIQUE
        // rotated_from index has room), hand its successor (if any) the
        // deleted row's own predecessor (NULL when the deleted row was the
        // root, which makes the successor the new root).
        {
            auto splice = Statement::create(
                db, "UPDATE agent_session SET rotated_from_session_id = ?1 WHERE rotated_from_session_id = ?2");
            if (!splice)
            {
                return std::unexpected(splice.error());
            }
            if (current->value().rotated_from_session_id)
            {
                if (auto r = splice->bind(1, std::string_view(*current->value().rotated_from_session_id)); !r)
                {
                    return std::unexpected(r.error());
                }
            }
            else if (auto r = splice->bind_null(1); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = splice->bind(2, session_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = splice->step(); !r)
            {
                return std::unexpected(r.error());
            }
        }

        if (auto r = transaction->commit(); !r)
        {
            return std::unexpected(r.error());
        }
        return true;
    }

    std::expected<void, Error> link_rotation(
        Database& db, std::string_view predecessor_id, std::string_view successor_id, std::int64_t at_tokens)
    {
        if (predecessor_id == successor_id)
        {
            return std::unexpected(Error{.code = 0, .message = "link_rotation: a session cannot rotate into itself"});
        }

        auto transaction = Transaction::begin(db);
        if (!transaction)
        {
            return std::unexpected(transaction.error());
        }

        auto pred = get_agent_session(db, predecessor_id);
        if (!pred)
        {
            return std::unexpected(pred.error());
        }
        if (!pred->has_value())
        {
            return std::unexpected(Error{.code = 0, .message = "link_rotation: no session with id `" + std::string(predecessor_id) + "`"});
        }
        auto succ = get_agent_session(db, successor_id);
        if (!succ)
        {
            return std::unexpected(succ.error());
        }
        if (!succ->has_value())
        {
            return std::unexpected(Error{.code = 0, .message = "link_rotation: no session with id `" + std::string(successor_id) + "`"});
        }

        if (succ->value().rotated_from_session_id)
        {
            if (*succ->value().rotated_from_session_id == predecessor_id)
            {
                return {}; // same pair again: idempotent no-op
            }
            return std::unexpected(Error{
                .code = 0,
                .message = "link_rotation: session `" + std::string(successor_id) + "` was already rotated from `" +
                    *succ->value().rotated_from_session_id + "`"});
        }
        if (succ->value().lineage_id)
        {
            return std::unexpected(Error{
                .code = 0,
                .message = "link_rotation: successor `" + std::string(successor_id) + "` already belongs to lineage `" +
                    *succ->value().lineage_id + "`"});
        }

        // Predecessor: lineage root id + iteration, only where still unset.
        {
            auto stmt = Statement::create(
                db,
                "UPDATE agent_session SET lineage_id = COALESCE(lineage_id, session_id), "
                "rotation_iteration = COALESCE(rotation_iteration, 1) WHERE session_id = ?");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, predecessor_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = stmt->step(); !r)
            {
                return std::unexpected(r.error());
            }
        }
        // Successor: inherits the predecessor's (now set) lineage, iteration + 1.
        // The UNIQUE partial index on rotated_from_session_id refuses a second
        // successor for the same predecessor right here.
        {
            auto stmt = Statement::create(
                db,
                "UPDATE agent_session SET "
                "lineage_id = (SELECT p.lineage_id FROM agent_session p WHERE p.session_id = ?1), "
                "rotation_iteration = (SELECT p.rotation_iteration + 1 FROM agent_session p WHERE p.session_id = ?1), "
                "rotated_from_session_id = ?1, rotated_at_tokens = ?2 WHERE session_id = ?3");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, predecessor_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = stmt->bind(2, at_tokens); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = stmt->bind(3, successor_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = stmt->step(); !r)
            {
                return std::unexpected(Error{
                    .code = r.error().code,
                    .message = "link_rotation: predecessor `" + std::string(predecessor_id) +
                        "` already has a successor (" + r.error().message + ")"});
            }
        }
        // Anything the successor already accrued counts for the
        // lineage too.
        {
            auto stmt = Statement::create(
                db,
                "UPDATE org_node_usage_day SET lineage_id = (SELECT s.lineage_id FROM agent_session s WHERE s.session_id = ?1) WHERE session_id = ?1");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, successor_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = stmt->step(); !r)
            {
                return std::unexpected(r.error());
            }
        }

        return transaction->commit();
    }

    std::expected<std::vector<AgentSessionRow>, Error> list_lineage(Database& db, std::string_view lineage_id, std::int64_t limit)
    {
        auto stmt = Statement::create(
            db,
            std::string(kAgentSessionSelect) +
                "WHERE lineage_id = ?1 ORDER BY rotation_iteration DESC, session_id DESC LIMIT " + std::to_string(limit));
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, lineage_id); !r)
        {
            return std::unexpected(r.error());
        }
        std::vector<AgentSessionRow> out;
        while (true)
        {
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                break;
            }
            out.push_back(row_from_statement(*stmt));
        }
        std::reverse(out.begin(), out.end());
        return out;
    }

    std::expected<void, Error> resume_agent_session(
        Database& db, std::string_view session_id, const AgentSessionSpawnSettings& settings)
    {
        auto current = get_agent_session(db, session_id);
        if (!current)
        {
            return std::unexpected(current.error());
        }
        if (!current->has_value())
        {
            return std::unexpected(Error{.code = 0, .message = "agent_session: no session with id `" + std::string(session_id) + "`"});
        }

        auto update_stmt = Statement::create(
            db,
            "UPDATE agent_session SET status = 'running', closed_at = NULL, exit_code = NULL, slept_at = NULL, sleep_requested_at = NULL, "
            "model = ?1, permission_mode = ?2, effort = ?3, enable_permission_prompts = ?4, "
            "codex_approval_policy = COALESCE(?6, codex_approval_policy), codex_sandbox = COALESCE(?7, codex_sandbox), "
            "updated_at = {NOW} "
            "WHERE session_id = ?5");
        if (!update_stmt)
        {
            return std::unexpected(update_stmt.error());
        }
        if (auto r = bind_text_or_null(*update_stmt, 1, settings.model); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_text_or_null(*update_stmt, 2, settings.permission_mode); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_text_or_null(*update_stmt, 3, settings.effort); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = update_stmt->bind(4, static_cast<std::int64_t>(settings.enable_permission_prompts ? 1 : 0)); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = update_stmt->bind(5, session_id); !r)
        {
            return std::unexpected(r.error());
        }
        // NULL (nullopt) keeps the stored policy via COALESCE.
        if (auto r = bind_text_or_null(*update_stmt, 6, settings.codex_approval_policy.value_or("")); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_text_or_null(*update_stmt, 7, settings.codex_sandbox.value_or("")); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = update_stmt->step(); !r)
        {
            return std::unexpected(r.error());
        }
        // Whoever resumed a sleeper, its ready events were shown to
        // nobody yet, so its next sleep must not retire them. Best effort: losing
        // this never undoes a resume that already happened.
        if ((*current)->status == "sleeping")
        {
            if (auto kept = keep_wake_events_past_next_sleep(db, session_id); !kept)
            {
                std::fprintf(stderr, "Kaarne: wake-events-keep-failed session=%.*s message=%s\n", static_cast<int>(session_id.size()), session_id.data(),
                    kept.error().message.c_str());
            }
        }
        return {};
    }

    std::expected<bool, Error> set_agent_session_codex_cli_version(
        Database& db, std::string_view session_id, std::string_view cli_version)
    {
        auto update_stmt = Statement::create(db, "UPDATE agent_session SET codex_cli_version = ?1 WHERE session_id = ?2");
        if (!update_stmt)
        {
            return std::unexpected(update_stmt.error());
        }
        if (auto r = bind_text_or_null(*update_stmt, 1, cli_version); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = update_stmt->bind(2, session_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = update_stmt->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return db.changes() > 0;
    }

    std::expected<bool, Error> set_rotation_attempt_state(
        Database& db, std::string_view session_id, const RotationAttemptUpdate& update)
    {
        // Built from fixed fragments only; every value is bound.
        std::string sql = "UPDATE agent_session SET rotation_attempts = ";
        sql += update.attempts ? "?1" : "rotation_attempts + ?1";
        if (update.state)
        {
            sql += ", rotation_state = ?2";
        }
        if (update.last_error)
        {
            sql += ", rotation_last_error = ?3";
        }
        if (update.stamp_attempt)
        {
            sql += ", rotation_last_attempt_at = {NOW}";
        }
        if (update.next_attempt_in_seconds)
        {
            sql += *update.next_attempt_in_seconds < 0 ? ", rotation_next_attempt_at = NULL"
                                                       : ", rotation_next_attempt_at = datetime('now', '+' || ?4 || ' seconds')";
        }
        if (update.report_seq)
        {
            sql += ", rotation_report_seq = ?5";
        }
        sql += " WHERE session_id = ?6";
        auto stmt = Statement::create(db, sql);
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, update.attempts ? *update.attempts : update.attempts_delta); !r)
        {
            return std::unexpected(r.error());
        }
        if (update.state)
        {
            if (auto r = bind_text_or_null(*stmt, 2, *update.state); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (update.last_error)
        {
            if (auto r = bind_text_or_null(*stmt, 3, *update.last_error); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (update.next_attempt_in_seconds && *update.next_attempt_in_seconds >= 0)
        {
            if (auto r = stmt->bind(4, *update.next_attempt_in_seconds); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (update.report_seq)
        {
            if (auto r = stmt->bind(5, *update.report_seq); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (auto r = stmt->bind(6, session_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return db.changes() > 0;
    }

    std::expected<bool, Error> set_api_resume_state(Database& db, std::string_view session_id, const ApiResumeUpdate& update)
    {
        // set_rotation_attempt_state's shape. Built from fixed fragments only; every value is bound.
        std::string sql = "UPDATE agent_session SET api_resume_attempts = ";
        sql += update.attempts ? "?1" : "api_resume_attempts + ?1";
        sql += ", api_resume_day_count = ";
        sql += update.day_count ? "?2" : "api_resume_day_count + ?2";
        if (update.state)
        {
            sql += ", api_resume_state = ?3";
        }
        if (update.error_class)
        {
            sql += ", api_resume_class = ?4";
        }
        if (update.stamp_first_error)
        {
            sql += ", api_resume_first_error_at = {NOW}";
        }
        else if (update.first_error_at)
        {
            sql += ", api_resume_first_error_at = ?5";
        }
        if (update.next_at)
        {
            sql += ", api_resume_next_at = ?10"; // An absolute stamp on the pass's clock wins
        }
        else if (update.next_in_seconds)
        {
            sql += *update.next_in_seconds < 0 ? ", api_resume_next_at = NULL" : ", api_resume_next_at = datetime('now', '+' || ?6 || ' seconds')";
        }
        if (update.last_error)
        {
            sql += ", api_resume_last_error = ?7";
        }
        if (update.day)
        {
            sql += ", api_resume_day = ?8";
        }
        sql += " WHERE session_id = ?9";
        auto stmt = Statement::create(db, sql);
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, update.attempts ? *update.attempts : update.attempts_delta); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(2, update.day_count ? *update.day_count : update.day_count_delta); !r)
        {
            return std::unexpected(r.error());
        }
        const auto bind_optional_text = [&stmt](int index, const std::optional<std::string>& value) -> std::expected<void, Error> {
            if (!value)
            {
                return {};
            }
            if (auto r = bind_text_or_null(*stmt, index, *value); !r)
            {
                return std::unexpected(r.error());
            }
            return {};
        };
        if (auto r = bind_optional_text(3, update.state); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_optional_text(4, update.error_class); !r)
        {
            return std::unexpected(r.error());
        }
        if (!update.stamp_first_error)
        {
            if (auto r = bind_optional_text(5, update.first_error_at); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (!update.next_at && update.next_in_seconds && *update.next_in_seconds >= 0)
        {
            if (auto r = stmt->bind(6, *update.next_in_seconds); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (auto r = bind_optional_text(7, update.last_error); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_optional_text(8, update.day); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(9, session_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_optional_text(10, update.next_at); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return db.changes() > 0;
    }

    std::expected<std::vector<std::string>, Error> list_active_api_resume_session_ids(Database& db)
    {
        // The rows the auto-resume pass owns whatever their process does.
        auto stmt = Statement::create(
            db,
            "SELECT session_id FROM agent_session WHERE api_resume_state IN ('scheduled', 'resuming') "
            "ORDER BY api_resume_next_at, session_id");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        std::vector<std::string> ids;
        while (true)
        {
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                return ids;
            }
            ids.push_back(stmt->column_text(0));
        }
    }

    std::expected<std::vector<ApiResumeDownRecord>, Error> list_api_resume_down_records(Database& db, std::span<const std::string> session_ids)
    {
        std::vector<ApiResumeDownRecord> out;
        if (session_ids.empty())
        {
            return out;
        }
        std::string placeholders;
        for (std::size_t i = 0; i < session_ids.size(); ++i)
        {
            placeholders += (i == 0) ? "?" : ", ?";
        }
        auto stmt = Statement::create(db,
            "SELECT session_id, api_resume_state, api_resume_class, api_resume_first_error_at, api_resume_next_at FROM agent_session "
            "WHERE session_id IN (" + placeholders + ") AND api_resume_state IN ('scheduled', 'resuming', 'gave_up', 'needs_owner')");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        int index = 1;
        for (const auto& id : session_ids)
        {
            if (auto r = stmt->bind(index++, std::string_view(id)); !r)
            {
                return std::unexpected(r.error());
            }
        }
        const auto optional_text = [&stmt](int column) -> std::optional<std::string> {
            if (stmt->column_is_null(column))
            {
                return std::nullopt;
            }
            return stmt->column_text(column);
        };
        while (true)
        {
            auto step = stmt->step();
            if (!step)
            {
                return std::unexpected(step.error());
            }
            if (!*step)
            {
                return out;
            }
            out.push_back(ApiResumeDownRecord{.session_id = stmt->column_text(0), .state = stmt->column_text(1), .error_class = optional_text(2),
                .first_error_at = optional_text(3), .next_at = optional_text(4)});
        }
    }

    std::expected<bool, Error> request_manual_rotation(
        Database& db, std::string_view session_id, std::string_view state, std::string_view reason)
    {
        auto stmt = Statement::create(
            db,
            "UPDATE agent_session SET "
            "rotation_attempts = CASE WHEN rotation_state IN ('requested', 'awaiting_report', 'manual_requested', 'manual_deferred') "
            "THEN rotation_attempts ELSE 0 END, "
            "rotation_state = ?1, rotation_last_error = ?2, rotation_last_attempt_at = {NOW}, rotation_next_attempt_at = NULL "
            "WHERE session_id = ?3 AND status = 'running' AND (rotation_state IS NULL OR rotation_state <> 'launching')");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, state); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_text_or_null(*stmt, 2, reason); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(3, session_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return db.changes() > 0;
    }

    std::expected<bool, Error> update_agent_session_effort(
        Database& db, std::string_view session_id, std::string_view effort)
    {
        auto update_stmt = Statement::create(
            db, "UPDATE agent_session SET effort = ?1, updated_at = {NOW} WHERE session_id = ?2");
        if (!update_stmt)
        {
            return std::unexpected(update_stmt.error());
        }
        if (auto r = bind_text_or_null(*update_stmt, 1, effort); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = update_stmt->bind(2, session_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = update_stmt->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return db.changes() > 0;
    }

    std::expected<bool, Error> set_agent_session_prompt_resolution(
        Database& db, std::string_view session_id, std::string_view prompt_resolution_json)
    {
        auto update_stmt = Statement::create(db, "UPDATE agent_session SET prompt_resolution = ?1 WHERE session_id = ?2");
        if (!update_stmt)
        {
            return std::unexpected(update_stmt.error());
        }
        if (auto r = bind_text_or_null(*update_stmt, 1, prompt_resolution_json); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = update_stmt->bind(2, session_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = update_stmt->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return db.changes() > 0;
    }

    std::expected<bool, Error> set_agent_session_launched_device(
        Database& db, std::string_view session_id, std::string_view device_id)
    {
        auto update_stmt = Statement::create(db, "UPDATE agent_session SET launched_device_id = ?1 WHERE session_id = ?2");
        if (!update_stmt)
        {
            return std::unexpected(update_stmt.error());
        }
        if (auto r = bind_text_or_null(*update_stmt, 1, device_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = update_stmt->bind(2, session_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = update_stmt->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return db.changes() > 0;
    }

    std::expected<std::optional<std::string>, Error> get_agent_session_launched_device(Database& db, std::string_view session_id)
    {
        auto stmt = Statement::create(db, "SELECT COALESCE(launched_device_id, '') FROM agent_session WHERE session_id = ?1");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, session_id); !r)
        {
            return std::unexpected(r.error());
        }
        auto row = stmt->step();
        if (!row)
        {
            return std::unexpected(row.error());
        }
        if (!*row)
        {
            return std::optional<std::string>{};
        }
        return std::optional<std::string>{stmt->column_text(0)};
    }

    std::expected<std::optional<AgentSessionScope>, Error> get_agent_session_scope(Database& db, std::string_view session_id)
    {
        auto stmt = Statement::create(
            db,
            "SELECT w.slug, COALESCE(r.root_path, '') FROM agent_session s "
            "JOIN workspace w ON w.workspace_id = s.workspace_id "
            "LEFT JOIN repo r ON r.repo_id = s.scope_repo_id AND r.workspace_id = s.workspace_id "
            "WHERE s.session_id = ?1");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, session_id); !r)
        {
            return std::unexpected(r.error());
        }
        auto row = stmt->step();
        if (!row)
        {
            return std::unexpected(row.error());
        }
        if (!*row)
        {
            return std::optional<AgentSessionScope>{};
        }
        return std::optional<AgentSessionScope>{AgentSessionScope{.workspace_slug = stmt->column_text(0), .repo_key = stmt->column_text(1)}};
    }

    std::expected<std::optional<RunnerClaimResult>, Error> claim_agent_session_runner(
        Database& db, std::string_view session_id, std::string_view runner_id)
    {
        auto current = get_agent_session(db, session_id);
        if (!current)
        {
            return std::unexpected(current.error());
        }
        if (!current->has_value())
        {
            return std::nullopt;
        }
        if (!(*current)->runner.empty())
        {
            return (*current)->runner == runner_id ? RunnerClaimResult::AlreadyOwned : RunnerClaimResult::OwnedByAnotherRunner;
        }

        auto claim_stmt = Statement::create(db, "UPDATE agent_session SET runner = ? WHERE session_id = ?");
        if (!claim_stmt)
        {
            return std::unexpected(claim_stmt.error());
        }
        if (auto r = claim_stmt->bind(1, runner_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = claim_stmt->bind(2, session_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = claim_stmt->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return RunnerClaimResult::Claimed;
    }

    namespace
    {
        // The bound on the wait that proves an ended startup orphan is gone before its row may flip. A
        // TerminateProcess'd process is normally gone in milliseconds; a row whose process is not gone within this
        // bound stays 'running' (never resumed as a twin of a live conversation).
        constexpr std::chrono::milliseconds kStartupOrphanGoneBound{5000};

        // The startup pre-pass of reconcile_runner_sessions (check_local_pid_liveness=true, i.e. Server::create's
        // dashboard-only startup reconcile, its only such caller). A 'running' row of
        // `runner_id` that is not in `still_running_session_ids` (the adopt pass's keep_running list: adopted,
        // attached-elsewhere and foreign host rows never get here) and whose os_pid is a live process this daemon
        // has no handle or pipe for is an unreachable orphan of a previous daemon. It is ended ONLY when all of:
        //   1. session_process recorded that exact pid for this session with a start token equal to the live one
        //      (a reused pid is never signalled -- the in-transaction loop flips it as `pid-reused`, as before);
        //   2. no live process owns it: the recorded parent_pid, when alive with a start token not later than the
        //      child's (so it is the real parent, not a reused pid), is a live daemon/host that still holds it (a
        //      second daemon on the same database) -- left alone, `orphan-kept reason=owner-alive`. This daemon is
        //      never that parent at startup (its own children do not exist yet);
        //   3. Orchestrator::terminate_recorded_processes (the identity-checked kill: start-time-mismatch,
        //      never-kill set, shared-server ancestry) delivered the kill, and wait_process_gone proves it gone
        //      within kStartupOrphanGoneBound.
        // Runs BEFORE the reconcile's BEGIN IMMEDIATE, so no kill or wait ever happens under the write lock.
        // Returns session id -> the ended pid; the in-transaction loop flips exactly those rows (and writes their
        // transcript note), every other row is decided exactly as before.
        //
        // Note: this widens the narrow Storage -> Orchestrator::ProcessSupervisor exception documented at the top
        // of this file (kill_descendant_tree) by one more free function, terminate_recorded_processes, for the same
        // reason -- the guard must be the one every other recorded-process kill uses, never a second copy.
        [[nodiscard]] std::map<std::string, std::int64_t> end_unreachable_startup_orphans(
            Database& db, std::string_view runner_id, const std::vector<std::string>& still_running_session_ids)
        {
            std::map<std::string, std::int64_t> ended;
            auto select = Statement::create(
                db, "SELECT session_id, os_pid FROM agent_session WHERE runner = ? AND status = 'running' AND os_pid IS NOT NULL "
                    "ORDER BY updated_at, session_id");
            if (!select || !select->bind(1, runner_id))
            {
                return ended; // best effort: the reconcile itself reports a database it cannot read
            }
            std::vector<std::pair<std::string, std::int64_t>> candidates;
            while (true)
            {
                auto row = select->step();
                if (!row || !*row)
                {
                    break;
                }
                std::string session_id = select->column_text(0);
                if (std::find(still_running_session_ids.begin(), still_running_session_ids.end(), session_id) ==
                    still_running_session_ids.end())
                {
                    candidates.emplace_back(std::move(session_id), select->column_int64(1));
                }
            }
            for (const auto& [session_id, pid] : candidates)
            {
                const std::string prefix =
                    "reconcile_runner_sessions: runner=" + std::string(runner_id) + " session=" + session_id + " pid=" + std::to_string(pid);
                const auto live = Platform::start_token(pid);
                if (!live)
                {
                    continue; // gone (or unreadable): the loop decides exactly as before
                }
                auto recorded = list_session_processes(db, session_id);
                if (!recorded)
                {
                    write_stop_by_pid_log(prefix + " result=orphan-kept reason=session-process-read-failed message=" + recorded.error().message);
                    continue;
                }
                std::optional<SessionProcessRow> root;
                bool pid_recorded = false;
                for (const auto& process : *recorded)
                {
                    if (process.pid != pid)
                    {
                        continue;
                    }
                    pid_recorded = true;
                    if (static_cast<unsigned long long>(process.start_time) == *live)
                    {
                        root = process;
                    }
                }
                if (!pid_recorded)
                {
                    write_stop_by_pid_log(prefix + " result=orphan-kept reason=no-recorded-start-token");
                    continue;
                }
                if (!root)
                {
                    continue; // start token mismatch = pid reuse: never signalled; the loop logs `pid-reused` and flips
                }
                if (root->parent_pid > 0)
                {
                    if (const auto owner = Platform::start_token(root->parent_pid);
                        owner && *owner <= static_cast<unsigned long long>(root->start_time))
                    {
                        write_stop_by_pid_log(prefix + " result=orphan-kept reason=owner-alive ownerPid=" + std::to_string(root->parent_pid));
                        continue;
                    }
                }
                const auto terminated = Orchestrator::terminate_recorded_processes({Orchestrator::TrackedProcess{
                    .pid = root->pid,
                    .parent_pid = root->parent_pid,
                    .start_time = static_cast<unsigned long long>(root->start_time),
                    .image = root->image,
                    .command_line = root->command_line,
                }});
                const bool gone = (terminated.killed > 0 || terminated.gone > 0) &&
                    Platform::wait_process_gone(pid, static_cast<unsigned long long>(root->start_time), kStartupOrphanGoneBound);
                if (!gone)
                {
                    write_stop_by_pid_log(prefix + " result=orphan-end-failed killed=" + std::to_string(terminated.killed) + " mismatch=" +
                        std::to_string(terminated.mismatch) + " refused=" + std::to_string(terminated.refused) +
                        " (row left running, not resumed)");
                    continue;
                }
                write_stop_by_pid_log(prefix + " result=orphan-ended reason=startup-orphan start=" + std::to_string(root->start_time) +
                    " image=" + root->image);
                ended.emplace(session_id, pid);
            }
            return ended;
        }
    } // namespace

    std::expected<std::vector<std::string>, Error> reconcile_runner_sessions(
        Database& db, std::string_view runner_id, const std::vector<std::string>& still_running_session_ids,
        bool check_local_pid_liveness)
    {
        // The startup-only pre-pass (see end_unreachable_startup_orphans). Outside the
        // transaction below on purpose: it signals processes and waits on them.
        const std::map<std::string, std::int64_t> ended_orphans =
            check_local_pid_liveness ? end_unreachable_startup_orphans(db, runner_id, still_running_session_ids)
                                     : std::map<std::string, std::int64_t>{};

        // Each flip below is its
        // own update_agent_session() UPDATE, previously with no transaction
        // spanning the batch — a crash/BUSY partway through left some of
        // this runner's dead sessions flipped to "exited" and others still
        // "running" forever (nothing else will ever re-check them, since
        // this reconcile pass IS the mechanism that notices a runner's
        // process died). One Transaction covers the read that decides which
        // sessions are "owned and running" through every flip, so either
        // this whole reconcile pass lands or none of it does.
        auto transaction = Transaction::begin(db);
        if (!transaction)
        {
            return std::unexpected(transaction.error());
        }

        // os_pid selected alongside session_id purely so the
        // liveness guard below has something to check -- unused entirely
        // when check_local_pid_liveness is false (every pre-existing caller).
        auto select = Statement::create(
            db,
            "SELECT session_id, os_pid FROM agent_session WHERE runner = ? AND status = 'running' ORDER BY updated_at, session_id");
        if (!select)
        {
            return std::unexpected(select.error());
        }
        if (auto r = select->bind(1, runner_id); !r)
        {
            return std::unexpected(r.error());
        }
        std::vector<std::pair<std::string, std::optional<std::int64_t>>> owned_and_running;
        while (true)
        {
            auto row = select->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                break;
            }
            std::optional<std::int64_t> os_pid;
            if (!select->column_is_null(1))
            {
                os_pid = select->column_int64(1);
            }
            owned_and_running.emplace_back(select->column_text(0), os_pid);
        }

        std::vector<std::string> flipped;
        for (const auto& [session_id, os_pid] : owned_and_running)
        {
            const bool still_running =
                std::find(still_running_session_ids.begin(), still_running_session_ids.end(), session_id) !=
                still_running_session_ids.end();
            if (still_running)
            {
                continue;
            }

            // The startup pre-pass ended this row's own recorded process (pid + start token, proven
            // gone). The pid may still be listed for a moment (a process object some other handle keeps), so the
            // liveness guard below is skipped for it; the row flips (or becomes a sleeper) and the startup resume
            // decides as for any process that died with the old daemon. The note is the row's transcript record.
            const auto ended_orphan = ended_orphans.find(session_id);
            if (ended_orphan != ended_orphans.end() && os_pid == ended_orphan->second)
            {
                const nlohmann::json note{{"type", "kaarne_context_note"}, {"phase", "startup_orphan_ended"},
                    {"text", "ended at startup-reconcile: process pid " + std::to_string(ended_orphan->second) +
                            " was alive after a daemon restart but unreachable (no pipe or handle in the new daemon); ended by pid + "
                            "recorded start token (reason=startup-orphan)"}};
                if (auto appended = append_transcript_event(db, session_id, note.dump() + "\n"); !appended)
                {
                    write_stop_by_pid_log("reconcile_runner_sessions: runner=" + std::string(runner_id) + " session=" + session_id +
                        " transcript-note-failed reason=startup-orphan message=" + appended.error().message);
                }
            }
            // Liveness guard: only ever consulted for the
            // local runner's own dashboard-gated reconcile call (see this
            // function's own header comment in AgentSessionStore.hpp) -- a
            // recorded os_pid that still names a real process on THIS
            // machine means the row is honestly still running, whatever the
            // caller's own still_running_session_ids list says. Conservative
            // by construction: Platform::process_listed reports "listed" on
            // any doubt (a table that cannot be read), so this guard only
            // ever errs on the side of leaving a row running longer, never
            // the reverse. POSIX too (/proc).
            else if (check_local_pid_liveness && os_pid.has_value() && Platform::process_listed(*os_pid))
            {
                // A listed
                // pid is NOT this session's process when session_process
                // recorded that pid for this session with start times that
                // all differ from the live process's own token -- pid reuse.
                // Such a row is flipped like a dead one (and then resumed by
                // the startup resume). Conservative otherwise: no recorded
                // row for the pid, or an unreadable live token, keeps the
                // old "still alive" answer.
                bool pid_reused = false;
                std::string reuse_detail;
                if (auto recorded = list_session_processes(db, session_id); recorded)
                {
                    std::vector<std::int64_t> recorded_starts;
                    for (const auto& process : *recorded)
                    {
                        if (process.pid == *os_pid)
                        {
                            recorded_starts.push_back(process.start_time);
                        }
                    }
                    if (const auto live = Platform::start_token(*os_pid); live && !recorded_starts.empty())
                    {
                        pid_reused = std::none_of(recorded_starts.begin(), recorded_starts.end(),
                            [&](std::int64_t start) { return static_cast<unsigned long long>(start) == *live; });
                        reuse_detail = " recordedStart=" + std::to_string(recorded_starts.back()) + " liveStart=" + std::to_string(*live);
                    }
                }
                if (!pid_reused)
                {
                    write_stop_by_pid_log(
                        "reconcile_runner_sessions: runner=" + std::string(runner_id) + " session=" + session_id +
                        " pid=" + std::to_string(*os_pid) + " result=skipped-pid-alive");
                    continue;
                }
                write_stop_by_pid_log(
                    "reconcile_runner_sessions: runner=" + std::string(runner_id) + " session=" + session_id +
                    " pid=" + std::to_string(*os_pid) + " result=pid-reused" + reuse_detail);
            }

            // It asked to sleep and the daemon went down before
            // the safe point; its note is filed and its process is gone. That is
            // a sleeper, not an exit: never in `flipped`, so the startup resume
            // and the worktree cleanup those ids drive leave it alone.
            auto current = get_agent_session(db, session_id);
            if (!current)
            {
                return std::unexpected(current.error());
            }
            if (current->has_value() && !(*current)->sleep_requested_at.empty())
            {
                auto slept = mark_agent_session_sleeping(db, session_id);
                if (!slept)
                {
                    return std::unexpected(slept.error());
                }
                write_stop_by_pid_log(
                    "reconcile_runner_sessions: runner=" + std::string(runner_id) + " session=" + session_id + " result=sleeping-request-honoured");
                continue;
            }

            if (auto updated = update_agent_session(db, session_id, AgentSessionUpdate{.status = std::string("exited")}); !updated)
            {
                return std::unexpected(updated.error());
            }
            flipped.push_back(session_id);
        }

        if (auto c = transaction->commit(); !c)
        {
            return std::unexpected(c.error());
        }
        return flipped;
    }

    std::expected<void, Error> bump_agent_session_counters(
        Database& db, std::string_view session_id, std::int64_t turn_delta, std::int64_t tool_call_delta,
        const std::vector<std::string>& new_file_paths, std::int64_t synced_through_event_id,
        const std::vector<std::string>& written_file_paths)
    {
        // The existence check
        // must not run BEFORE Transaction::begin — that is a real TOCTOU, since a concurrent delete could remove
        // the session between the check and BEGIN IMMEDIATE, after which
        // this function's writes below would either violate the FK or
        // (worse, if delete_agent_session doesn't hard-fail) silently write
        // against a session that's already gone. BEGIN IMMEDIATE now comes
        // first, so the existence check reads a lock-protected, stable view
        // for the rest of this call.
        //
        // Existence checked FIRST within that transaction, deliberately:
        // agent_session_touched_file.session_id is a real
        // `REFERENCES agent_session(session_id)` FK (PRAGMA foreign_keys=ON,
        // active since v51 — Schema.cpp) — an INSERT for an unknown
        // session_id would fail that constraint outright rather than
        // silently doing nothing, which would turn this function's own
        // "no-op for an unknown session_id" contract (this header's own
        // comment) into a lie the moment `new_file_paths` is non-empty. A
        // plain existence check up front keeps the best-effort behavior
        // honest regardless of which fields a caller happens to pass.
        auto transaction = Transaction::begin(db);
        if (!transaction)
        {
            return std::unexpected(transaction.error());
        }

        auto current = get_agent_session(db, session_id);
        if (!current)
        {
            return std::unexpected(current.error());
        }
        if (!current->has_value())
        {
            return {};
        }

        std::int64_t files_delta = 0;
        for (const auto& file_path : new_file_paths)
        {
            auto insert = Statement::create(
                db, "INSERT INTO agent_session_touched_file (session_id, file_path, written) VALUES (?, ?, 0) ON CONFLICT DO NOTHING");
            if (!insert)
            {
                return std::unexpected(insert.error());
            }
            if (auto r = insert->bind(1, session_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = insert->bind(2, file_path); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = insert->step(); !r)
            {
                return std::unexpected(r.error());
            }

            // changes() tells us whether the INSERT ... ON CONFLICT DO
            // NOTHING just above actually inserted a row (a genuinely new
            // file for this session) or was a silent no-op (already touched,
            // possibly by an earlier bump, possibly by the same duplicate
            // appearing twice in THIS call's own new_file_paths). It reads
            // the connection's own counter (sqlite3_changes) instead of the
            // SQLite-only `SELECT changes()` -- the same number.
            if (db.changes() > 0)
            {
                ++files_delta;
            }
        }

        // The written flag. A row this call (or an earlier one) created from a read
        // stays NULL/0 until a write names it; a write raises it to 1 and nothing lowers it. Separate from the
        // INSERT above so that statement's changes() keeps meaning "a genuinely new path".
        for (const auto& file_path : written_file_paths)
        {
            auto mark = Statement::create(
                db,
                "UPDATE agent_session_touched_file SET written = 1 WHERE session_id = ?1 AND file_path = ?2 AND (written IS NULL OR written = 0)");
            if (!mark)
            {
                return std::unexpected(mark.error());
            }
            if (auto r = mark->bind(1, session_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = mark->bind(2, file_path); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = mark->step(); !r)
            {
                return std::unexpected(r.error());
            }
        }

        auto update = Statement::create(
            db,
            "UPDATE agent_session SET turn_count = turn_count + ?1, tool_call_count = tool_call_count + ?2, "
            "files_touched = files_touched + ?3, counters_synced_event_id = ?4 WHERE session_id = ?5");
        if (!update)
        {
            return std::unexpected(update.error());
        }
        if (auto r = update->bind(1, turn_delta); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = update->bind(2, tool_call_delta); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = update->bind(3, files_delta); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = update->bind(4, synced_through_event_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = update->bind(5, session_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = update->step(); !r)
        {
            return std::unexpected(r.error());
        }

        if (auto r = transaction->commit(); !r)
        {
            return std::unexpected(r.error());
        }
        return {};
    }

    std::expected<std::vector<std::string>, Error> list_agent_session_written_paths(
        Database& db, std::string_view session_id, std::size_t limit)
    {
        auto stmt = Statement::create(
            db, "SELECT file_path FROM agent_session_touched_file WHERE session_id = ?1 AND written = 1 ORDER BY file_path LIMIT ?2");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, session_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(2, static_cast<std::int64_t>(limit)); !r)
        {
            return std::unexpected(r.error());
        }
        std::vector<std::string> out;
        while (true)
        {
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                break;
            }
            out.push_back(stmt->column_text(0));
        }
        return out;
    }

    std::expected<void, Error> set_os_pid(Database& db, std::string_view session_id, std::int64_t pid)
    {
        auto stmt = Statement::create(db, "UPDATE agent_session SET os_pid = ? WHERE session_id = ?");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, pid); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(2, session_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return {};
    }

    std::expected<bool, Error> set_agent_session_host(Database& db, std::string_view session_id, const AgentSessionHost& host)
    {
        // See the header. The token is
        // bound, never formatted into SQL text or an error message.
        auto stmt = Statement::create(db,
            "UPDATE agent_session SET host_pid = ?1, host_start_time = ?2, host_pipe = ?3, host_token = ?4, host_acked_offset = ?5 "
            "WHERE session_id = ?6");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = bind_int_or_null(*stmt, 1, host.host_pid); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_int_or_null(*stmt, 2, host.host_start_time); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_text_or_null(*stmt, 3, host.host_pipe); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_text_or_null(*stmt, 4, host.host_token); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(5, host.host_acked_offset); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(6, session_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return db.changes() > 0;
    }

    std::expected<bool, Error> clear_agent_session_host(Database& db, std::string_view session_id)
    {
        auto stmt = Statement::create(db,
            "UPDATE agent_session SET host_pid = NULL, host_start_time = NULL, host_pipe = NULL, host_token = NULL, "
            "host_acked_offset = NULL WHERE session_id = ?1");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, session_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return db.changes() > 0;
    }

    std::expected<std::optional<AgentSessionHost>, Error> get_agent_session_host(Database& db, std::string_view session_id)
    {
        auto stmt = Statement::create(db,
            "SELECT host_pid, host_start_time, host_pipe, host_token, host_acked_offset FROM agent_session "
            "WHERE session_id = ?1 AND host_pipe IS NOT NULL");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, session_id); !r)
        {
            return std::unexpected(r.error());
        }
        auto row = stmt->step();
        if (!row)
        {
            return std::unexpected(row.error());
        }
        if (!*row)
        {
            return std::optional<AgentSessionHost>{};
        }
        AgentSessionHost host;
        if (!stmt->column_is_null(0))
        {
            host.host_pid = stmt->column_int64(0);
        }
        if (!stmt->column_is_null(1))
        {
            host.host_start_time = stmt->column_int64(1);
        }
        host.host_pipe = stmt->column_text(2);
        if (!stmt->column_is_null(3))
        {
            host.host_token = stmt->column_text(3);
        }
        host.host_acked_offset = stmt->column_is_null(4) ? 0 : stmt->column_int64(4);
        return std::optional<AgentSessionHost>{std::move(host)};
    }

    std::expected<std::vector<AgentSessionHostIdentity>, Error> list_agent_session_host_identities(Database& db)
    {
        // See the header. host_token is deliberately not selected.
        auto stmt = Statement::create(db,
            "SELECT session_id, status, host_pid, host_start_time FROM agent_session WHERE host_pid IS NOT NULL ORDER BY session_id");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        std::vector<AgentSessionHostIdentity> rows;
        while (true)
        {
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                break;
            }
            AgentSessionHostIdentity entry;
            entry.session_id = stmt->column_text(0);
            entry.status = stmt->column_text(1);
            entry.host_pid = stmt->column_int64(2);
            if (!stmt->column_is_null(3))
            {
                entry.host_start_time = stmt->column_int64(3);
            }
            rows.push_back(std::move(entry));
        }
        return rows;
    }

    std::expected<std::vector<RunningHostSession>, Error> list_running_host_sessions(Database& db, std::string_view runner_id)
    {
        // See the header.
        auto stmt = Statement::create(db,
            "SELECT session_id, host_pid, host_start_time, host_pipe, host_token, host_acked_offset, os_pid FROM agent_session "
            "WHERE runner = ?1 AND status = 'running' AND host_pipe IS NOT NULL AND host_pid IS NOT NULL ORDER BY updated_at, session_id");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, runner_id); !r)
        {
            return std::unexpected(r.error());
        }
        std::vector<RunningHostSession> rows;
        while (true)
        {
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                break;
            }
            RunningHostSession entry;
            entry.session_id = stmt->column_text(0);
            entry.host.host_pid = stmt->column_int64(1);
            if (!stmt->column_is_null(2))
            {
                entry.host.host_start_time = stmt->column_int64(2);
            }
            entry.host.host_pipe = stmt->column_text(3);
            if (!stmt->column_is_null(4))
            {
                entry.host.host_token = stmt->column_text(4);
            }
            entry.host.host_acked_offset = stmt->column_is_null(5) ? 0 : stmt->column_int64(5);
            if (!stmt->column_is_null(6))
            {
                entry.os_pid = stmt->column_int64(6);
            }
            rows.push_back(std::move(entry));
        }
        return rows;
    }

    std::expected<bool, Error> set_agent_session_host_token(
        Database& db, std::string_view session_id, std::string_view host_pipe, std::string_view host_token)
    {
        // The token is bound, never formatted into SQL text or an error message.
        auto stmt = Statement::create(db, "UPDATE agent_session SET host_token = ?1 WHERE session_id = ?2 AND host_pipe = ?3");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, host_token); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(2, session_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(3, host_pipe); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return db.changes() > 0;
    }

    std::expected<bool, Error> advance_agent_session_host_offset(
        Database& db, std::string_view session_id, std::string_view host_pipe, std::int64_t offset)
    {
        // See the header: forward only, and only for the host that produced the bytes.
        auto stmt = Statement::create(db,
            "UPDATE agent_session SET host_acked_offset = ?1 WHERE session_id = ?2 AND host_pipe = ?3 "
            "AND (host_acked_offset IS NULL OR host_acked_offset < ?1)");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, offset); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(2, session_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(3, host_pipe); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return db.changes() > 0;
    }

    std::expected<void, Error> set_session_reported(Database& db, std::string_view session_id, std::string_view outcome)
    {
        // report_seq = report_seq
        // + 1 on every call, including a repeat report from the same
        // session — never rejected as a duplicate (no such check exists
        // anywhere on this path, verified) — see that column's own
        // Schema.cpp comment for why `wait`'s default `until="report"` now
        // compares against this instead of reported_at alone.
        auto stmt = Statement::create(
            db,
            "UPDATE agent_session SET reported_at = {NOW}, report_outcome = ?, report_seq = report_seq + 1 "
            "WHERE session_id = ?");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, outcome); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(2, session_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return {};
    }

    void set_stop_by_pid_before_terminate_hook_for_testing(StopByPidBeforeTerminateHook hook)
    {
        const std::lock_guard lock(stop_by_pid_before_terminate_hook_mutex());
        stop_by_pid_before_terminate_hook() = std::move(hook);
    }

    std::expected<void, Error> stop_by_pid(Database& db, std::string_view session_id, std::string_view expected_image_path)
    {
        auto session = get_agent_session(db, session_id);
        if (!session)
        {
            return std::unexpected(session.error());
        }
        if (!session->has_value())
        {
            return std::unexpected(Error{.code = 0, .message = "stop_by_pid: no such session `" + std::string(session_id) + "`"});
        }
        const AgentSessionRow& row = session->value();

        if (row.status != "running")
        {
            return std::unexpected(Error{
                .code = 0,
                .message = "stop_by_pid: session `" + std::string(session_id) + "` is already " + row.status + " -- nothing to stop"});
        }
        if (!row.os_pid)
        {
            return std::unexpected(
                Error{.code = 0, .message = "stop_by_pid: session `" + std::string(session_id) + "` has no os_pid recorded"});
        }
        const std::int64_t pid = *row.os_pid;

        // The OS half is Platform::ProcessHandle. On Windows it is exactly the old
        // OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_TERMINATE | SYNCHRONIZE) handle
        // (SYNCHRONIZE so the bounded waits below can really wait), QueryFullProcessImageNameW,
        // TerminateProcess -- same order, same log lines, same error texts. On POSIX it is a pidfd plus the /proc
        // start token read right after it. Every check and the terminate act on that one pinned object.
        auto opened = Platform::ProcessHandle::open_for_stop(pid);
        if (!opened)
        {
            const long long open_error = opened.error().os_error;

            // "no such process" (ERROR_INVALID_PARAMETER / ESRCH) means `pid` names
            // nothing right now -- nothing to mis-kill or misidentify. Confirmed with a process-table walk
            // (Platform::process_listed, never "gone" on a failed walk) before it is treated as the same
            // "already exited" outcome the branches below use.
            if (opened.error().no_such_process && !Platform::process_listed(pid))
            {
                write_stop_by_pid_log(
                    "stop_by_pid: session=" + std::string(session_id) + " pid=" + std::to_string(pid) +
                    " image=<unavailable> result=already-exited-image-unavailable open-error=" +
                    std::to_string(open_error));
                return update_agent_session(db, session_id, AgentSessionUpdate{.status = std::string("killed")});
            }

            write_stop_by_pid_log(
                "stop_by_pid: session=" + std::string(session_id) + " pid=" + std::to_string(pid) +
                " image=<unavailable> result=refused-open-process-failed error=" + std::to_string(open_error));
            return std::unexpected(Error{
                .code = 0,
                .message = "stop_by_pid: " + std::string(Platform::ProcessHandle::open_api_name()) + " failed for pid " +
                           std::to_string(pid) + " (session `" + std::string(session_id) + "`), error " + std::to_string(open_error) +
                           " -- refusing to act without confirming process identity"});
        }
        Platform::ProcessHandle& process = *opened;

        const auto image = process.image_path();
        if (!image)
        {
            const long long query_error = image.error().os_error;

            // The image query fails on a process that fully exited a moment ago (Windows
            // ERROR_GEN_FAILURE). Two independent "already exited" signals on
            // the SAME pinned object (exit code, then a zero wait; POSIX: the pidfd) -- if either says exited
            // there is nothing left to misidentify or kill. A process still alive is refused: its identity
            // cannot be confirmed.
            if (const auto confirmed_by = process.exited_confirmed_by())
            {
                write_stop_by_pid_log(
                    "stop_by_pid: session=" + std::string(session_id) + " pid=" + std::to_string(pid) +
                    " image=<unavailable> result=already-exited-image-unavailable query-error=" +
                    std::to_string(query_error) + " confirmed-by=" + *confirmed_by);
                return update_agent_session(db, session_id, AgentSessionUpdate{.status = std::string("killed")});
            }

            write_stop_by_pid_log(
                "stop_by_pid: session=" + std::string(session_id) + " pid=" + std::to_string(pid) +
                " image=<unavailable> result=refused-query-image-failed error=" + std::to_string(query_error));
            return std::unexpected(Error{
                .code = 0,
                .message = "stop_by_pid: " + std::string(Platform::ProcessHandle::image_api_name()) + " failed for pid " +
                           std::to_string(pid) + " (session `" + std::string(session_id) + "`), error " + std::to_string(query_error)});
        }
        const std::string& actual_image_utf8 = *image;

        // This IS the pid-reuse guard (see this function's own header
        // comment in AgentSessionStore.hpp): the row's os_pid alone is
        // never trusted to still name the process it was recorded for —
        // only a live, freshly-queried image-path match earns the
        // terminate below.
        if (!Platform::same_image_path(actual_image_utf8, std::string(expected_image_path)))
        {
            write_stop_by_pid_log(
                "stop_by_pid: session=" + std::string(session_id) + " pid=" + std::to_string(pid) + " image=" + actual_image_utf8 +
                " result=refused-image-mismatch expected=" + std::string(expected_image_path));
            return std::unexpected(Error{
                .code = 0,
                .message = "stop_by_pid: refusing to kill pid " + std::to_string(pid) + " (session `" + std::string(session_id) +
                           "`) -- image path mismatch: expected `" + std::string(expected_image_path) + "`, actual `" +
                           actual_image_utf8 + "` (pid-reuse guard)"});
        }

        // Off Windows the rule for a kill by a recorded pid is pid + start token +
        // exe -- an image match alone (two `claude` processes share one) is not an identity. The
        // token is the one the drain tick recorded for this session's own process (session_process); without
        // one the stop is refused, never guessed. (Windows keeps its long-standing image-only guard here.)
        if (std::string_view(Platform::platform_name()) != "windows")
        {
            // A pid can carry more than one recorded token (rows are insert-once per (pid, start_time), and a
            // pid may have been reused by the session's own tree); the live one must equal one of them.
            bool any_recorded = false;
            bool matches = false;
            const auto live_token = process.start_token();
            if (auto recorded = list_session_processes(db, session_id); recorded)
            {
                for (const auto& tracked : *recorded)
                {
                    if (tracked.pid == pid && tracked.start_time != 0)
                    {
                        any_recorded = true;
                        matches = matches || (live_token && static_cast<unsigned long long>(tracked.start_time) == *live_token);
                    }
                }
            }
            if (!matches)
            {
                const std::string reason = !any_recorded ? "refused-no-recorded-start-token" : "refused-start-token-mismatch";
                write_stop_by_pid_log(
                    "stop_by_pid: session=" + std::string(session_id) + " pid=" + std::to_string(pid) + " image=" + actual_image_utf8 +
                    " result=" + reason);
                return std::unexpected(Error{
                    .code = 0,
                    .message = "stop_by_pid: refusing to kill pid " + std::to_string(pid) + " (session `" + std::string(session_id) +
                               "`) -- " + (!any_recorded ? std::string("no start token recorded for it (session_process)")
                                                            : std::string("its start token does not match the recorded one")) +
                               " (pid-reuse guard)"});
            }
        }

        // Descendants FIRST, exactly like AgentProcess::kill()'s own
        // header comment explains (ProcessSupervisor.cpp): this recorded pid
        // is very often a shell whose real target is a grandchild that can
        // hold a duplicate of this session's stdout pipe write end open even
        // after the pid below is gone. Best-effort, same tolerance as every
        // other step in this function.
        //
        // Passes the pinned process (Windows: this function's own
        // already-open, already-image-verified HANDLE; POSIX: null, the start
        // token anchors it) as kill_descendant_tree's root-identity anchor.
        // The handle stays open until both calls below have run.
        kaarne::Orchestrator::kill_descendant_tree(
            pid, /*settle_budget=*/std::chrono::milliseconds(0), /*deadline=*/std::chrono::milliseconds(15000),
            /*skip_settle_if_confirmed_clean_immediately=*/false, process.kill_tree_anchor());

        run_stop_by_pid_before_terminate_hook(pid); // test seam only; unset in production
        const auto terminated = process.terminate();
        // Bounded, not infinite — 5000 ms. A terminate refused
        // with ACCESS_DENIED (POSIX: EPERM/ESRCH) counts as done ONLY if a bounded wait confirms the process has
        // actually exited — never mask a denial on a process that is still alive.
        bool exited_after_access_denied = false;
        auto wait_result = Platform::ProcessHandle::WaitResult::failed;
        if (terminated.ok)
        {
            wait_result = process.wait_exit(std::chrono::milliseconds(5000));
        }
        else if (terminated.access_denied)
        {
            wait_result = process.wait_exit(std::chrono::milliseconds(5000));
            exited_after_access_denied = (wait_result == Platform::ProcessHandle::WaitResult::exited);
        }

        // A bounded settle window AFTER terminating
        // `pid` keeps re-snapshotting and killing whatever shows up late (a
        // grandchild `pid` had not spawned yet under real CPU pressure),
        // capped so a descendant that never comes costs nothing extra. Same
        // pinned anchor as the pre-pass above.
        kaarne::Orchestrator::kill_descendant_tree(
            pid, std::chrono::milliseconds(3000), /*deadline=*/std::chrono::milliseconds(15000),
            /*skip_settle_if_confirmed_clean_immediately=*/false, process.kill_tree_anchor());

        if (!terminated.ok && !exited_after_access_denied)
        {
            write_stop_by_pid_log(
                "stop_by_pid: session=" + std::string(session_id) + " pid=" + std::to_string(pid) + " image=" + actual_image_utf8 +
                " result=terminate-failed error=" + std::to_string(terminated.os_error));
            return std::unexpected(Error{
                .code = 0,
                .message = "stop_by_pid: " + std::string(Platform::ProcessHandle::terminate_api_name()) + " failed for pid " +
                           std::to_string(pid) + " (session `" + std::string(session_id) + "`), error " +
                           std::to_string(terminated.os_error)});
        }

        write_stop_by_pid_log(
            "stop_by_pid: session=" + std::string(session_id) + " pid=" + std::to_string(pid) + " image=" + actual_image_utf8 +
            " result=" + (terminated.ok ? (wait_result == Platform::ProcessHandle::WaitResult::exited ? "killed" : "killed-wait-timeout")
                                        : "killed-access-denied-confirmed-exited"));

        return update_agent_session(db, session_id, AgentSessionUpdate{.status = std::string("killed")});
    }

    namespace
    {
        // Through the session's own launch
        // binding (or, for a pre-v98 row, the frozen legacy_role_alias) --
        // never the live profile by name. The context mode/threshold are
        // variant (V) fields, the observer bit a policy capability (same bit
        // position as the old flag).
        constexpr std::string_view kRotationCandidateSelect =
            "SELECT s.session_id, s.workspace_id, s.role, s.usage_context_tokens, s.report_seq, vr.context_mode, "
            "vr.context_threshold_tokens, pr.capability_bits "
            "FROM agent_session s "
            "LEFT JOIN legacy_role_alias a ON s.policy_id IS NULL AND a.workspace_id = s.workspace_id AND a.label = s.role "
            "JOIN execution_variant_revision vr ON vr.variant_id = COALESCE(s.variant_id, a.variant_id) "
            "AND vr.revision = COALESCE(s.variant_revision, a.variant_revision) "
            "JOIN role_policy_revision pr ON pr.policy_id = COALESCE(s.policy_id, a.policy_id) "
            "AND pr.revision = COALESCE(s.policy_revision, a.policy_revision) "
            "WHERE s.status = 'running' AND s.sleep_requested_at IS NULL AND s.role IS NOT NULL AND s.role <> '' ";

        [[nodiscard]] std::expected<std::vector<ContextRotationCandidate>, Error> query_rotation_candidates(
            Database& db, std::string_view condition)
        {
            auto stmt = Statement::create(db, std::string(kRotationCandidateSelect) + std::string(condition) +
                    " ORDER BY s.usage_context_tokens DESC, s.session_id");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            std::vector<ContextRotationCandidate> out;
            for (;;)
            {
                auto row = stmt->step();
                if (!row)
                {
                    return std::unexpected(row.error());
                }
                if (!*row)
                {
                    break;
                }
                out.push_back(ContextRotationCandidate{
                    .session_id = stmt->column_text(0),
                    .workspace_id = stmt->column_int64(1),
                    .role = stmt->column_text(2),
                    .context_tokens = stmt->column_int64(3),
                    .report_seq = stmt->column_int64(4),
                    .context_mode = stmt->column_text(5),
                    .context_threshold_tokens = stmt->column_int64(6),
                    .capability_flags = stmt->column_int64(7),
                });
            }
            return out;
        }
    } // namespace

    std::expected<std::vector<ContextRotationCandidate>, Error> list_context_rotation_candidates(Database& db)
    {
        return query_rotation_candidates(db, "AND vr.context_mode <> 'off' AND s.usage_context_tokens > vr.context_threshold_tokens");
    }

    std::expected<std::vector<ContextRotationCandidate>, Error> list_manual_rotation_candidates(Database& db)
    {
        return query_rotation_candidates(db, "AND s.rotation_state IN ('manual_requested', 'manual_deferred')");
    }

    std::expected<std::vector<std::string>, Error> reparent_running_children(
        Database& db, std::string_view from_session_id, std::string_view to_session_id)
    {
        if (from_session_id.empty() || to_session_id.empty() || from_session_id == to_session_id)
        {
            return std::unexpected(Error{.code = 0, .message = "reparent_running_children: two distinct, non-empty session ids required"});
        }
        auto select = Statement::create(
            db,
            "SELECT l.target_id FROM work_link l JOIN agent_session c ON c.session_id = l.target_id "
            "WHERE l.owner_kind = 'session' AND l.owner_id = ?1 AND l.target_kind = 'session' AND l.relation = 'spawned_by' "
            "AND c.status IN ('running', 'sleeping') ORDER BY l.target_id");
        if (!select)
        {
            return std::unexpected(select.error());
        }
        if (auto r = select->bind(1, from_session_id); !r)
        {
            return std::unexpected(r.error());
        }
        std::vector<std::string> moved;
        for (;;)
        {
            auto row = select->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                break;
            }
            moved.push_back(select->column_text(0));
        }
        for (const auto& child : moved)
        {
            auto update = Statement::create(
                db,
                "UPDATE work_link SET owner_id = ?2 WHERE owner_kind = 'session' AND owner_id = ?1 AND target_kind = 'session' "
                "AND target_id = ?3 AND relation = 'spawned_by'");
            if (!update)
            {
                return std::unexpected(update.error());
            }
            if (auto r = update->bind(1, from_session_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = update->bind(2, to_session_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = update->bind(3, std::string_view(child)); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = update->step(); !r)
            {
                return std::unexpected(r.error());
            }
        }
        return moved;
    }

    namespace
    {
        [[nodiscard]] std::expected<int, Error> count_one(Statement& stmt)
        {
            auto row = stmt.step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            return *row ? static_cast<int>(stmt.column_int64(0)) : 0;
        }
    } // namespace

    namespace
    {
        // The excluded ids as one ",a,b," list for
        // {POSITION(list, ',' || id || ',')} = 0 -- one bind, any length,
        // portable. Session ids never contain a comma (a stray one is dropped
        // rather than widening the match). No ids -> "" so POSITION is 0 for
        // every row (nothing excluded).
        [[nodiscard]] std::string excluded_id_list(const std::vector<std::string>& ids)
        {
            std::string list;
            for (const auto& id : ids)
            {
                if (id.empty() || id.find(',') != std::string::npos)
                {
                    continue;
                }
                list += (list.empty() ? "," : "") + id + ",";
            }
            return list;
        }
    } // namespace

    std::expected<int, Error> count_running_agent_sessions(Database& db, const std::vector<std::string>& excluded_session_ids)
    {
        auto stmt = Statement::create(
            db,
            "SELECT COUNT(*) FROM agent_session WHERE status = 'running' "
            "AND {POSITION(?1, ',' || session_id || ',')} = 0");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, excluded_id_list(excluded_session_ids)); !r)
        {
            return std::unexpected(r.error());
        }
        return count_one(*stmt);
    }

    std::expected<int, Error> count_running_children(
        Database& db, std::string_view parent_session_id, const std::vector<std::string>& excluded_session_ids)
    {
        auto stmt = Statement::create(
            db,
            "SELECT COUNT(*) FROM work_link l JOIN agent_session c ON c.session_id = l.target_id "
            "WHERE l.owner_kind = 'session' AND l.owner_id = ?1 AND l.target_kind = 'session' AND l.relation = 'spawned_by' "
            "AND c.status = 'running' AND {POSITION(?2, ',' || c.session_id || ',')} = 0");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, parent_session_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(2, excluded_id_list(excluded_session_ids)); !r)
        {
            return std::unexpected(r.error());
        }
        return count_one(*stmt);
    }

    std::expected<std::vector<RunningSessionIdentity>, Error> list_running_local_session_identities(Database& db)
    {
        // One result row per (session, recorded root token); a session with no
        // matching session_process row comes back once with a NULL token.
        auto stmt = Statement::create(
            db,
            "SELECT a.session_id, a.os_pid, a.host_pid, a.host_start_time, p.start_time "
            "FROM agent_session a LEFT JOIN session_process p ON p.session_id = a.session_id AND p.pid = a.os_pid "
            "WHERE a.status = 'running' AND (a.runner IS NULL OR a.runner = '' OR a.runner = 'local') "
            "ORDER BY a.session_id, p.start_time");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        std::vector<RunningSessionIdentity> out;
        while (true)
        {
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                break;
            }
            std::string session_id = stmt->column_text(0);
            if (out.empty() || out.back().session_id != session_id)
            {
                RunningSessionIdentity identity;
                identity.session_id = std::move(session_id);
                if (!stmt->column_is_null(1))
                {
                    identity.os_pid = stmt->column_int64(1);
                }
                if (!stmt->column_is_null(2) && !stmt->column_is_null(3))
                {
                    identity.host_pid = stmt->column_int64(2);
                    identity.host_start_time = stmt->column_int64(3);
                }
                out.push_back(std::move(identity));
            }
            if (!stmt->column_is_null(4))
            {
                out.back().os_pid_start_tokens.push_back(stmt->column_int64(4));
            }
        }
        return out;
    }

    namespace
    {
        constexpr std::string_view kLaunchSlotPrefix = "launch_slot:";

        // "launch_slot:<parent>:" -- the per-parent reservation prefix; "-"
        // stands in for "no parent" (the operator), which never matches a
        // real session id.
        [[nodiscard]] std::string launch_slot_parent_prefix(const std::optional<std::string>& parent_session_id)
        {
            return std::string(kLaunchSlotPrefix) + (parent_session_id ? *parent_session_id : std::string("-")) + ":";
        }

        // Live (unexpired) reservations whose key starts with `prefix`.
        // substr() rather than LIKE: a session id containing '_' must not
        // act as a wildcard.
        [[nodiscard]] std::expected<int, Error> count_live_reservations(Database& db, std::string_view prefix)
        {
            auto stmt = Statement::create(
                db,
                "SELECT COUNT(*) FROM kaarne_meta WHERE substr(key, 1, length(?1)) = ?1 "
                "AND CAST(value AS INTEGER) >= CAST({EPOCH('now')} AS INTEGER) - ?2");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, prefix); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = stmt->bind(2, static_cast<std::int64_t>(kLaunchSlotTtlSeconds)); !r)
            {
                return std::unexpected(r.error());
            }
            return count_one(*stmt);
        }
    } // namespace

    std::expected<int, Error> count_launch_reservations(Database& db, const std::optional<std::string>& parent_session_id)
    {
        return count_live_reservations(db, parent_session_id ? launch_slot_parent_prefix(parent_session_id) : std::string(kLaunchSlotPrefix));
    }

    std::expected<LaunchSlotOutcome, Error> reserve_launch_slot(
        Database& db, const std::optional<std::string>& parent_session_id, int max_running_sessions, int max_children_per_parent,
        const std::vector<std::string>& excluded_session_ids)
    {
        // The conditional INSERT below is atomic only under SQLite's one write lock. Under
        // Postgres READ COMMITTED two of them see the same counts and both insert, so there it runs in a
        // transaction behind the reservers' lock. SQLite runs exactly as before, with no transaction.
        std::optional<Transaction> own;
        if (db.dialect() != Dialect::Sqlite)
        {
            if (!db.in_transaction())
            {
                auto begun = Transaction::begin(db);
                if (!begun)
                {
                    return std::unexpected(begun.error());
                }
                own.emplace(std::move(*begun));
            }
            if (auto locked = db.connection().lock_in_transaction(kLaunchSlotPrefix); !locked)
            {
                return std::unexpected(locked.error());
            }
        }

        // Housekeeping: a reservation whose launch died with its process.
        {
            auto sweep = Statement::create(
                db,
                "DELETE FROM kaarne_meta WHERE substr(key, 1, length(?1)) = ?1 "
                "AND CAST(value AS INTEGER) < CAST({EPOCH('now')} AS INTEGER) - ?2");
            if (!sweep)
            {
                return std::unexpected(sweep.error());
            }
            if (auto r = sweep->bind(1, kLaunchSlotPrefix); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = sweep->bind(2, static_cast<std::int64_t>(kLaunchSlotTtlSeconds)); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto stepped = sweep->step(); !stepped)
            {
                return std::unexpected(stepped.error());
            }
        }

        LaunchSlotOutcome outcome;
        const std::string parent_prefix = launch_slot_parent_prefix(parent_session_id);
        {
            auto running = count_running_agent_sessions(db, excluded_session_ids);
            if (!running)
            {
                return std::unexpected(running.error());
            }
            outcome.running = *running;
            auto launching = count_live_reservations(db, kLaunchSlotPrefix);
            if (!launching)
            {
                return std::unexpected(launching.error());
            }
            outcome.launching = *launching;
            if (parent_session_id)
            {
                auto children = count_running_children(db, *parent_session_id, excluded_session_ids);
                if (!children)
                {
                    return std::unexpected(children.error());
                }
                outcome.running_children = *children;
                auto launching_children = count_live_reservations(db, parent_prefix);
                if (!launching_children)
                {
                    return std::unexpected(launching_children.error());
                }
                outcome.launching_children = *launching_children;
            }
        }

        std::string key;
        {
            auto random = Statement::create(db, "SELECT {NEWID()}");
            if (!random)
            {
                return std::unexpected(random.error());
            }
            auto row = random->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            key = parent_prefix + random->column_text(0);
        }

        // The decision itself: ONE statement, so another process's reserve
        // or row insert can never interleave between its count and its write.
        auto insert = Statement::create(
            db,
            "INSERT INTO kaarne_meta (key, value) "
            "SELECT ?1, CAST({EPOCH('now')} AS TEXT) "
            "WHERE (SELECT COUNT(*) FROM agent_session WHERE status = 'running' "
            "       AND {POSITION(?8, ',' || session_id || ',')} = 0) "
            "    + (SELECT COUNT(*) FROM kaarne_meta WHERE substr(key, 1, length(?2)) = ?2 "
            "       AND CAST(value AS INTEGER) >= CAST({EPOCH('now')} AS INTEGER) - ?3) < ?4 "
            "AND (?5 = '' OR "
            "     (SELECT COUNT(*) FROM work_link l JOIN agent_session c ON c.session_id = l.target_id "
            "       WHERE l.owner_kind = 'session' AND l.owner_id = ?5 AND l.target_kind = 'session' "
            "       AND l.relation = 'spawned_by' AND c.status = 'running' "
            "       AND {POSITION(?8, ',' || c.session_id || ',')} = 0) "
            "   + (SELECT COUNT(*) FROM kaarne_meta WHERE substr(key, 1, length(?6)) = ?6 "
            "       AND CAST(value AS INTEGER) >= CAST({EPOCH('now')} AS INTEGER) - ?3) < ?7)");
        if (!insert)
        {
            return std::unexpected(insert.error());
        }
        const std::string parent_id = parent_session_id ? *parent_session_id : std::string();
        if (auto r = insert->bind(1, key); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(2, kLaunchSlotPrefix); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(3, static_cast<std::int64_t>(kLaunchSlotTtlSeconds)); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(4, static_cast<std::int64_t>(max_running_sessions)); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(5, parent_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(6, parent_prefix); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(7, static_cast<std::int64_t>(max_children_per_parent)); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(8, excluded_id_list(excluded_session_ids)); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto stepped = insert->step(); !stepped)
        {
            return std::unexpected(stepped.error());
        }
        if (db.changes() > 0)
        {
            outcome.reservation_key = std::move(key);
        }
        if (own)
        {
            if (auto committed = own->commit(); !committed)
            {
                return std::unexpected(committed.error());
            }
        }
        return outcome;
    }

    std::expected<void, Error> release_launch_slot(Database& db, std::string_view reservation_key)
    {
        auto stmt = Statement::create(db, "DELETE FROM kaarne_meta WHERE key = ?1");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, reservation_key); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto stepped = stmt->step(); !stepped)
        {
            return std::unexpected(stepped.error());
        }
        return {};
    }

    // ---- chart node counts ----------------------
    namespace
    {
        constexpr std::string_view kOrgSlotPrefix = "org_slot:";

        // One query's count of live rows: how many, how many of those asleep,
        // and how many on the request's variant.
        struct LiveCount
        {
            int live = 0;
            int sleeping = 0;
            int on_variant = 0;
        };

        // "org_slot:<chart>:<node>:<variant|->:<parent|->:<random>". None of the
        // segments can hold a ':' (a chart node id is [A-Za-z0-9_-], the others
        // are ids this database minted), so a plain split reads them back.
        struct OrgSlotKey
        {
            std::string chart;
            std::string node;
            std::string variant;
            std::string parent;
        };

        [[nodiscard]] std::optional<OrgSlotKey> parse_org_slot_key(std::string_view key)
        {
            if (!key.starts_with(kOrgSlotPrefix))
            {
                return std::nullopt;
            }
            key.remove_prefix(kOrgSlotPrefix.size());
            std::array<std::string, 5> parts;
            for (std::size_t i = 0; i < parts.size(); ++i)
            {
                const auto colon = key.find(':');
                if ((colon == std::string_view::npos) != (i + 1 == parts.size()))
                {
                    return std::nullopt;
                }
                parts[i] = std::string(key.substr(0, colon));
                key = colon == std::string_view::npos ? std::string_view{} : key.substr(colon + 1);
            }
            return OrgSlotKey{std::move(parts[0]), std::move(parts[1]), std::move(parts[2]), std::move(parts[3])};
        }

        [[nodiscard]] std::expected<LiveCount, Error> read_live_count(Statement& stmt)
        {
            auto row = stmt.step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            LiveCount count;
            if (*row)
            {
                count.live = static_cast<int>(stmt.column_int64(0));
                count.sleeping = static_cast<int>(stmt.column_int64(1));
                count.on_variant = static_cast<int>(stmt.column_int64(2));
            }
            return count;
        }

        constexpr std::string_view kLiveCountColumns =
            "SELECT COUNT(*), COALESCE(SUM(CASE WHEN s.status = 'sleeping' THEN 1 ELSE 0 END), 0), "
            "COALESCE(SUM(CASE WHEN s.variant_id = ?1 THEN 1 ELSE 0 END), 0) ";
        constexpr std::string_view kLiveRowFilter = "s.status IN ('running', 'sleeping') AND {POSITION(?2, ',' || s.session_id || ',')} = 0 ";
    } // namespace

    std::expected<OrgNodeCounts, Error> count_org_node_sessions(Database& db, const OrgNodeSlotRequest& request)
    {
        OrgNodeCounts counts;
        const std::string excluded = excluded_id_list(request.excluded_session_ids);
        const std::string parent = request.parent_session_id.value_or(std::string());
        const auto bind_common = [&](Statement& stmt) -> std::expected<void, Error> {
            if (auto r = stmt.bind(1, std::string_view(request.variant_id)); !r)
            {
                return r;
            }
            return stmt.bind(2, std::string_view(excluded));
        };

        // Reservations BEFORE rows. A launch commits its row, then deletes its
        // reservation. Without one snapshot across these statements (Postgres READ COMMITTED),
        // rows-then-reservations can see neither; this order can only see both, which errs
        // toward refusing. Inside SQLite's write transaction the order changes nothing.
        {
            auto keys = Statement::create(db,
                "SELECT key FROM kaarne_meta WHERE substr(key, 1, length(?1)) = ?1 AND CAST(value AS INTEGER) >= CAST({EPOCH('now')} AS INTEGER) - ?2");
            if (!keys)
            {
                return std::unexpected(keys.error());
            }
            if (auto r = keys->bind(1, kOrgSlotPrefix); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = keys->bind(2, static_cast<std::int64_t>(kLaunchSlotTtlSeconds)); !r)
            {
                return std::unexpected(r.error());
            }
            const std::string chart = std::to_string(request.chart_id);
            while (true)
            {
                auto row = keys->step();
                if (!row)
                {
                    return std::unexpected(row.error());
                }
                if (!*row)
                {
                    break;
                }
                const auto key = parse_org_slot_key(keys->column_text(0));
                if (!key)
                {
                    continue;
                }
                const bool same_parent = request.parent_session_id && key->parent == parent;
                if (same_parent)
                {
                    ++counts.parent_children_launching;
                }
                if (key->chart != chart || key->node != request.node)
                {
                    continue;
                }
                ++counts.launching;
                if (!request.variant_id.empty() && key->variant == request.variant_id)
                {
                    ++counts.variant_launching;
                }
                if (same_parent)
                {
                    ++counts.under_parent_launching;
                }
            }
        }

        {
            auto stmt = Statement::create(db,
                std::string(kLiveCountColumns) + "FROM agent_session s WHERE s.org_chart_id = ?3 AND s.org_node = ?4 AND " + std::string(kLiveRowFilter));
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = bind_common(*stmt); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = stmt->bind(3, request.chart_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = stmt->bind(4, std::string_view(request.node)); !r)
            {
                return std::unexpected(r.error());
            }
            auto count = read_live_count(*stmt);
            if (!count)
            {
                return std::unexpected(count.error());
            }
            counts.live = count->live;
            counts.sleeping = count->sleeping;
            counts.variant_live = request.variant_id.empty() ? 0 : count->on_variant;
        }

        if (request.parent_session_id)
        {
            {
                auto stmt = Statement::create(db,
                    std::string(kLiveCountColumns) +
                        "FROM work_link l JOIN agent_session s ON s.session_id = l.target_id "
                        "WHERE l.owner_kind = 'session' AND l.owner_id = ?3 AND l.target_kind = 'session' AND l.relation = 'spawned_by' "
                        "AND s.org_chart_id = ?4 AND s.org_node = ?5 AND " +
                        std::string(kLiveRowFilter));
                if (!stmt)
                {
                    return std::unexpected(stmt.error());
                }
                if (auto r = bind_common(*stmt); !r)
                {
                    return std::unexpected(r.error());
                }
                if (auto r = stmt->bind(3, std::string_view(parent)); !r)
                {
                    return std::unexpected(r.error());
                }
                if (auto r = stmt->bind(4, request.chart_id); !r)
                {
                    return std::unexpected(r.error());
                }
                if (auto r = stmt->bind(5, std::string_view(request.node)); !r)
                {
                    return std::unexpected(r.error());
                }
                auto count = read_live_count(*stmt);
                if (!count)
                {
                    return std::unexpected(count.error());
                }
                counts.under_parent_live = count->live;
                counts.under_parent_sleeping = count->sleeping;
            }
            {
                auto stmt = Statement::create(db,
                    std::string(kLiveCountColumns) +
                        "FROM work_link l JOIN agent_session s ON s.session_id = l.target_id "
                        "WHERE l.owner_kind = 'session' AND l.owner_id = ?3 AND l.target_kind = 'session' AND l.relation = 'spawned_by' AND " +
                        std::string(kLiveRowFilter));
                if (!stmt)
                {
                    return std::unexpected(stmt.error());
                }
                if (auto r = bind_common(*stmt); !r)
                {
                    return std::unexpected(r.error());
                }
                if (auto r = stmt->bind(3, std::string_view(parent)); !r)
                {
                    return std::unexpected(r.error());
                }
                auto count = read_live_count(*stmt);
                if (!count)
                {
                    return std::unexpected(count.error());
                }
                counts.parent_children_live = count->live;
                counts.parent_children_sleeping = count->sleeping;
            }
        }

        // live rows with no chart binding, started before the chart
        // appeared (or by a path that never bound them). The caller's predicate says whether one sits
        // on this node; the parent's node is read only when that parent is bound to THIS chart.
        if (request.workspace_id && request.counts_unbound_here)
        {
            auto stmt = Statement::create(db,
                "SELECT s.session_id, COALESCE(rp.policy_key, ''), COALESCE(s.variant_id, ''), s.status, COALESCE(l.owner_id, ''), "
                "CASE WHEN p.org_chart_id = ?3 THEN COALESCE(p.org_node, '') ELSE '' END, "
                "CASE WHEN s.variant_id = ?1 THEN 1 ELSE 0 END "
                "FROM agent_session s "
                "LEFT JOIN role_policy rp ON rp.policy_id = s.policy_id "
                "LEFT JOIN work_link l ON l.target_id = s.session_id AND l.owner_kind = 'session' AND l.target_kind = 'session' "
                "AND l.relation = 'spawned_by' "
                "LEFT JOIN agent_session p ON p.session_id = l.owner_id "
                "WHERE s.workspace_id = ?4 AND s.org_chart_id IS NULL AND " +
                    std::string(kLiveRowFilter) + "ORDER BY s.created_at, s.session_id");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = bind_common(*stmt); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = stmt->bind(3, request.chart_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = stmt->bind(4, *request.workspace_id); !r)
            {
                return std::unexpected(r.error());
            }
            while (true)
            {
                auto row = stmt->step();
                if (!row)
                {
                    return std::unexpected(row.error());
                }
                if (!*row)
                {
                    break;
                }
                OrgUnboundSession unbound{
                    .session_id = stmt->column_text(0),
                    .policy_key = stmt->column_text(1),
                    .variant_id = stmt->column_text(2),
                    .sleeping = stmt->column_text(3) == "sleeping",
                    .parent_session_id = stmt->column_text(4),
                    .parent_node = stmt->column_text(5),
                };
                if (!request.counts_unbound_here(unbound))
                {
                    continue;
                }
                const bool on_variant = stmt->column_int64(6) != 0;
                ++counts.live;
                ++counts.unbound;
                if (unbound.sleeping)
                {
                    ++counts.sleeping;
                }
                if (!request.variant_id.empty() && on_variant)
                {
                    ++counts.variant_live;
                }
                if (request.parent_session_id && unbound.parent_session_id == parent)
                {
                    ++counts.under_parent_live;
                    ++counts.under_parent_unbound;
                    if (unbound.sleeping)
                    {
                        ++counts.under_parent_sleeping;
                    }
                }
            }
        }

        return counts;
    }

    namespace
    {
        // A grant's value is the unix second it expires.
        [[nodiscard]] std::expected<void, Error> sweep_expired_launch_grants(Database& db)
        {
            auto sweep = Statement::create(db,
                "DELETE FROM kaarne_meta WHERE substr(key, 1, length(?1)) = ?1 AND CAST(value AS INTEGER) < CAST({EPOCH('now')} AS INTEGER)");
            if (!sweep)
            {
                return std::unexpected(sweep.error());
            }
            if (auto r = sweep->bind(1, kLaunchGrantPrefix); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto stepped = sweep->step(); !stepped)
            {
                return std::unexpected(stepped.error());
            }
            return {};
        }

        [[nodiscard]] bool launch_grant_segment_ok(std::string_view segment)
        {
            return !segment.empty() && segment.find(':') == std::string_view::npos;
        }

        [[nodiscard]] std::string launch_grant_node_prefix(std::int64_t chart_id, std::string_view node)
        {
            return std::string(kLaunchGrantPrefix) + std::to_string(chart_id) + ":" + std::string(node) + ":";
        }
    } // namespace

    std::expected<OrgNodeSlotOutcome, Error> reserve_org_node_slot(
        Database& db, const OrgNodeSlotRequest& request, const std::function<bool(const OrgNodeCounts&)>& admit)
    {
        std::optional<Transaction> own;
        if (!db.in_transaction())
        {
            auto begun = Transaction::begin(db);
            if (!begun)
            {
                return std::unexpected(begun.error());
            }
            own.emplace(std::move(*begun));
        }
        // What serialises the reservers on a backend whose BEGIN does not. One name for
        // every node: maxChildren and maxPerParent count a parent's children across nodes and charts.
        if (auto locked = db.connection().lock_in_transaction(kOrgSlotPrefix); !locked)
        {
            return std::unexpected(locked.error());
        }

        // Housekeeping: a reservation whose launch died with its process.
        {
            auto sweep = Statement::create(db,
                "DELETE FROM kaarne_meta WHERE substr(key, 1, length(?1)) = ?1 AND CAST(value AS INTEGER) < CAST({EPOCH('now')} AS INTEGER) - ?2");
            if (!sweep)
            {
                return std::unexpected(sweep.error());
            }
            if (auto r = sweep->bind(1, kOrgSlotPrefix); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = sweep->bind(2, static_cast<std::int64_t>(kLaunchSlotTtlSeconds)); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto stepped = sweep->step(); !stepped)
            {
                return std::unexpected(stepped.error());
            }
        }
        // Expired launch grants go in the same transaction.
        if (auto swept = sweep_expired_launch_grants(db); !swept)
        {
            return std::unexpected(swept.error());
        }

        auto counts = count_org_node_sessions(db, request);
        if (!counts)
        {
            return std::unexpected(counts.error());
        }
        OrgNodeSlotOutcome outcome{.counts = *counts, .reservation_key = std::nullopt};
        if (admit(*counts))
        {
            auto random = Statement::create(db, "SELECT {NEWID()}");
            if (!random)
            {
                return std::unexpected(random.error());
            }
            auto row = random->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            std::string key = std::string(kOrgSlotPrefix) + std::to_string(request.chart_id) + ":" + request.node + ":" +
                (request.variant_id.empty() ? std::string("-") : request.variant_id) + ":" +
                request.parent_session_id.value_or(std::string("-")) + ":" + random->column_text(0);
            auto insert = Statement::create(db, "INSERT INTO kaarne_meta (key, value) VALUES (?1, CAST({EPOCH('now')} AS TEXT))");
            if (!insert)
            {
                return std::unexpected(insert.error());
            }
            if (auto r = insert->bind(1, std::string_view(key)); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto stepped = insert->step(); !stepped)
            {
                return std::unexpected(stepped.error());
            }
            outcome.reservation_key = std::move(key);
        }
        if (own)
        {
            if (auto committed = own->commit(); !committed)
            {
                return std::unexpected(committed.error());
            }
        }
        return outcome;
    }

    // ---- assigning a running session to a node -------
    // See the header. Nothing is written unless every check passes.
    std::expected<OrgNodeBindOutcome, Error> bind_agent_session_org_node(
        Database& db, const OrgNodeBindRequest& request, const std::function<bool(const OrgNodeCounts&)>& admit)
    {
        std::optional<Transaction> own;
        if (!db.in_transaction())
        {
            auto begun = Transaction::begin(db);
            if (!begun)
            {
                return std::unexpected(begun.error());
            }
            own.emplace(std::move(*begun));
        }
        // The reservers' lock: a launch counting this node waits for the bind, and the other way round.
        if (auto locked = db.connection().lock_in_transaction(kOrgSlotPrefix); !locked)
        {
            return std::unexpected(locked.error());
        }

        OrgNodeBindOutcome outcome;
        {
            auto current = Statement::create(db, "SELECT status, org_chart_id, COALESCE(org_node, '') FROM agent_session WHERE session_id = ?1");
            if (!current)
            {
                return std::unexpected(current.error());
            }
            if (auto r = current->bind(1, std::string_view(request.session_id)); !r)
            {
                return std::unexpected(r.error());
            }
            auto row = current->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                outcome.refusal = "session " + request.session_id + " is gone";
                return outcome;
            }
            const std::string status = current->column_text(0);
            const std::optional<std::int64_t> chart = current->column_is_null(1) ? std::nullopt : std::optional<std::int64_t>(current->column_int64(1));
            const std::string node = current->column_text(2);
            if (status != "running" && status != "sleeping")
            {
                outcome.refusal = "session " + request.session_id + " is " + status + ", not running";
                return outcome;
            }
            if (chart && !node.empty() && node != kOrgNodeUnassigned)
            {
                outcome.refusal = "session " + request.session_id + " already sits on node " + node + " (chart " + std::to_string(*chart) + ")";
                return outcome;
            }
            if (chart && *chart != request.slot.chart_id)
            {
                outcome.refusal = "session " + request.session_id + " was launched under chart " + std::to_string(*chart) + ", not this one";
                return outcome;
            }
        }

        auto counts = count_org_node_sessions(db, request.slot);
        if (!counts)
        {
            return std::unexpected(counts.error());
        }
        outcome.counts = *counts;
        if (!admit(*counts))
        {
            return outcome;
        }

        auto update = Statement::create(db,
            "UPDATE agent_session SET org_chart_id = ?2, org_chart_revision = ?3, org_node = ?4, org_bound_by = ?5, org_bound_at = {NOW}, "
            "updated_at = {NOW} WHERE session_id = ?1 AND status IN ('running', 'sleeping') "
            "AND (org_chart_id IS NULL OR (org_chart_id = ?2 AND COALESCE(org_node, '') IN ('', 'unassigned')))");
        if (!update)
        {
            return std::unexpected(update.error());
        }
        if (auto r = update->bind(1, std::string_view(request.session_id)); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = update->bind(2, request.slot.chart_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = update->bind(3, request.revision); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = update->bind(4, std::string_view(request.slot.node)); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = update->bind(5, std::string_view(request.bound_by)); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto stepped = update->step(); !stepped)
        {
            return std::unexpected(stepped.error());
        }
        if (db.changes() != 1)
        {
            // Not reachable inside the transaction (the row was read above); kept so a backend that
            // does not serialise here still writes nothing it did not check.
            outcome.refusal = "session " + request.session_id + " changed while it was being assigned";
            return outcome;
        }
        {
            auto stamp = Statement::create(db, "SELECT COALESCE(org_bound_at, '') FROM agent_session WHERE session_id = ?1");
            if (!stamp)
            {
                return std::unexpected(stamp.error());
            }
            if (auto r = stamp->bind(1, std::string_view(request.session_id)); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto row = stamp->step(); !row)
            {
                return std::unexpected(row.error());
            }
            outcome.bound_at = stamp->column_text(0);
        }
        if (own)
        {
            if (auto committed = own->commit(); !committed)
            {
                return std::unexpected(committed.error());
            }
        }
        outcome.bound = true;
        return outcome;
    }

    // ---- launch grants ----------------------
    std::expected<IssuedLaunchGrant, Error> issue_launch_grant(Database& db, const LaunchGrantIssue& grant)
    {
        const std::string origin = grant.origin_id.empty() ? std::string("-") : grant.origin_id;
        if (grant.chart_id <= 0 || !launch_grant_segment_ok(grant.node) || !launch_grant_segment_ok(grant.ok_node) ||
            !launch_grant_segment_ok(grant.grantee_lineage) || !launch_grant_segment_ok(origin))
        {
            return std::unexpected(Error{.message = "a launch grant needs a chart, a node, an OK node and a grantee, none of them holding ':'"});
        }
        if (grant.ttl_seconds <= 0 || grant.ttl_seconds > kLaunchGrantTtlSeconds)
        {
            return std::unexpected(Error{.message = "a launch grant lives 1 to " + std::to_string(kLaunchGrantTtlSeconds) + " seconds"});
        }
        std::optional<Transaction> own;
        if (!db.in_transaction())
        {
            auto begun = Transaction::begin(db);
            if (!begun)
            {
                return std::unexpected(begun.error());
            }
            own.emplace(std::move(*begun));
        }
        if (auto swept = sweep_expired_launch_grants(db); !swept)
        {
            return std::unexpected(swept.error());
        }
        auto random = Statement::create(db, "SELECT {NEWID()}, CAST({EPOCH('now')} AS INTEGER)");
        if (!random)
        {
            return std::unexpected(random.error());
        }
        auto row = random->step();
        if (!row)
        {
            return std::unexpected(row.error());
        }
        IssuedLaunchGrant issued{
            .key = launch_grant_node_prefix(grant.chart_id, grant.node) + grant.ok_node + ":" + grant.grantee_lineage + ":" + origin + ":" +
                random->column_text(0),
            .expires_at = random->column_int64(1) + grant.ttl_seconds,
        };
        auto insert = Statement::create(db, "INSERT INTO kaarne_meta (key, value) VALUES (?1, ?2)");
        if (!insert)
        {
            return std::unexpected(insert.error());
        }
        if (auto r = insert->bind(1, std::string_view(issued.key)); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(2, std::to_string(issued.expires_at)); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto stepped = insert->step(); !stepped)
        {
            return std::unexpected(stepped.error());
        }
        if (own)
        {
            if (auto committed = own->commit(); !committed)
            {
                return std::unexpected(committed.error());
            }
        }
        return issued;
    }

    std::expected<LaunchGrantLookup, Error> find_launch_grants(Database& db, const LaunchGrantQuery& query)
    {
        if (db.in_transaction())
        {
            if (auto locked = db.connection().lock_in_transaction(kOrgSlotPrefix); !locked)
            {
                return std::unexpected(locked.error());
            }
        }
        const std::string prefix = launch_grant_node_prefix(query.chart_id, query.node);
        auto stmt = Statement::create(db,
            "SELECT key, CAST(value AS INTEGER), CASE WHEN CAST(value AS INTEGER) >= CAST({EPOCH('now')} AS INTEGER) THEN 1 ELSE 0 END "
            "FROM kaarne_meta WHERE substr(key, 1, length(?1)) = ?1 ORDER BY key");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, std::string_view(prefix)); !r)
        {
            return std::unexpected(r.error());
        }
        LaunchGrantLookup lookup;
        std::vector<LiveLaunchGrant> any_origin;
        while (true)
        {
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                break;
            }
            const std::string key = stmt->column_text(0);
            const std::int64_t expires_at = stmt->column_int64(1);
            const bool live = stmt->column_int64(2) != 0;
            // <ok node>:<lineage>:<origin|->:<random>
            std::array<std::string, 4> parts;
            std::string_view rest = std::string_view(key).substr(prefix.size());
            bool well_formed = true;
            for (std::size_t i = 0; i < parts.size(); ++i)
            {
                const auto colon = rest.find(':');
                if ((colon == std::string_view::npos) != (i + 1 == parts.size()))
                {
                    well_formed = false;
                    break;
                }
                parts[i] = std::string(rest.substr(0, colon));
                rest = colon == std::string_view::npos ? std::string_view{} : rest.substr(colon + 1);
            }
            if (!well_formed)
            {
                continue;
            }
            const std::string& ok_node = parts[0];
            const std::string& lineage = parts[1];
            const std::string origin = parts[2] == "-" ? std::string() : parts[2];
            const bool lineage_ok = lineage == query.grantee_lineage;
            const bool origin_ok = origin.empty() || origin == query.origin_id;
            if (lineage_ok && origin_ok && ok_node == query.ok_node)
            {
                if (live)
                {
                    (origin.empty() ? any_origin : lookup.live).push_back(LiveLaunchGrant{.key = key, .origin_id = origin, .expires_at = expires_at});
                }
                else if (!lookup.expired_at || expires_at > *lookup.expired_at)
                {
                    lookup.expired_at = expires_at;
                }
            }
            else if (!live)
            {
                continue;
            }
            else if (lineage_ok && origin_ok)
            {
                lookup.stale_ok_node = ok_node;
            }
            else if (lineage_ok)
            {
                lookup.other_origin = true;
            }
            else
            {
                lookup.other_grantee = true;
            }
        }
        lookup.live.insert(lookup.live.end(), any_origin.begin(), any_origin.end());
        return lookup;
    }

    std::expected<bool, Error> consume_launch_grant(Database& db, std::string_view key)
    {
        auto stmt = Statement::create(db, "DELETE FROM kaarne_meta WHERE key = ?1");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, key); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto stepped = stmt->step(); !stepped)
        {
            return std::unexpected(stepped.error());
        }
        // SQLite: sqlite3_changes; Postgres: PQcmdTuples of this DELETE ("DELETE 0" = 0, PgDriver note_changes).
        return db.changes() == 1;
    }

    std::string format_launch_grant_time(std::int64_t unix_seconds)
    {
        std::tm tm{};
        if (!Platform::utc_tm(static_cast<std::time_t>(unix_seconds), tm))
        {
            return std::to_string(unix_seconds);
        }
        char buffer[32] = {};
        const auto n = std::strftime(buffer, sizeof buffer, "%Y-%m-%d %H:%M:%S", &tm);
        return std::string(buffer, n) + " UTC";
    }

    std::expected<std::vector<std::string>, Error> list_live_org_node_lineages(
        Database& db, std::int64_t chart_id, std::string_view node, const std::vector<std::string>& excluded_session_ids)
    {
        auto stmt = Statement::create(db,
            "SELECT DISTINCT COALESCE(s.lineage_id, s.session_id) AS lineage FROM agent_session s WHERE s.org_chart_id = ?1 AND s.org_node = ?3 AND " +
                std::string(kLiveRowFilter) + "ORDER BY lineage");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, chart_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(2, excluded_id_list(excluded_session_ids)); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(3, node); !r)
        {
            return std::unexpected(r.error());
        }
        std::vector<std::string> lineages;
        while (true)
        {
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                return lineages;
            }
            lineages.push_back(stmt->column_text(0));
        }
    }

    std::expected<std::vector<std::string>, Error> list_live_org_node_sessions(Database& db, std::int64_t chart_id, std::string_view node)
    {
        auto stmt = Statement::create(db,
            "SELECT session_id FROM agent_session WHERE org_chart_id = ?1 AND org_node = ?2 AND status IN ('running', 'sleeping') "
            "ORDER BY created_at, session_id");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, chart_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(2, node); !r)
        {
            return std::unexpected(r.error());
        }
        std::vector<std::string> sessions;
        while (true)
        {
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                break;
            }
            sessions.push_back(stmt->column_text(0));
        }
        return sessions;
    }

    std::expected<std::vector<std::int64_t>, Error> list_live_org_node_charts(Database& db, std::string_view node)
    {
        auto stmt = Statement::create(db,
            "SELECT DISTINCT org_chart_id FROM agent_session WHERE org_node = ?1 AND org_chart_id IS NOT NULL AND status IN ('running', 'sleeping') "
            "ORDER BY org_chart_id");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, node); !r)
        {
            return std::unexpected(r.error());
        }
        std::vector<std::int64_t> charts;
        while (true)
        {
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                break;
            }
            charts.push_back(stmt->column_int64(0));
        }
        return charts;
    }

    // ---- Reads moved from Mcp/ ----
    namespace
    {
        // Moved unchanged from Mcp/StaleSessions.cpp.
        [[nodiscard]] std::expected<void, Error> collect_ids(
            Database& db, std::string_view sql, std::unordered_set<std::string>& out)
        {
            auto stmt = Storage::Statement::create(db, sql);
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            while (true)
            {
                auto step = stmt->step();
                if (!step)
                {
                    return std::unexpected(step.error());
                }
                if (!*step)
                {
                    return {};
                }
                out.insert(stmt->column_text(0));
            }
        }
    } // namespace

    // Moved unchanged from Mcp/StaleSessions.cpp (load_stale_db_facts).
    std::expected<StaleSessionFacts, Error> load_stale_session_facts(Database& db)
    {
        StaleSessionFacts facts;
        if (auto r = collect_ids(db, "SELECT session_id FROM agent_session WHERE status IN ('running', 'sleeping')", facts.running); !r)
        {
            return std::unexpected(r.error());
        }
        // One upward walk seeded with every running row: each node reached
        // has a running session at or below it (same spawned_by edge and
        // in-path cycle guard as list_session_descendant_ids, reversed).
        if (auto r = collect_ids(
                db,
                "WITH RECURSIVE up(id, path) AS ("
                "  SELECT session_id, ',' || session_id || ',' FROM agent_session WHERE status IN ('running', 'sleeping')"
                "  UNION ALL"
                "  SELECT wl.owner_id, up.path || wl.owner_id || ','"
                "  FROM up JOIN work_link wl ON wl.owner_kind = 'session' AND wl.target_kind = 'session' "
                "AND wl.relation = 'spawned_by' AND wl.target_id = up.id"
                "  WHERE {POSITION(up.path, ',' || wl.owner_id || ',')} = 0"
                ") SELECT DISTINCT id FROM up",
                facts.has_running_below);
            !r)
        {
            return std::unexpected(r.error());
        }
        auto stmt = Storage::Statement::create(
            db, "SELECT rotated_from_session_id, session_id FROM agent_session WHERE rotated_from_session_id IS NOT NULL");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        while (true)
        {
            auto step = stmt->step();
            if (!step)
            {
                return std::unexpected(step.error());
            }
            if (!*step)
            {
                break;
            }
            facts.successor_of.emplace(stmt->column_text(0), stmt->column_text(1));
        }
        return facts;
    }

    std::expected<std::vector<std::pair<std::string, std::string>>, Error> list_rotation_successor_links(
        Database& db, std::span<const std::string> predecessor_ids)
    {
        std::string placeholders;
        for (std::size_t i = 0; i < predecessor_ids.size(); ++i)
        {
            placeholders += (i == 0) ? "?" : ", ?";
        }
        auto stmt = Statement::create(
            db,
            "SELECT rotated_from_session_id, session_id FROM agent_session WHERE rotated_from_session_id IN (" + placeholders +
                ")");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        int index = 1;
        for (const auto& id : predecessor_ids)
        {
            if (auto r = stmt->bind(index++, std::string_view(id)); !r)
            {
                return std::unexpected(r.error());
            }
        }
        std::vector<std::pair<std::string, std::string>> out;
        while (true)
        {
            auto step = stmt->step();
            if (!step)
            {
                return std::unexpected(step.error());
            }
            if (!*step)
            {
                break;
            }
            out.emplace_back(stmt->column_text(0), stmt->column_text(1));
        }
        return out;
    }

    std::expected<std::vector<std::string>, Error> list_running_sessions_for_device(Database& db, std::string_view device_id)
    {
        auto stmt = Statement::create(
            db, "SELECT session_id FROM agent_session WHERE launched_device_id = ?1 AND status = 'running'");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto bound = stmt->bind(1, device_id); !bound)
        {
            return std::unexpected(bound.error());
        }
        std::vector<std::string> running;
        while (true)
        {
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                break;
            }
            running.push_back(stmt->column_text(0));
        }
        return running;
    }

    std::expected<std::unordered_map<std::string, SessionTargetFlags>, Error> get_session_target_flags(
        Database& db, std::span<const std::string> session_ids)
    {
        std::unordered_map<std::string, SessionTargetFlags> flags;
        std::vector<std::string_view> ids;
        {
            std::unordered_set<std::string_view> seen;
            ids.reserve(session_ids.size());
            for (const auto& id : session_ids)
            {
                if (seen.insert(id).second)
                {
                    ids.push_back(id);
                }
            }
        }
        for (std::size_t offset = 0; offset < ids.size(); offset += kMaxSessionTargetFlagIds)
        {
            const std::size_t count = std::min(kMaxSessionTargetFlagIds, ids.size() - offset);
            // ?1..?n, named once and used by all three arms: each id is bound
            // a single time.
            std::string in_list;
            for (std::size_t i = 0; i < count; ++i)
            {
                in_list += (i == 0 ? "?" : ", ?") + std::to_string(i + 1);
            }
            // Tag 0: the session's record (its title decides `named`). Tag 1,
            // two arms: an agent_session row answering to the id, by its own
            // id or by a non-empty external one. Each arm searches a key
            // (memory's and agent_session's primary keys,
            // agent_session_external_idx).
            auto stmt = Statement::create(
                db,
                "SELECT 0, memory_id, COALESCE(title, '') FROM memory WHERE kind = 'session' AND memory_id IN (" + in_list +
                    ") UNION ALL SELECT 1, session_id, '' FROM agent_session WHERE session_id IN (" + in_list +
                    ") UNION ALL SELECT 1, external_session_id, '' FROM agent_session WHERE external_session_id IN (" + in_list +
                    ") AND external_session_id <> ''");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            for (std::size_t i = 0; i < count; ++i)
            {
                if (auto r = stmt->bind(static_cast<int>(i + 1), ids[offset + i]); !r)
                {
                    return std::unexpected(r.error());
                }
            }
            while (true)
            {
                auto row = stmt->step();
                if (!row)
                {
                    return std::unexpected(row.error());
                }
                if (!*row)
                {
                    break;
                }
                const std::string id = stmt->column_text(1);
                if (stmt->column_int64(0) == 0)
                {
                    const std::string title = stmt->column_text(2);
                    flags[id].named = !title.empty() && title != id && title != "Claude Code session " + id;
                }
                else
                {
                    flags[id].agent = true;
                }
            }
        }
        return flags;
    }
    // The one UTC-midnight predicate both spend queries share (the single-endpoint read and the grouped list read).
    static constexpr std::string_view kCreatedSinceUtcMidnight = "created_at >= datetime('now','start of day')";
    std::expected<EndpointSpendToday, Error> endpoint_spend_today(Database& db, std::string_view endpoint_id)
    {
        auto stmt = Statement::create(db,
            "SELECT COALESCE(SUM(usage_input_tokens),0), COALESCE(SUM(usage_output_tokens),0), "
            "COALESCE(SUM(usage_cache_read_tokens),0), COALESCE(SUM(usage_cache_creation_tokens),0) "
            "FROM agent_session WHERE endpoint_id = ? AND " + std::string(kCreatedSinceUtcMidnight));
        if (!stmt) return std::unexpected(stmt.error());
        if (auto r = stmt->bind(1, endpoint_id); !r) return std::unexpected(r.error());
        auto row = stmt->step();
        if (!row) return std::unexpected(row.error());
        return EndpointSpendToday{stmt->column_int64(0), stmt->column_int64(1), stmt->column_int64(2), stmt->column_int64(3)};
    }
    std::expected<std::unordered_map<std::string, EndpointSpendToday>, Error> endpoint_spend_today_all(Database& db)
    {
        // Same predicate and sums as endpoint_spend_today, one GROUP BY instead of one query per endpoint.
        auto stmt = Statement::create(db,
            "SELECT endpoint_id, COALESCE(SUM(usage_input_tokens),0), COALESCE(SUM(usage_output_tokens),0), "
            "COALESCE(SUM(usage_cache_read_tokens),0), COALESCE(SUM(usage_cache_creation_tokens),0) "
            "FROM agent_session WHERE endpoint_id IS NOT NULL AND " + std::string(kCreatedSinceUtcMidnight) + " "
            "GROUP BY endpoint_id");
        if (!stmt) return std::unexpected(stmt.error());
        std::unordered_map<std::string, EndpointSpendToday> out;
        while (true)
        {
            auto row = stmt->step();
            if (!row) return std::unexpected(row.error());
            if (!*row) break;
            out[stmt->column_text(0)] =
                EndpointSpendToday{stmt->column_int64(1), stmt->column_int64(2), stmt->column_int64(3), stmt->column_int64(4)};
        }
        return out;
    }
    std::string endpoint_daily_budget_refusal(std::string_view label, std::int64_t spent, std::int64_t budget)
    {
        return "endpoint \"" + std::string(label) + "\" has used " + std::to_string(spent) +
            " of its " + std::to_string(budget) + " daily tokens — launch refused until 00:00 UTC or a higher budget";
    }
} // namespace kaarne::Storage
