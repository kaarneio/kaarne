// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Mcp/AgentSessionJson.hpp"
#include "kaarne/Brand.hpp" // codexMcp's key is the MCP config key
#include "kaarne/Mcp/RoleBinding.hpp"
#include "kaarne/Mcp/Tools/ApiErrorResume.hpp" // api_resume_max_attempts: apiResume.maxAttempts
#include "kaarne/Platform/Time.hpp"
#include "kaarne/Orchestrator/CodexApprovalRequests.hpp" // pendingApproval / needsInput of a Codex row
#include "kaarne/Orchestrator/ClaudeHarness.hpp"        // claudeLaunchOverrides (computed)
#include "kaarne/Orchestrator/CodexLaunchOverrides.hpp" // codexLaunchOverrides (computed)
#include "kaarne/Orchestrator/CodexSessionHarness.hpp" // start_observation (codexInstructionSources/codexMcp)
#include "kaarne/Orchestrator/HarnessRegistry.hpp"
#include "kaarne/Orchestrator/UserMessage.hpp" // delivery_attempt_json's text preview

#include "kaarne/Storage/AgentNotificationStore.hpp"
#include "kaarne/Storage/AgentPermissionDenialStore.hpp"
#include "kaarne/Storage/MessageThreadStore.hpp" // unackedMessageCount/messageNotActedOn
#include "kaarne/Storage/RepoStore.hpp"
#include "kaarne/Storage/RunnerStore.hpp"
#include "kaarne/Storage/AgentSessionStore.hpp"
#include "kaarne/Storage/AutoResumeSettings.hpp" // The delay count is the episode ceiling
#include "kaarne/Storage/DeliveryAttemptStore.hpp"
#include "kaarne/Storage/EndpointStore.hpp" // endpointLabel beside endpointId
#include "kaarne/Storage/TranscriptEvents.hpp" // lastHarnessError/lastTurnOutcome decode
#include "kaarne/Storage/WakeEventStore.hpp" // readyEventCount
#include "kaarne/Storage/TranscriptStore.hpp" // find_last_harness_error
#include "kaarne/Storage/WorkspaceStore.hpp"
#include "kaarne/Storage/WorkStore.hpp"
#include "kaarne/Utf8Path.hpp" // working_dir is UTF-8

#include <algorithm>
#include <atomic>
#include <chrono>
#include <ctime>
#include <iostream>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace kaarne::Mcp
{
    nlohmann::json agent_session_usage_json(const Storage::AgentSessionUsage& usage)
    {
        return nlohmann::json{
            {"turns", usage.turns},
            {"inputTokens", usage.input_tokens},
            {"cacheCreationTokens", usage.cache_creation_tokens},
            {"cacheReadTokens", usage.cache_read_tokens},
            {"outputTokens", usage.output_tokens},
            {"contextTokens", usage.context_tokens},
        };
    }

    nlohmann::json agent_session_repo_ref_json(const Storage::RepoSummary& repo)
    {
        std::string repo_key = repo.root_path;
        if (auto slash = repo_key.find('/'); slash != std::string::npos)
        {
            repo_key = repo_key.substr(slash + 1);
        }
        nlohmann::json out = nlohmann::json::object();
        out["id"] = repo.repo_id;
        out["repoKey"] = repo_key;
        out["label"] = repo.label.empty() ? repo_key : repo.label;
        return out;
    }

    namespace
    {
        std::atomic<bool> g_slow_agent_session_rows_json_for_test{false};
        // compute_session_ancestry
        // (already a single batched CTE) is NOT the dominant cost of the
        // unbounded list;
        // agent_session_row_json_impl's OWN per-row DB work was: every row,
        // running or not, paid a fresh Storage::find_repo_summary (5
        // correlated subqueries over file/symbol_current/file_state/
        // embedding), a fresh Storage::find_workspace_summary (2 correlated
        // subqueries), AND a fresh Storage::list_backlinks (4 UNION ALL
        // joins, freshly prepared every call) — an O(n) queries-for-n-rows
        // cost across three separate lookups, on top of one already-fixed
        // by the ancestry batching. A `?workspace=all` listing typically
        // spans only a handful of distinct workspace_id/repo_id values no
        // matter how many session ROWS it returns, so repo/workspace
        // summaries are cached here by id (same n rows, at most
        // distinct-id-count queries instead of n). Backlinks have no such
        // shortcut — every row's own session_id is a distinct target — so
        // this batches list_backlinks' own 4-way UNION ALL shape into ONE
        // query keyed by the WHOLE row set's session ids (`target_id IN
        // (...)` instead of `target_id = ?2`), the same "one real query, not
        // N+1" discipline compute_session_ancestry (WorkStore.cpp) already
        // established for ancestry. Deliberately duplicated here rather than
        // adding a batch entry point to WorkStore.cpp/.hpp — this is scoped tightly to
        // the agent-sessions list path (target_kind pinned to "session"),
        // not a general-purpose WorkStore primitive.
        [[nodiscard]] std::expected<std::unordered_map<std::int64_t, std::optional<Storage::RepoSummary>>, Error> batch_repo_summaries(
            Storage::Database& db, const std::vector<Storage::AgentSessionRow>& rows)
        {
            std::unordered_map<std::int64_t, std::optional<Storage::RepoSummary>> out;
            for (const auto& row : rows)
            {
                // The scope repo shares the cache.
                for (const auto& repo_id : {row.repo_id, row.scope_repo_id})
                {
                    if (!repo_id || out.contains(*repo_id))
                    {
                        continue;
                    }
                    auto found = Storage::find_repo_summary(db, *repo_id);
                    if (!found)
                    {
                        return std::unexpected(found.error());
                    }
                    out.emplace(*repo_id, std::move(*found));
                }
            }
            return out;
        }

        [[nodiscard]] std::expected<std::unordered_map<std::int64_t, std::optional<Storage::WorkspaceSummary>>, Error>
        batch_workspace_summaries(Storage::Database& db, const std::vector<Storage::AgentSessionRow>& rows)
        {
            std::unordered_map<std::int64_t, std::optional<Storage::WorkspaceSummary>> out;
            for (const auto& row : rows)
            {
                if (out.contains(row.workspace_id))
                {
                    continue;
                }
                auto found = Storage::find_workspace_summary(db, row.workspace_id);
                if (!found)
                {
                    return std::unexpected(found.error());
                }
                out.emplace(row.workspace_id, std::move(*found));
            }
            return out;
        }

        // This query binds the SAME id list 4 times over (one per UNION ALL branch,
        // `group` loop below), so an explicit-all caller with N distinct
        // session ids pays 4*N bound params, not N. SQLITE_MAX_VARIABLE_
        // NUMBER is 32,766 on the bundled 3.53 amalgamation (Schema.cpp's
        // own comment on the same limit for a different IN-list) —
        // unchunked, that hard-fails prepare() once N crosses ~8,191
        // distinct session ids, an explicit-all board with a plausible
        // real-world instance history. `kMaxIdsPerQuery` keeps each query's
        // own 4*chunk bound-param count safely under that ceiling (4*2,000 =
        // 8,000) with a lot of headroom for the limit to move between
        // SQLite versions; a caller with more ids than that just runs
        // multiple queries, merged into the same `out` map below — same
        // result shape and ordering guarantee per target_id as the
        // single-query path (each chunk's own rows are still ordered by
        // (target_id, owner_kind, owner_id), and no target_id is ever split
        // across two chunks since chunking is over `ids`, i.e. one query
        // covers a disjoint SET of target sessions, not partial rows for
        // one).
        constexpr std::size_t kMaxIdsPerQuery = 2000;

        // Same 4-way UNION ALL shape as Storage::list_backlinks
        // (WorkStore.cpp), target_kind pinned to "session" (this file's only
        // caller) and `target_id IN (...)` in place of `target_id = ?2` so
        // the whole listed set's backlinks come back in ONE query per chunk
        // (see kMaxIdsPerQuery above for why more than one query can be
        // needed). Ordered by (target_id, owner_kind, owner_id) — the same
        // tie-break list_backlinks itself uses (owner_kind, owner_id) within
        // each target, so a session with more than one 'spawned' or
        // 'spawned_by' owner (an edge case either way) picks the same
        // "first in that order" winner agent_session_row_json_impl's own
        // loop already relied on.
        // The chunk query itself lives in
        // Storage::list_session_backlinks_chunk (WorkStore.cpp).

        [[nodiscard]] std::expected<std::unordered_map<std::string, std::vector<Storage::BacklinkRow>>, Error> batch_session_backlinks(
            Storage::Database& db, const std::vector<std::string>& session_ids)
        {
            std::unordered_map<std::string, std::vector<Storage::BacklinkRow>> out;
            if (session_ids.empty())
            {
                return out;
            }

            std::vector<std::string> ids;
            {
                std::unordered_set<std::string> seen;
                ids.reserve(session_ids.size());
                for (const auto& id : session_ids)
                {
                    if (seen.insert(id).second)
                    {
                        ids.push_back(id);
                    }
                }
            }

            for (std::size_t offset = 0; offset < ids.size(); offset += kMaxIdsPerQuery)
            {
                const std::size_t end = std::min(offset + kMaxIdsPerQuery, ids.size());
                const std::vector<std::string> chunk(ids.begin() + static_cast<std::ptrdiff_t>(offset), ids.begin() + static_cast<std::ptrdiff_t>(end));
                if (auto r = Storage::list_session_backlinks_chunk(db, chunk, out); !r)
                {
                    return std::unexpected(r.error());
                }
            }
            return out;
        }
        // O-h
        // wired the shared .git/config
        // write detector's attribution onto the rail notification
        // (Server::run_git_config_watch_pass, AgentNotificationStore) but
        // never onto a board-row-visible signal — this is that missing
        // half. Same batching discipline as batch_session_backlinks just
        // above (one real query over the WHOLE listed set of session ids,
        // not one per row): Storage::list_active_notifications_for_
        // sessions filtered to kind="git_config_drift", newest-created-
        // first per its own ORDER BY, so the first entry this loop sees
        // for a given session_id is kept (a session getting a SECOND drift
        // notification before the first clears is an edge case the board
        // badge doesn't need to enumerate — the newest one is the more
        // relevant read of "is this session's repo still drifting").
        [[nodiscard]] std::expected<std::unordered_map<std::string, std::string>, Error> batch_git_config_drift_notifications(
            Storage::Database& db, const std::vector<std::string>& session_ids)
        {
            std::unordered_map<std::string, std::string> out;
            auto rows = Storage::list_active_notifications_for_sessions(db, session_ids, "git_config_drift");
            if (!rows)
            {
                return std::unexpected(rows.error());
            }
            for (auto& row : *rows)
            {
                out.try_emplace(row.session_id, std::move(row.message));
            }
            return out;
        }

        // The board-row half
        // of the PermissionDenied visibility feature (the POST route is
        // ApiRoutes.cpp's own /internal/permission-denials). Thin wrapper
        // over Storage::get_permission_denial_summaries — that function
        // already does the real batching (two queries over the WHOLE
        // listed set, same batching discipline as every other
        // batch_* helper in this file); kept as its own function here only
        // so agent_session_row_json_impl's caller list below reads the
        // same "one batch_* call per cache" shape as its siblings.
        [[nodiscard]] std::expected<std::unordered_map<std::string, Storage::AgentPermissionDenialSummary>, Error>
        batch_permission_denial_summaries(Storage::Database& db, const std::vector<std::string>& session_ids)
        {
            return Storage::get_permission_denial_summaries(db, session_ids);
        }

        // `rotatedToSessionId` is the
        // LIVE successor: the row whose rotated_from_session_id is this id
        // (at most one -- the v89 UNIQUE partial index). One query per
        // kMaxIdsPerQuery chunk over the whole listed set, not one per row
        // (same discipline as batch_session_backlinks above; deliberately
        // here and not a Storage primitive). Keyed predecessor id -> successor id.
        [[nodiscard]] std::expected<std::unordered_map<std::string, std::string>, Error> batch_rotation_successors(
            Storage::Database& db, const std::vector<std::string>& session_ids)
        {
            std::unordered_map<std::string, std::string> out;
            for (std::size_t offset = 0; offset < session_ids.size(); offset += kMaxIdsPerQuery)
            {
                const std::size_t end = std::min(offset + kMaxIdsPerQuery, session_ids.size());
                // The chunk's IN (...)
                // query lives in AgentSessionStore; rows come back in step order.
                auto rows = Storage::list_rotation_successor_links(db, std::span<const std::string>(session_ids).subspan(offset, end - offset));
                if (!rows)
                {
                    return std::unexpected(rows.error());
                }
                for (auto& [predecessor, successor] : *rows)
                {
                    out.try_emplace(std::move(predecessor), std::move(successor));
                }
            }
            return out;
        }

        [[nodiscard]] nlohmann::json iso_or_null(std::string stored); // defined below

        // A child's `leadDown`, derived from its spawned_by
        // parent's auto-resume record (no column of its own); null unless the parent is down.
        [[nodiscard]] nlohmann::json lead_down_of(const Storage::AgentSessionRow& parent)
        {
            const std::string state = parent.api_resume_state.value_or(std::string{});
            if (state != Storage::kApiResumeStateScheduled && state != Storage::kApiResumeStateResuming && state != Storage::kApiResumeStateGaveUp &&
                state != Storage::kApiResumeStateNeedsOwner)
            {
                return nullptr;
            }
            return nlohmann::json{
                {"leadSessionId", parent.session_id},
                {"since", iso_or_null(parent.api_resume_first_error_at.value_or(""))},
                {"class", parent.api_resume_class ? nlohmann::json(*parent.api_resume_class) : nlohmann::json(nullptr)},
                {"state", state},
                {"nextAt", iso_or_null(parent.api_resume_next_at.value_or(""))},
            };
        }

        // The `leadDown` of every parent among `rows`' spawned_by owners that the list does not itself hold, in
        // one Storage::list_api_resume_down_records statement per kMaxIdsPerQuery parents -- never a read per row (a
        // listed parent needs none: its row is in hand). Only down parents are in the map.
        [[nodiscard]] std::expected<std::unordered_map<std::string, nlohmann::json>, Error> batch_unlisted_lead_down(Storage::Database& db,
            const std::vector<Storage::AgentSessionRow>& rows, const std::unordered_map<std::string, std::vector<Storage::BacklinkRow>>& backlinks)
        {
            std::unordered_set<std::string> listed;
            for (const auto& row : rows)
            {
                listed.insert(row.session_id);
            }
            std::vector<std::string> wanted;
            std::unordered_set<std::string> seen;
            for (const auto& [session_id, owners] : backlinks)
            {
                for (const auto& owner : owners)
                {
                    if (owner.owner_kind == "session" && owner.relation == "spawned_by" && !listed.contains(owner.owner_id) && seen.insert(owner.owner_id).second)
                    {
                        wanted.push_back(owner.owner_id);
                    }
                }
            }
            std::unordered_map<std::string, nlohmann::json> out;
            for (std::size_t offset = 0; offset < wanted.size(); offset += kMaxIdsPerQuery)
            {
                const std::size_t end = std::min(offset + kMaxIdsPerQuery, wanted.size());
                auto records = Storage::list_api_resume_down_records(db, std::span<const std::string>(wanted).subspan(offset, end - offset));
                if (!records)
                {
                    return std::unexpected(records.error());
                }
                for (auto& record : *records)
                {
                    Storage::AgentSessionRow parent;
                    parent.session_id = record.session_id;
                    parent.api_resume_state = std::move(record.state);
                    parent.api_resume_class = std::move(record.error_class);
                    parent.api_resume_first_error_at = std::move(record.first_error_at);
                    parent.api_resume_next_at = std::move(record.next_at);
                    out.emplace(parent.session_id, lead_down_of(parent));
                }
            }
            return out;
        }

        // `leadDown` on one built row, from its parentSessionId: the listed parent's own row, else the batch above.
        void apply_lead_down(nlohmann::json& json_row, const std::unordered_map<std::string, const Storage::AgentSessionRow*>& listed,
            const std::unordered_map<std::string, nlohmann::json>& unlisted)
        {
            json_row["leadDown"] = nullptr;
            const auto parent = json_row.find("parentSessionId");
            if (parent == json_row.end() || !parent->is_string())
            {
                return;
            }
            const std::string parent_id = parent->get<std::string>();
            if (const auto hit = listed.find(parent_id); hit != listed.end())
            {
                json_row["leadDown"] = lead_down_of(*hit->second);
            }
            else if (const auto down = unlisted.find(parent_id); down != unlisted.end())
            {
                json_row["leadDown"] = down->second;
            }
        }

        // The five rotation-lineage keys, ALWAYS present on a session row
        // (null for a session that never rotated), appended after the
        // impl's own build like apply_unacked_inbound below.
        void apply_rotation_fields(
            nlohmann::json& json_row, const Storage::AgentSessionRow& row,
            const std::unordered_map<std::string, std::string>& successors)
        {
            const auto opt_text = [](const std::optional<std::string>& value) {
                return value ? nlohmann::json(*value) : nlohmann::json(nullptr);
            };
            const auto opt_int = [](const std::optional<std::int64_t>& value) {
                return value ? nlohmann::json(*value) : nlohmann::json(nullptr);
            };
            json_row["lineageId"] = opt_text(row.lineage_id);
            json_row["rotationIteration"] = opt_int(row.rotation_iteration);
            json_row["rotatedFromSessionId"] = opt_text(row.rotated_from_session_id);
            if (auto found = successors.find(row.session_id); found != successors.end())
            {
                json_row["rotatedToSessionId"] = found->second;
            }
            else
            {
                json_row["rotatedToSessionId"] = nullptr;
            }
            json_row["rotatedAtTokens"] = opt_int(row.rotated_at_tokens);
            // The context-
            // rotation attempt record, ALWAYS present (null/0/false for a
            // session never attempted). rotationFailed = the daemon gave up:
            // state failed with no automatic retry scheduled.
            json_row["rotationState"] = opt_text(row.rotation_state);
            json_row["rotationAttempts"] = row.rotation_attempts;
            json_row["rotationLastError"] = opt_text(row.rotation_last_error);
            json_row["rotationLastAttemptAt"] = iso_or_null(row.rotation_last_attempt_at.value_or(""));
            json_row["rotationNextAttemptAt"] = iso_or_null(row.rotation_next_attempt_at.value_or(""));
            json_row["rotationFailed"] = row.rotation_state.has_value() && *row.rotation_state == Storage::kRotationStateFailed &&
                !row.rotation_next_attempt_at.has_value();
        }

        // The session's role binding -- which
        // policy and execution variant (and which immutable revisions) it
        // runs under, so the board, `get` and `sessions` show the exact
        // choice. `policyVariant` is the short "verifier/codex" badge text;
        // `binding` the whole record (null for an ad-hoc session; an
        // `unresolved` marker for a refused one). A read failure
        // leaves both out rather than failing the row.
        void apply_binding_fields(Storage::Database& db, nlohmann::json& json_row, const Storage::AgentSessionRow& row)
        {
            auto authority = session_authority(db, row);
            if (!authority)
            {
                return;
            }
            json_row["binding"] = session_binding_json(*authority, row);
            // This session runs on the
            // built-in Ask AI default, not a workspace roster row.
            json_row["askAiDefaultApplied"] = authority->builtin_ask_ai_default;
            json_row["policyVariant"] = authority->resolved()
                ? nlohmann::json(authority->policy_key() + "/" + authority->binding.variant.variant_key)
                : nlohmann::json(nullptr);
        }

        // `endpointLabel` beside
        // `endpointId` -- the endpoint's human-readable name ("Ambient default"
        // when the session has none, "unknown endpoint <first 8>" when the row
        // is gone), so an agent and the dashboard read the same words.
        void apply_endpoint_label(Storage::Database& db, nlohmann::json& json_row, const Storage::AgentSessionRow& row)
        {
            json_row["endpointLabel"] = Storage::endpoint_display_label(db, row.endpoint_id);
            // The board's API / Ambient / Local chip -- whether the bound endpoint is
            // metered (Storage::endpoint_is_metered, the guard's own rule). Only on a row bound to a live endpoint.
            if (!row.endpoint_id.empty())
            {
                if (auto endpoint = Storage::find_endpoint(db, row.endpoint_id); endpoint && endpoint->has_value())
                {
                    json_row["endpointMetered"] =
                        Storage::endpoint_is_metered((*endpoint)->server_kind, (*endpoint)->protocols, (*endpoint)->base_url);
                }
            }
        }

        // The needsInput-STYLE flag, derived (no stored column): the
        // wait-channel messages this session was handed inside a wait
        // result and has not acknowledged (Storage/MessageThreadStore.hpp's
        // "inbound:" rows). `unackedMessageCount` is 0 for every ordinary
        // row; `messageNotActedOn` turns true once one of them has been
        // re-delivered Storage::kInboundMaxRedeliveries times (the guard
        // stopped re-delivering; a human should look). Deliberately NOT
        // folded into `needsInput`, which keeps its exact existing meaning
        // for every watcher/until="needs_input" consumer.
        void apply_unacked_inbound(
            nlohmann::json& json_row, const std::string& session_id,
            const std::unordered_map<std::string, Storage::UnackedInboundSummary>& unacked_cache)
        {
            Storage::UnackedInboundSummary summary;
            if (auto found = unacked_cache.find(session_id); found != unacked_cache.end())
            {
                summary = found->second;
            }
            json_row["unackedMessageCount"] = summary.count;
            json_row["messageNotActedOn"] = summary.flagged;
        }

        // `unresolvedDeliveryAttempts`: 0 for every
        // ordinary row; > 0 means the restart gate
        // (AgentSessionRegistry.cpp, "Unresolved delivery attempts require
        // reconciliation before restart") will refuse this session's next
        // delivery worker until each attempt is retried or discarded.
        void apply_unresolved_delivery_attempts(
            nlohmann::json& json_row, const std::string& session_id, const std::unordered_map<std::string, std::int64_t>& counts)
        {
            const auto found = counts.find(session_id);
            json_row["unresolvedDeliveryAttempts"] = found == counts.end() ? std::int64_t{0} : found->second;
        }

        // The lineage's wake counters, the same on
        // every member row (Storage::lineage_wake_counts): wakeCount (daemon wakes
        // that reached a sleep), noOpWakeCount (of those, the ones followed by the
        // next sleep with no tool call but `orchestrator sleep`) and
        // daemonHandoffCount (handoffs the daemon wrote for a member). One batch per
        // call; a failed read leaves the three keys off (fail soft: a board counter
        // never fails the row).
        [[nodiscard]] std::string wake_lineage_root(const Storage::AgentSessionRow& row)
        {
            return row.lineage_id && !row.lineage_id->empty() ? *row.lineage_id : row.session_id;
        }

        [[nodiscard]] std::optional<std::unordered_map<std::string, Storage::LineageWakeCounts>> batch_wake_counts(
            Storage::Database& db, const std::vector<Storage::AgentSessionRow>& rows)
        {
            std::vector<std::string> roots;
            roots.reserve(rows.size());
            for (const auto& row : rows)
            {
                roots.push_back(wake_lineage_root(row));
            }
            auto counts = Storage::lineage_wake_counts(db, roots);
            if (!counts)
            {
                std::cerr << "Kaarne: lineage wake counts read failed (" << counts.error().message << "); rows carry no wake counters" << std::endl;
                return std::nullopt;
            }
            return std::move(*counts);
        }

        void apply_wake_counts(nlohmann::json& json_row, const Storage::AgentSessionRow& row,
            const std::optional<std::unordered_map<std::string, Storage::LineageWakeCounts>>& counts)
        {
            if (!counts)
            {
                return;
            }
            const auto found = counts->find(wake_lineage_root(row));
            const Storage::LineageWakeCounts value = found == counts->end() ? Storage::LineageWakeCounts{} : found->second;
            json_row["wakeCount"] = value.wakes;
            json_row["noOpWakeCount"] = value.noop_wakes;
            json_row["daemonHandoffCount"] = value.daemon_handoffs;
        }

        // The `release` a session row carries: null, or
        // {goalId, tag, title, status, stageId, stageTitle, stageStatus}
        // (the stage fields null when the origin resolves to no stage).
        // Resolved from the session's ORIGIN (the `spawned` work_link the row
        // already carries as `origin`): a task -> COALESCE(task.goal_id,
        // plan.goal_id) with task.stage_id else the plan's default stage; a
        // plan -> the plan's own goal and stage; a question -> its plan's.
        // The stage counts only if it belongs to the resolved goal (the same
        // rule ChangeStore and the stage gate math use -- a task split to
        // another goal does not carry the plan's stage). A session with no
        // origin, a loose todo or question with no goal, or a read failure
        // is null (fail soft: a new field never fails the board row).
        // One lookup per distinct origin per call: `cache` is the request's
        // memo, so a board of forty workers on five tasks asks five times.
        using ReleaseOriginCache = std::unordered_map<std::string, nlohmann::json>;

        [[nodiscard]] nlohmann::json resolve_release_for_origin(Storage::Database& db, const std::string& kind, const std::string& id)
        {
            // The per-kind SELECT lives
            // in WorkStore (find_release_for_origin); nullopt = null, as before.
            auto found = Storage::find_release_for_origin(db, kind, id);
            if (!found)
            {
                return nullptr;
            }
            const auto text_or_null = [](std::string value) {
                return value.empty() ? nlohmann::json(nullptr) : nlohmann::json(std::move(value));
            };
            return nlohmann::json{
                {"goalId", found->goal_id},
                {"tag", text_or_null(found->tag)},
                {"title", found->title},
                {"status", found->status},
                {"stageId", text_or_null(found->stage_id)},
                {"stageTitle", text_or_null(found->stage_title)},
                {"stageStatus", text_or_null(found->stage_status)},
            };
        }

        void apply_release_field(Storage::Database& db, nlohmann::json& json_row, ReleaseOriginCache& cache)
        {
            nlohmann::json release = nullptr;
            const auto& origin = json_row.at("origin");
            if (origin.is_object() && origin.contains("kind") && origin.contains("id") && origin.at("kind").is_string() &&
                origin.at("id").is_string())
            {
                const std::string kind = origin.at("kind").get<std::string>();
                const std::string id = origin.at("id").get<std::string>();
                const std::string key = kind + ":" + id;
                auto found = cache.find(key);
                if (found == cache.end())
                {
                    found = cache.emplace(key, resolve_release_for_origin(db, kind, id)).first;
                }
                release = found->second;
            }
            json_row["release"] = std::move(release);
        }

        // Storage timestamps are "YYYY-MM-DD HH:MM:SS" UTC (datetime('now')
        // and TaskRegistry's now_iso alike) — one character swap and a
        // suffix make the ISO-8601 shape the mock specifies and every
        // browser's Date() parses unambiguously. Empty in -> JSON null (an
        // absent revoked_at, a never-set created_at). Same helper as
        // ApiRoutes.cpp's own (duplicated, not shared — five lines isn't
        // worth a third header just to avoid one copy).
        [[nodiscard]] nlohmann::json iso_or_null(std::string stored)
        {
            if (stored.empty())
            {
                return nullptr;
            }
            if (auto space = stored.find(' '); space != std::string::npos)
            {
                stored[space] = 'T';
                stored += 'Z';
            }
            return stored;
        }

        // Which Claude rows get the API-error lookup (two
        // bounded transcript scans). Live rows (running/sleeping: at most max_running_sessions of them) always;
        // an exited/killed row only while its last activity is within kClaudeApiErrorRecentHours, which is when an
        // error is still news. updated_at is the store's "YYYY-MM-DD HH:MM:SS" UTC text, so it compares as text.
        constexpr int kClaudeApiErrorRecentHours = 6;
        [[nodiscard]] bool claude_api_error_row_wanted(const Storage::AgentSessionRow& row)
        {
            const auto key = row.harness.empty() ? std::optional<std::string_view>("claude_code") : Orchestrator::normalize_harness_key(row.harness);
            if (!key || *key != "claude_code")
            {
                return false;
            }
            if (row.status == "running" || row.status == "sleeping")
            {
                return true;
            }
            const std::time_t cutoff = std::time(nullptr) - static_cast<std::time_t>(kClaudeApiErrorRecentHours) * 3600;
            std::tm utc{};
            if (!Platform::utc_tm(cutoff, utc))
            {
                return false;
            }
            char buffer[32] = {};
            std::strftime(buffer, sizeof(buffer), "%Y-%m-%d %H:%M:%S", &utc);
            return row.updated_at >= buffer;
        }

        // `needsInput` exposes AgentSessionRegistry::needs_input as a field on
        // the list response — see that method's own
        // comment for the exact definition; always false for a session
        // this server-process's registry never spawned (e.g. read back
        // after a kaarned restart), which is the honest answer, not a
        // guess.
        //
        // `ancestry` is precomputed by the caller (Storage::
        // compute_session_ancestry, ONE query for a whole listed set, not
        // per row) and looked up here by row.session_id; a miss (should
        // only ever happen for a corrupt/unlinked id) defaults to
        // "depth 0, root = self" rather than fabricating a chain.
        [[nodiscard]] std::expected<nlohmann::json, Error> agent_session_row_json_impl(
            Storage::Database& db, const Storage::AgentSessionRow& row,
            const std::unordered_map<std::string, bool>& live_sessions,
            const std::unordered_map<std::string, Storage::SessionAncestry>& ancestry,
            const std::unordered_map<std::int64_t, std::optional<Storage::RepoSummary>>& repo_cache,
            const std::unordered_map<std::int64_t, std::optional<Storage::WorkspaceSummary>>& workspace_cache,
            const std::unordered_map<std::string, std::vector<Storage::BacklinkRow>>& backlinks_cache,
            const std::unordered_map<std::string, std::string>& git_config_drift_cache,
            const std::unordered_map<std::string, Storage::AgentPermissionDenialSummary>& permission_denial_cache,
            const std::unordered_map<std::string, Storage::ClaudeTurnFacts>* claude_turn_cache,
            const Storage::AutoResumeSettings* auto_resume_settings)
        {
            nlohmann::json repo = nullptr;
            if (row.repo_id)
            {
                // Looked up from the caller's own batch_repo_summaries()
                // result instead of a fresh
                // find_repo_summary call per row — see that function's own
                // comment. A miss (shouldn't happen — both callers below
                // seed this cache from the exact same rows they pass here)
                // degrades to "no repo," the same honest default a real
                // not-found repo_id already produces.
                if (auto found = repo_cache.find(*row.repo_id); found != repo_cache.end() && found->second.has_value())
                {
                    repo = agent_session_repo_ref_json(*found->second);
                }
            }
            // v103: the launch scope's
            // repo, same reference shape; null for a workspace-only scope,
            // every pre-v103 row, and a scope repo since removed.
            nlohmann::json scope_repo = nullptr;
            if (row.scope_repo_id)
            {
                if (auto found = repo_cache.find(*row.scope_repo_id); found != repo_cache.end() && found->second.has_value())
                {
                    scope_repo = agent_session_repo_ref_json(*found->second);
                }
            }

            // Every row gains workspaceId/workspaceSlug so a global (cross-
            // workspace) listing lets its consumers tell rows from different
            // workspaces apart; row.workspace_id already exists on every
            // AgentSessionRow (required at birth, AgentSessionProvenance's own
            // field), this only adds the slug lookup. A workspace can't be
            // deleted while sessions still reference it (agent_session.
            // workspace_id's own FK), so nullopt here is not an expected
            // outcome, just handled the same "absence is a normal answer" way
            // as everything else in this function rather than assumed.
            // batch_workspace_summaries() cache lookup, not
            // a fresh find_workspace_summary call per row (same reasoning as
            // repo_cache above) — a `?workspace=all` listing spans at most a
            // handful of distinct workspace_ids regardless of row count.
            nlohmann::json workspace_slug = nullptr;
            if (auto found = workspace_cache.find(row.workspace_id); found != workspace_cache.end() && found->second.has_value())
            {
                workspace_slug = found->second->slug;
            }

            // batch_session_backlinks() cache lookup — see
            // that function's own comment for why this one DOES need a real
            // batched query (every row's session_id is its own distinct
            // target, so per-id caching like repo/workspace above can't help
            // here). A miss (no entry for this session_id) means "no
            // backlinks," the same empty result list_backlinks itself would
            // give for a session nothing points at.
            static const std::vector<Storage::BacklinkRow> kNoBacklinks;
            const std::vector<Storage::BacklinkRow>& backlinks = [&]() -> const std::vector<Storage::BacklinkRow>& {
                if (auto found = backlinks_cache.find(row.session_id); found != backlinks_cache.end())
                {
                    return found->second;
                }
                return kNoBacklinks;
            }();
            nlohmann::json origin = nullptr;
            // The board's delegation tree needs to
            // know which OTHER SESSION (if any) launched this one, distinct
            // from `origin` above (a WORK ITEM this session was launched
            // from, relation="spawned") — orchestrator(action="launch")
            // writes relation="spawned_by" (ToolsOrchestrator.cpp) for
            // exactly this, a deliberately different relation string so the
            // two never collide in the same backlinks scan. A flat list of
            // rows each carrying their own `spawnedBySessionId` is enough for
            // the frontend to reconstruct the whole tree client-side — no
            // separate tree endpoint needed.
            nlohmann::json spawned_by_session_id = nullptr;
            for (const auto& owner : backlinks)
            {
                if (owner.relation == "spawned" && origin.is_null())
                {
                    origin = nlohmann::json{
                        {"kind", owner.owner_kind},
                        {"id", owner.owner_id},
                        {"title", owner.owner_title},
                        {"planId", owner.owner_plan_id.empty() ? nlohmann::json(nullptr) : nlohmann::json(owner.owner_plan_id)},
                    };
                }
                else if (owner.owner_kind == "session" && owner.relation == "spawned_by" && spawned_by_session_id.is_null())
                {
                    spawned_by_session_id = owner.owner_id;
                }
            }

            // Session resume plan — a "running" row with no
            // live registry entry is a lie the board would otherwise keep
            // showing forever (the registry is in-memory; ANY kaarned restart
            // orphans every row that was genuinely running at the time).
            // `resumable` is honest either way: true only when there's
            // actually something to resume WITH (an external_session_id
            // captured before the process disappeared) — a row with neither a
            // live process nor a captured id is just dead.
            //
            // status == "exited" is included alongside
            // "running" here now that Server::create() actively reconciles a
            // genuinely-orphaned local "running" row to "exited" at every real
            // kaarned startup (see its own comment): without this, the exact
            // row this whole feature exists for would flip from "lying
            // running, resumable" to "honestly exited, NOT resumable" the
            // moment kaarned restarted — the resume affordance would vanish
            // right when it becomes reachable. "killed" is deliberately still
            // excluded: that status only ever comes from a human/tool
            // explicitly stopping the session (AgentSessionRegistry::stop(),
            // the /kill route), and that deliberate intent shouldn't be
            // second-guessed with a "resume" offer.
            // `live_sessions` is ONE
            // registry snapshot the caller (agent_session_row_json/
            // agent_session_rows_json below) takes per call via
            // AgentSessionRegistry::snapshot_live_sessions(), not a fresh
            // find()/needs_input() registry-mutex round trip per row (see
            // that method's own header comment for the lock-acquisition
            // cost this replaces). A miss is the
            // same honest "not live" default find() already gave.
            const auto live_it = live_sessions.find(row.session_id);
            const bool has_live_process = live_it != live_sessions.end();
            // A sleeper has no process by definition; its
            // conversation is what a wake resumes.
            const bool resumable = (row.status == "running" || row.status == "exited" || row.status == "sleeping") && !has_live_process &&
                !row.external_session_id.empty();

            // How many wake events wait for a sleeper. Only a
            // sleeping row pays the query (a board has few, and only they read it).
            std::int64_t ready_event_count = 0;
            if (row.status == "sleeping")
            {
                auto ready = Storage::count_ready_wake_events(db, Storage::WakeTarget::session(row.session_id));
                if (!ready)
                {
                    return std::unexpected(ready.error());
                }
                ready_event_count = *ready;
            }

            // Offline reconciliation: `resumable`
            // above means "spawn a NEW local process with --resume" — flatly
            // wrong for a runner-owned session, whose repo checkout typically
            // doesn't even exist on THIS machine. `runnerStale` is the honest,
            // orthogonal signal for that case instead: a "running" row whose
            // OWNING runner hasn't heartbeated recently
            // (RunnerStore::is_runner_stale). "local" and unassigned sessions
            // are never stale by this definition — there is no separate
            // machine to lose contact with.
            bool runner_stale = false;
            if (row.status == "running" && !row.runner.empty() && row.runner != "local")
            {
                auto stale = Storage::is_runner_stale(db, row.runner, Storage::kDefaultHeartbeatStaleSeconds);
                if (!stale)
                {
                    return std::unexpected(stale.error());
                }
                runner_stale = *stale;
            }

            // Rides the raised_by link — the backlinks fetch above already carries every work_link
            // targeting this session, `owner_status` included (BacklinkRow's
            // own field), so this is a filter over data already in hand, not a
            // second query. Counts every STILL-OPEN question this session
            // raised, regardless of whether it's also `origin`'s own front-most
            // owner (a session can raise more than one question after the one
            // that spawned it).
            int open_question_count = 0;
            for (const auto& link : backlinks)
            {
                if (link.owner_kind == "question" && link.relation == "raised_by" && link.owner_status == "open")
                {
                    ++open_question_count;
                }
            }

            // A
            // miss here (no entry for this row's own session_id) means the
            // caller's `ancestry` map wasn't seeded for this id, which
            // shouldn't happen for anything built via agent_session_row_json/
            // agent_session_rows_json below (both always seed every row they
            // return); the honest default is "depth 0, root = self" rather
            // than a fabricated chain.
            Storage::SessionAncestry session_ancestry{.depth = 0, .root_session_id = row.session_id};
            if (auto found = ancestry.find(row.session_id); found != ancestry.end())
            {
                session_ancestry = found->second;
            }

            // This
            // used to be one `nlohmann::json{ {...}, {...}, ... }`
            // initializer-list construction; THIS per-row object build, not
            // any DB query, was the dominant remaining cost after batching
            // repo/workspace/backlinks above
            // (an nlohmann::json initializer-list constructs each {key,value}
            // as its own two-element json array first, then re-scans the
            // whole list detecting "is this an object-shaped pair," a real
            // cost multiplied by 25 fields on every row).
            // Direct member assignment on a pre-sized json::object() skips
            // that detection pass entirely. Field set, values, and order are UNCHANGED; this
            // is a construction-mechanism change only.
            nlohmann::json result = nlohmann::json::object();
            result["sessionId"] = row.session_id;
            // Every row carries its own
            // workspace now, board/rail/MCP-tool alike, so a
            // cross-workspace (`?workspace=all`) listing lets its
            // consumers tell rows from different workspaces apart.
            result["workspaceId"] = row.workspace_id;
            result["workspaceSlug"] = workspace_slug;
            result["repo"] = repo;
            result["scopeRepo"] = scope_repo;
            result["status"] = row.status;
            result["resumable"] = resumable;
            // Null / 0 for a session that is not asleep.
            result["sleptAt"] = row.slept_at.empty() ? nlohmann::json(nullptr) : nlohmann::json(iso_or_null(row.slept_at));
            result["sleepRequestedAt"] = row.sleep_requested_at.empty() ? nlohmann::json(nullptr) : nlohmann::json(iso_or_null(row.sleep_requested_at));
            result["readyEventCount"] = ready_event_count;
            // The chart binding at launch; null / [] with no chart.
            result["orgChartId"] = row.org_chart_id ? nlohmann::json(*row.org_chart_id) : nlohmann::json(nullptr);
            result["orgChartRevision"] = row.org_chart_id ? nlohmann::json(row.org_chart_revision) : nlohmann::json(nullptr);
            result["orgNode"] = row.org_node.empty() ? nlohmann::json(nullptr) : nlohmann::json(row.org_node);
            // Who put the session on its node after its launch and when; null for a binding
            // made at launch (and for no binding). A rotation successor carries its predecessor's.
            result["orgBoundBy"] = row.org_bound_by.empty() ? nlohmann::json(nullptr) : nlohmann::json(row.org_bound_by);
            result["orgBoundAt"] = row.org_bound_at.empty() ? nlohmann::json(nullptr) : nlohmann::json(iso_or_null(row.org_bound_at));
            // The auto-resume record, from the row read itself (no
            // extra query); null while nothing of it is recorded.
            result["apiResume"] = nullptr;
            if (row.api_resume_state || row.api_resume_attempts != 0 || row.api_resume_class || row.api_resume_next_at || row.api_resume_last_error)
            {
                const auto text_or_null = [](const std::optional<std::string>& value) {
                    return value ? nlohmann::json(*value) : nlohmann::json(nullptr);
                };
                result["apiResume"] = nlohmann::json{
                    {"state", text_or_null(row.api_resume_state)},
                    {"attempts", row.api_resume_attempts},
                    {"class", text_or_null(row.api_resume_class)},
                    {"nextAt", iso_or_null(row.api_resume_next_at.value_or(""))},
                    {"lastError", text_or_null(row.api_resume_last_error)},
                };
                // The episode's ceiling, from the auto-resume instance settings through the same
                // function the pass schedules with: the class's attempt count. Null when the settings are not at
                // hand (a failed read) or the record names no class.
                result["apiResume"]["maxAttempts"] = nullptr;
                if (auto_resume_settings != nullptr && row.api_resume_class)
                {
                    namespace TE = Storage::TranscriptEvents;
                    for (const auto cls : {TE::ApiErrorClass::overloaded, TE::ApiErrorClass::server, TE::ApiErrorClass::network,
                                           TE::ApiErrorClass::rate_limit, TE::ApiErrorClass::usage_cap, TE::ApiErrorClass::auth,
                                           TE::ApiErrorClass::bad_request, TE::ApiErrorClass::unknown})
                    {
                        if (TE::api_error_class_name(cls) == *row.api_resume_class)
                        {
                            result["apiResume"]["maxAttempts"] = Tools::api_resume_max_attempts(cls, *auto_resume_settings);
                            break;
                        }
                    }
                }
            }
            result["chartWarnings"] = row.org_chart_warnings.empty() ? nlohmann::json::array()
                                                                     : nlohmann::json::parse(row.org_chart_warnings, nullptr, false);
            result["runnerStale"] = runner_stale;
            result["title"] = row.title.empty() ? nlohmann::json(nullptr) : nlohmann::json(row.title);
            result["harness"] = row.harness.empty() ? nlohmann::json(nullptr) : nlohmann::json(row.harness);
            // `harness` above stays the
            // stored spelling (legacy rows say "claude-code"); `harnessKey` is
            // the registry key it resolves to (empty/legacy = claude_code, an
            // unrecognised value = null) and `capabilities` the token set the
            // web greys controls against ([] for an unknown harness).
            {
                const auto normalized_harness = row.harness.empty()
                    ? std::optional<std::string_view>("claude_code")
                    : Orchestrator::normalize_harness_key(row.harness);
                result["harnessKey"] = normalized_harness ? nlohmann::json(std::string(*normalized_harness)) : nlohmann::json(nullptr);
                result["capabilities"] = Orchestrator::harness_capability_list(row.harness);
            }
            result["runner"] = row.runner.empty() ? nlohmann::json(nullptr) : nlohmann::json(row.runner);
            result["externalSessionId"] =
                row.external_session_id.empty() ? nlohmann::json(nullptr) : nlohmann::json(row.external_session_id);
            result["origin"] = origin;
            result["spawnedBySessionId"] = spawned_by_session_id;
            // Same value as spawnedBySessionId, under the
            // name that reads better next to depth/rootSessionId; kept as
            // an alias rather than a rename so no existing consumer that
            // already reads spawnedBySessionId breaks.
            result["parentSessionId"] = spawned_by_session_id;
            // 0 = root/operator-launched; the top-of-chain ancestor's
            // own id, which is this row's own sessionId when depth == 0.
            // Computed by Storage::compute_session_ancestry, a single
            // recursive CTE over the WHOLE listed set (see that function
            // and agent_session_rows_json below) — never a per-row walk.
            result["depth"] = session_ancestry.depth;
            result["rootSessionId"] = session_ancestry.root_session_id;
            result["needsInput"] = has_live_process && live_it->second;
            result["openQuestionCount"] = open_question_count;
            result["createdAt"] = iso_or_null(row.created_at);
            result["updatedAt"] = iso_or_null(row.updated_at);
            result["closedAt"] = iso_or_null(row.closed_at);
            result["exitCode"] = row.exit_code ? nlohmann::json(*row.exit_code) : nlohmann::json(nullptr);
            // v30 launch settings — null = the flag was omitted at spawn
            // (the CLI's own default applied). The composer reads these to
            // SHOW what a session actually runs with.
            result["model"] = row.model.empty() ? nlohmann::json(nullptr) : nlohmann::json(row.model);
            result["permissionMode"] = row.permission_mode.empty() ? nlohmann::json(nullptr) : nlohmann::json(row.permission_mode);
            result["effort"] = row.effort.empty() ? nlohmann::json(nullptr) : nlohmann::json(row.effort);
            // Whether this session was
            // launched with --permission-prompt-tool wired (a real "ask"
            // rule match surfaces a pending request instead of silently
            // denying). Never null, unlike model/permissionMode/effort
            // above -- this is a plain boolean the profile/launch resolved
            // to one way or the other, not an omitted CLI flag with its
            // own "unset" reading. The row is the truth a human reads (a human can
            // override it from the board).
            result["permissionPrompts"] = row.enable_permission_prompts;
            // v31 — the resolved directory this session actually launched
            // into; null only for a pre-v31 row. What the resume route
            // respawns into.
            result["workingDir"] = row.working_dir.empty() ? nlohmann::json(nullptr) : nlohmann::json(row.working_dir);
            // v37, renamed v38 — the session-lifetime
            // endpoint binding; null = ambient-default launch (or a
            // pre-v37 row). The composer shows it as part of the locked
            // settings.
            result["endpointId"] = row.endpoint_id.empty() ? nlohmann::json(nullptr) : nlohmann::json(row.endpoint_id);
            // The session-lifetime credential
            // binding, AS WHOM alongside endpointId's WHERE; null = no
            // explicit credential chosen (the legacy ambient/endpoint-keyed-
            // secret path).
            result["credentialId"] = row.credential_id.empty() ? nlohmann::json(nullptr) : nlohmann::json(row.credential_id);
            // The defaults are implicit for legacy rows
            // and are omitted so big board listings do not repeat them;
            // a non-default launch binding is visible on the row.
            if (row.instruction_mode != "replace")
            {
                result["instructionMode"] = row.instruction_mode;
            }
            if (!row.launch_context.empty())
            {
                result["launchContext"] = row.launch_context;
            }
            // spawned from the right-rail quick-chat
            // tenant; the board's default view filters these out
            // server-side (AgentSessionFilter::include_quick), this field
            // is what lets the toggled-in view label them.
            result["isQuick"] = row.is_quick;
            // The roster profile's
            // `role` NAME that launched this session; null = ad-hoc/raw-
            // args launch. What the board badges/groups sessions by
            // ("3 implementers, 1 verifier waiting").
            result["role"] = row.role.empty() ? nlohmann::json(nullptr) : nlohmann::json(row.role);
            // v56 — REAL
            // incremental counters, bumped by the SSE
            // relay's own drain path, not recomputed here — a collapsed
            // board card reads these straight off the row instead of
            // fetching the new /outline route just to show "12 turns, 34
            // tool calls, 5 files."
            result["turnCount"] = row.turn_count;
            result["toolCallCount"] = row.tool_call_count;
            result["filesTouched"] = row.files_touched;
            // The per-session
            // report counter orchestrator(action="wait")'s default
            // `until="report"` now baselines against at call-start, and
            // what an explicit `afterReportSeq` argument is compared to.
            // Surfaced here (in addition to `wait`'s own per-tick JSON) so
            // a caller can read a session's CURRENT seq via `get`/
            // `sessions` before issuing a later wait with an explicit
            // baseline.
            result["reportSeq"] = row.report_seq;
            // Cumulative model usage (v82,
            // Storage/UsageIngest.hpp). Always present; all zeros for a
            // harness that reports no usage (codex) or a pre-v82 row.
            result["usage"] = agent_session_usage_json(row.usage);
            // The
            // board-row half of O-h's shared .git/config write detector
            // (Server::run_git_config_watch_pass), alongside the rail
            // notification that task already wired. Null for every
            // ordinary row (no active git_config_drift notification
            // attributed to this session); the raw notification message
            // otherwise — same "a human-readable string or null" shape as
            // `stuckHint` above, so orchestratorBoard.js renders it with
            // the exact same badge convention.
            if (auto found = git_config_drift_cache.find(row.session_id); found != git_config_drift_cache.end())
            {
                result["gitConfigDriftHint"] = found->second;
            }
            else
            {
                result["gitConfigDriftHint"] = nullptr;
            }
            // The "denied by
            // classifier" badge + lastDenial: a miss in the cache (no
            // entry for this row's own session_id) means the session has
            // never been denied by the classifier at all, the same honest
            // "zero, not an error" default Storage::get_permission_denial_
            // summaries' own header comment documents for a missing id.
            // `deniedByClassifier` is a plain derived bool (count > 0) so
            // the board can badge a row without reading denialCount itself.
            {
                Storage::AgentPermissionDenialSummary denial_summary;
                if (auto found = permission_denial_cache.find(row.session_id); found != permission_denial_cache.end())
                {
                    denial_summary = found->second;
                }
                result["denialCount"] = denial_summary.count;
                result["deniedByClassifier"] = denial_summary.count > 0;
                if (denial_summary.last)
                {
                    result["lastDenial"] = nlohmann::json{
                        {"toolName", denial_summary.last->tool_name},
                        {"reason", denial_summary.last->reason ? nlohmann::json(*denial_summary.last->reason) : nlohmann::json(nullptr)},
                        {"timestamp", iso_or_null(denial_summary.last->created_at)},
                    };
                }
                else
                {
                    result["lastDenial"] = nullptr;
                }
            }
            // A Codex turn the provider
            // failed (the adapter's kaarne_event error transcript line, e.g.
            // "model not supported with a ChatGPT account"), until a later turn
            // completes. Null for every other row; only codex rows are looked up.
            result["lastHarnessError"] = nullptr;
            // {attempt, max} while api_retry lines arrive for the running Claude turn (web/views/
            // apiResume.js reads attempt/max); null for every other row.
            result["harnessRetrying"] = nullptr;
            if (Orchestrator::normalize_harness_key(row.harness) == std::optional<std::string_view>("codex"))
            {
                if (auto last_error = Storage::find_last_harness_error(db, row.session_id); last_error && *last_error)
                {
                    // Decoded by the shared
                    // reader -- a kaarne_event `error` / failed `turn_end` (no legacy
                    // Claude-shaped error line is read).
                    if (const auto error = Storage::TranscriptEvents::harness_error_of((*last_error)->body))
                    {
                        result["lastHarnessError"] = nlohmann::json{
                            {"message", error->message},
                            {"turnId", error->turn_id},
                            {"timestamp", iso_or_null((*last_error)->created_at)},
                        };
                    }
                }
                // codex rows only (a Claude row's JSON
                // is unchanged): how the newest turn ended, from the adapter's
                // own outcome lines. outcome: success | interrupted (result line
                // subtype) | error (a failed turn_end or a lost-mid-turn error);
                // null before any turn ended.
                result["lastTurnOutcome"] = nullptr;
                if (auto last_outcome = Storage::find_last_codex_turn_outcome(db, row.session_id); last_outcome && *last_outcome)
                {
                    // A kaarne_event turn_end
                    // (success / error / interrupted) or the legacy Claude
                    // shapes, through the shared reader.
                    if (const auto outcome = Storage::TranscriptEvents::turn_outcome_of((*last_outcome)->body))
                    {
                        result["lastTurnOutcome"] = nlohmann::json{
                            {"outcome", outcome->outcome},
                            {"subtype", outcome->subtype},
                            {"turnId", outcome->turn_id ? nlohmann::json(*outcome->turn_id) : nlohmann::json(nullptr)},
                            {"timestamp", iso_or_null((*last_outcome)->created_at)},
                        };
                    }
                }
            }
            else if (claude_turn_cache ? claude_turn_cache->contains(row.session_id) : claude_api_error_row_wanted(row))
            {
                // A Claude row whose last turn the harness gave up
                // on a model API error. The result line carries no class label in claude 2.1.322, so the class and
                // status come from TranscriptEvents::api_error_of; harnessRetries is the turn's last api_retry attempt
                // (harnessMaxRetries its ceiling). A later normal result retires it, like the codex hint. Only live or
                // recently active rows are looked up: the board lists hundreds of old exited rows.
                // The list path passes claude_turn_cache -- the wanted rows' facts read in one
                // batch (Storage::find_claude_turn_facts_for_sessions) -- and only the single-row read does the two
                // per-row scans. A failed read leaves both fields null, as the per-row reads always did.
                std::optional<Storage::ClaudeApiErrorFacts> api_error;
                std::optional<Storage::TranscriptEventRow> last_outcome;
                std::optional<Storage::ClaudeLiveRetry> live_retry;
                if (claude_turn_cache)
                {
                    const auto& facts = claude_turn_cache->at(row.session_id);
                    api_error = facts.api_error;
                    last_outcome = facts.turn_outcome;
                    live_retry = facts.live_retry;
                }
                else if (auto facts = Storage::find_claude_turn_facts_for_sessions(db, {row.session_id}); facts)
                {
                    // The single-row read takes the same two statements as the batch (one id), so it also sees
                    // the live retry; the facts equal the two per-row scans it replaces.
                    if (const auto found = facts->find(row.session_id); found != facts->end())
                    {
                        api_error = std::move(found->second.api_error);
                        last_outcome = std::move(found->second.turn_outcome);
                        live_retry = std::move(found->second.live_retry);
                    }
                }
                if (live_retry && row.status == "running" && live_retry->attempt >= 1)
                {
                    result["harnessRetrying"] = nlohmann::json{{"attempt", live_retry->attempt}, {"max", live_retry->max}};
                }
                if (api_error)
                {
                    const auto& facts = *api_error;
                    result["lastHarnessError"] = nlohmann::json{
                        {"message", facts.error.text},
                        {"class", std::string(Storage::TranscriptEvents::api_error_class_name(facts.error.cls))},
                        {"status", facts.error.status},
                        {"harnessRetries", facts.retries_attempt},
                        {"harnessMaxRetries", facts.retries_max},
                        {"timestamp", iso_or_null(facts.created_at)},
                    };
                }
                result["lastTurnOutcome"] = nullptr;
                if (last_outcome)
                {
                    if (const auto outcome = Storage::TranscriptEvents::turn_outcome_of(last_outcome->body))
                    {
                        result["lastTurnOutcome"] = nlohmann::json{
                            {"outcome", outcome->outcome},
                            {"subtype", outcome->subtype},
                            {"turnId", outcome->turn_id ? nlohmann::json(*outcome->turn_id) : nlohmann::json(nullptr)},
                            {"timestamp", iso_or_null(last_outcome->created_at)},
                        };
                    }
                }
            }
            return result;
        }

        // A Codex row's `codexPolicy` --
        // {approvalPolicy, sandbox, cliVersion}. Emitted ONLY for codex-harness rows.
        // A Claude row carries its own computed
        // twin, `claudeLaunchOverrides` (apply_claude_launch_overrides below), and
        // otherwise no Codex key -- so a Claude row's JSON gains exactly that one key.
        [[nodiscard]] bool is_codex_harness_row(const Storage::AgentSessionRow& row)
        {
            const auto key = row.harness.empty() ? std::optional<std::string_view>() : Orchestrator::normalize_harness_key(row.harness);
            return key && *key == "codex";
        }

        // A Claude Code row: no harness recorded (every older row) or
        // claude_code/claude-code.
        [[nodiscard]] bool is_claude_harness_row(const Storage::AgentSessionRow& row)
        {
            if (row.harness.empty())
            {
                return true;
            }
            const auto key = Orchestrator::normalize_harness_key(row.harness);
            return key && *key == "claude_code";
        }

        // The decision walks the filesystem (a stat per level and a
        // read+parse of the first .mcp.json found), and
        // a board poll lists up to 500 Claude rows every few seconds, sometimes inside a
        // writer job. So it is memoized per working_dir for kClaudeDecisionTtl: the field
        // is at most that stale. Leaf mutex: only map operations run under it -- the
        // walk itself runs outside, and nothing else is called while it is held.
        constexpr std::chrono::seconds kClaudeDecisionTtl{10};
        constexpr std::size_t kClaudeDecisionCacheMax = 4096;

        [[nodiscard]] Orchestrator::ClaudeLaunchOverridesDecision cached_claude_launch_decision(const std::string& working_dir)
        {
            struct Entry
            {
                Orchestrator::ClaudeLaunchOverridesDecision decision;
                std::chrono::steady_clock::time_point at;
            };
            static std::mutex mutex;
            static std::unordered_map<std::string, Entry> cache;
            const auto now = std::chrono::steady_clock::now();
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (const auto hit = cache.find(working_dir); hit != cache.end() && now - hit->second.at < kClaudeDecisionTtl)
                {
                    return hit->second.decision;
                }
            }
            auto decision = Orchestrator::decide_claude_launch_overrides(path_from_utf8(working_dir));
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (cache.size() >= kClaudeDecisionCacheMax)
                {
                    cache.clear();
                }
                cache[working_dir] = Entry{decision, now};
            }
            return decision;
        }

        // COMPUTED, no column (mirrors codexLaunchOverrides) --
        // the same decision every Claude spawn (launch/resume/respawn) makes for this
        // directory: injected = no .mcp.json declaring mcpServers.kaarne from
        // working_dir upward, so the session runs on Kaarne's --mcp-config entry. It
        // reflects the directory's CURRENT state (at most kClaudeDecisionTtl old), not
        // the launch-time state. null when the row has no working_dir. Claude rows only.
        void apply_claude_launch_overrides(nlohmann::json& row_json, const Storage::AgentSessionRow& row)
        {
            if (!is_claude_harness_row(row))
            {
                return;
            }
            if (row.working_dir.empty())
            {
                row_json["claudeLaunchOverrides"] = nullptr;
                return;
            }
            const auto decision = cached_claude_launch_decision(row.working_dir);
            row_json["claudeLaunchOverrides"] = nlohmann::json{{"injected", decision.inject},
                {"configPath", decision.inject ? nlohmann::json(nullptr) : nlohmann::json(utf8_string(decision.existing_config))}};
        }

        [[nodiscard]] nlohmann::json optional_text_json(const std::optional<std::string>& value)
        {
            return value && !value->empty() ? nlohmann::json(*value) : nlohmann::json(nullptr);
        }

        // The PERSISTED columns -- what an exited row
        // ran with, and all a nested stdio process / the snapshot (board-poll) path
        // can see, since neither has the live adapter. null when the row recorded
        // none of them (a pre-v93 codex row).
        void apply_stored_codex_policy(nlohmann::json& row_json, const Storage::AgentSessionRow& row)
        {
            if (!is_codex_harness_row(row))
            {
                return;
            }
            // The pending approval
            // requests of the LIVE adapter -- no column, so null on this path;
            // apply_codex_policy overlays it (and needsInput) from the registry,
            // and a nested caller's orchestrator get/sessions/wait from the
            // daemon's adapter. Codex rows only: a Claude row never carries it.
            row_json["pendingApproval"] = nullptr;
            // COMPUTED, no column -- the same decision every
            // Codex spawn (launch/resume/respawn) makes for this directory.
            // Every session uses the `-c` overlay; configPath reports an
            // existing owner file when found (it is never rewritten here).
            // null when the row has no working_dir or no Kaarne config file.
            if (row.working_dir.empty())
            {
                row_json["codexLaunchOverrides"] = nullptr;
            }
            else
            {
                const auto decision = Orchestrator::decide_codex_launch_overrides(path_from_utf8(row.working_dir));
                row_json["codexLaunchOverrides"] = nlohmann::json{{"injected", decision.inject},
                    {"configPath", decision.existing_config.empty() ? nlohmann::json(nullptr)
                                                                     : nlohmann::json(utf8_string(decision.existing_config))}};
            }
            // LIVE adapter only (no column) -- null here; the
            // registry-visible path overlays them from the running adapter.
            row_json["codexInstructionSources"] = nullptr;
            row_json["codexMcp"] = nullptr;
            if (!row.codex_approval_policy && !row.codex_sandbox && !row.codex_cli_version)
            {
                row_json["codexPolicy"] = nullptr;
                return;
            }
            row_json["codexPolicy"] = nlohmann::json{{"approvalPolicy", optional_text_json(row.codex_approval_policy)},
                {"sandbox", optional_text_json(row.codex_sandbox)}, {"cliVersion", optional_text_json(row.codex_cli_version)}};
        }

        // The registry-visible path: the stored columns first, then the LIVE adapter
        // (what the process was really started with) overlays them when this
        // registry has one -- the delivery worker persists the same values, so the
        // two agree once its write landed; the live value only leads by that write
        // (a cliVersion the adapter knows but the row does not have yet).
        void apply_codex_policy(
            nlohmann::json& row_json, const Storage::AgentSessionRow& row, Orchestrator::AgentSessionRegistry& registry)
        {
            if (!is_codex_harness_row(row))
            {
                return;
            }
            apply_stored_codex_policy(row_json, row);
            // session_harness() releases the registry mutex before it returns;
            // launch_facts() is the adapter's leaf call -- no lock nesting here.
            if (const auto harness = registry.session_harness(row.session_id))
            {
                // A failed live adapter's own terminal
                // error (the same text as its kaarne_event error line) -- never
                // lost to find_last_harness_error's recent-chunk window while the
                // adapter exists. A failed adapter runs no later turn, so nothing
                // can supersede it. Leaf call, same as launch_facts() below.
                if (const auto codex = std::dynamic_pointer_cast<Orchestrator::CodexSessionHarness>(harness))
                {
                    // A pending approval request IS a pending
                    // question -- the turn waits on it, so the idle-between-
                    // turns needsInput above is false; this makes it true.
                    // Leaf call (pending_approvals), same as terminal_failure.
                    if (auto pending = Orchestrator::codex_pending_approval_field(
                            Orchestrator::codex_pending_briefs_json(codex->pending_approvals()));
                        !pending.is_null())
                    {
                        row_json["pendingApproval"] = std::move(pending);
                        row_json["needsInput"] = true;
                    }
                    if (const auto failure = codex->terminal_failure())
                    {
                        row_json["lastHarnessError"] = nlohmann::json{
                            {"message", failure->message},
                            {"turnId", failure->turn_id},
                            {"timestamp", iso_or_null(failure->at)},
                        };
                    }
                    // Kaarne-server item/completed frames this adapter
                    // saw and ignored as receipts, by reason. Live adapter only (no
                    // schema): an exited session's numbers are in its
                    // codex-receipt-timeout log line. Leaf call, as above.
                    if (codex->tracks_tool_result_receipts())
                    {
                        const auto ignored = codex->tool_result_receipt_diagnostics().ignored;
                        row_json["receiptFramesIgnored"] = nlohmann::json{
                            {"notCompleted", ignored.not_completed},
                            {"error", ignored.error},
                            {"missingMeta", ignored.missing_meta},
                            {"notWait", ignored.not_wait},
                        };
                    }
                }
                if (const auto facts = harness->launch_facts())
                {
                    nlohmann::json policy = nlohmann::json::object();
                    policy["approvalPolicy"] = facts->approval_policy;
                    policy["sandbox"] = facts->sandbox;
                    // A live adapter with no version yet (a respawn before its
                    // handshake) shows null, never the row's value -- that is the PREVIOUS
                    // process's, and the delivery worker clears it on its first pass.
                    policy["cliVersion"] = facts->cli_version.empty() ? nlohmann::json(nullptr) : nlohmann::json(facts->cli_version);
                    // What the app-server APPLIED (its thread/start|resume
                    // response), beside what Kaarne asked for above; absent until the thread opened.
                    const auto observed = std::dynamic_pointer_cast<Orchestrator::CodexSessionHarness>(harness);
                    const auto start = observed ? observed->start_observation() : Orchestrator::CodexSessionHarness::StartObservation{};
                    if (!start.applied_approval_policy.empty())
                    {
                        policy["appliedApprovalPolicy"] = start.applied_approval_policy;
                    }
                    if (!start.applied_sandbox.empty())
                    {
                        policy["appliedSandbox"] = start.applied_sandbox;
                    }
                    row_json["codexPolicy"] = std::move(policy);
                    if (start.thread_opened)
                    {
                        row_json["codexInstructionSources"] = start.instruction_sources;
                        if (start.mcp_kaarne.empty())
                        {
                            row_json["codexMcp"] = nullptr;
                        }
                        else
                        {
                            row_json["codexMcp"] = nlohmann::json{{std::string(Brand::kMcpConfigKey), start.mcp_kaarne},
                                {"error", start.mcp_error.empty() ? nlohmann::json(nullptr) : nlohmann::json(start.mcp_error)}};
                        }
                    }
                }
            }
        }
    } // namespace

    std::expected<nlohmann::json, Error> agent_session_row_json(
        Storage::Database& db, const Storage::AgentSessionRow& row, Orchestrator::AgentSessionRegistry& registry)
    {
        auto ancestry = Storage::compute_session_ancestry(db, {row.session_id});
        if (!ancestry)
        {
            return std::unexpected(ancestry.error());
        }
        // Single-row caller: batch_*_summaries/batch_session_backlinks over
        // a one-element vector still does exactly the same one-query-each
        // work find_repo_summary/find_workspace_summary/list_backlinks did
        // directly before the batching — no behavior change for this
        // path, just the shared cache-building code the batch path below
        // also uses.
        const std::vector<Storage::AgentSessionRow> one_row{row};
        auto repo_cache = batch_repo_summaries(db, one_row);
        if (!repo_cache)
        {
            return std::unexpected(repo_cache.error());
        }
        auto workspace_cache = batch_workspace_summaries(db, one_row);
        if (!workspace_cache)
        {
            return std::unexpected(workspace_cache.error());
        }
        auto backlinks_cache = batch_session_backlinks(db, {row.session_id});
        if (!backlinks_cache)
        {
            return std::unexpected(backlinks_cache.error());
        }
        auto git_config_drift_cache = batch_git_config_drift_notifications(db, {row.session_id});
        if (!git_config_drift_cache)
        {
            return std::unexpected(git_config_drift_cache.error());
        }
        auto permission_denial_cache = batch_permission_denial_summaries(db, {row.session_id});
        if (!permission_denial_cache)
        {
            return std::unexpected(permission_denial_cache.error());
        }
        // One snapshot even for the single-row path, so
        // agent_session_row_json_impl has exactly one shape to read
        // live-process state from regardless of caller.
        const auto live_sessions = registry.snapshot_live_sessions();
        // The auto-resume settings are read only for a row that carries an auto-resume record.
        std::optional<Storage::AutoResumeSettings> auto_resume_settings;
        if (row.api_resume_state || row.api_resume_class)
        {
            if (auto settings = Storage::get_instance_auto_resume_settings(db))
            {
                auto_resume_settings = std::move(*settings);
            }
        }
        auto json_row = agent_session_row_json_impl(
            db, row, live_sessions, *ancestry, *repo_cache, *workspace_cache, *backlinks_cache, *git_config_drift_cache,
            *permission_denial_cache, nullptr, auto_resume_settings ? &*auto_resume_settings : nullptr);
        if (!json_row)
        {
            return json_row;
        }
        auto unacked_cache = Storage::unacked_inbound_summaries_for_sessions(db, {row.session_id});
        if (!unacked_cache)
        {
            return std::unexpected(unacked_cache.error());
        }
        apply_unacked_inbound(*json_row, row.session_id, *unacked_cache);
        auto successors = batch_rotation_successors(db, {row.session_id});
        if (!successors)
        {
            return std::unexpected(successors.error());
        }
        apply_rotation_fields(*json_row, row, *successors);
        apply_wake_counts(*json_row, row, batch_wake_counts(db, one_row));
        apply_binding_fields(db, *json_row, row);
        apply_endpoint_label(db, *json_row, row);
        auto unresolved = unresolved_delivery_attempt_counts(db, {row.session_id});
        if (!unresolved)
        {
            return std::unexpected(unresolved.error());
        }
        apply_unresolved_delivery_attempts(*json_row, row.session_id, *unresolved);
        ReleaseOriginCache release_cache; // one row: nothing to memoize across
        apply_release_field(db, *json_row, release_cache);
        {
            auto lead_down = batch_unlisted_lead_down(db, one_row, *backlinks_cache);
            if (!lead_down)
            {
                return std::unexpected(lead_down.error());
            }
            apply_lead_down(*json_row, {}, *lead_down);
        }
        apply_codex_policy(*json_row, row, registry);
        apply_claude_launch_overrides(*json_row, row);
        return json_row;
    }

    std::expected<std::optional<std::string>, Error> rotation_successor_id(Storage::Database& db, const std::string& session_id)
    {
        auto successors = batch_rotation_successors(db, {session_id});
        if (!successors)
        {
            return std::unexpected(successors.error());
        }
        if (auto found = successors->find(session_id); found != successors->end())
        {
            return std::optional<std::string>(found->second);
        }
        return std::optional<std::string>();
    }

    std::expected<nlohmann::json, Error> lead_down_for_session(Storage::Database& db, const std::string& session_id)
    {
        auto backlinks = Storage::list_backlinks(db, "session", session_id);
        if (!backlinks)
        {
            return std::unexpected(backlinks.error());
        }
        for (const auto& owner : *backlinks)
        {
            if (owner.owner_kind != "session" || owner.relation != "spawned_by")
            {
                continue;
            }
            auto parent = Storage::get_agent_session(db, owner.owner_id);
            if (!parent)
            {
                return std::unexpected(parent.error());
            }
            return parent->has_value() ? lead_down_of(**parent) : nlohmann::json(nullptr);
        }
        return nlohmann::json(nullptr);
    }

    std::expected<nlohmann::json, Error> lineage_block_json(Storage::Database& db, const Storage::AgentSessionRow& row)
    {
        if (!row.lineage_id)
        {
            return nlohmann::json(nullptr);
        }
        auto members = Storage::list_lineage(db, *row.lineage_id);
        if (!members)
        {
            return std::unexpected(members.error());
        }
        nlohmann::json sessions = nlohmann::json::array();
        for (const auto& member : *members)
        {
            sessions.push_back(nlohmann::json{
                {"sessionId", member.session_id},
                {"rotationIteration", member.rotation_iteration ? nlohmann::json(*member.rotation_iteration) : nlohmann::json(nullptr)},
                {"status", member.status},
                {"rotatedAtTokens", member.rotated_at_tokens ? nlohmann::json(*member.rotated_at_tokens) : nlohmann::json(nullptr)},
                {"createdAt", iso_or_null(member.created_at)},
            });
        }
        // list_lineage keeps the NEWEST kMaxLineageRows; the oldest kept
        // member still naming a predecessor means older links were cut.
        const bool truncated = !members->empty() && members->front().rotated_from_session_id.has_value();
        return nlohmann::json{
            {"lineageId", *row.lineage_id},
            {"length", static_cast<std::int64_t>(members->size())},
            {"truncated", truncated},
            {"sessions", std::move(sessions)},
        };
    }

    std::expected<std::vector<Storage::AgentSessionRow>, Error> lineage_member_rows(
        Storage::Database& db, const std::string& lineage_id, const Storage::AgentSessionFilter& filter)
    {
        auto members = Storage::list_lineage(db, lineage_id);
        if (!members)
        {
            return std::unexpected(members.error());
        }
        std::vector<Storage::AgentSessionRow> out;
        out.reserve(members->size());
        for (auto& member : *members)
        {
            // The lineage head is its newest member (list_lineage is oldest
            // first and always keeps the head).
            if (filter.heads_only && &member != &members->back())
            {
                continue;
            }
            if (filter.status && member.status != *filter.status)
            {
                continue;
            }
            if (!filter.include_quick && member.is_quick)
            {
                continue;
            }
            out.push_back(std::move(member));
        }
        return out;
    }

    void set_slow_agent_session_rows_json_for_test(bool slow)
    {
        g_slow_agent_session_rows_json_for_test.store(slow, std::memory_order_relaxed);
    }

    nlohmann::json interrupt_record_json(const Orchestrator::AgentSessionRegistry::InterruptRecord& record)
    {
        // Same wall-clock ISO-8601 shape as ToolsOrchestrator.cpp's own
        // system_clock_to_iso (duplicated, not shared — this file's own
        // iso_or_null precedent for a few lines).
        const std::time_t seconds = std::chrono::system_clock::to_time_t(record.at);
        std::tm utc{};
        Platform::utc_tm(seconds, utc);
        char buffer[32] = {};
        std::strftime(buffer, sizeof(buffer), "%Y-%m-%dT%H:%M:%SZ", &utc);
        return nlohmann::json{{"by", record.by}, {"at", std::string(buffer)}, {"message", record.excerpt}};
    }

    nlohmann::json session_last_interrupt_json(Orchestrator::AgentSessionRegistry& registry, const std::string& session_id)
    {
        auto record = registry.last_interrupt(session_id);
        if (!record)
        {
            return nullptr;
        }
        return interrupt_record_json(*record);
    }

    std::expected<nlohmann::json, Error> agent_session_rows_json(
        Storage::Database& db, const std::vector<Storage::AgentSessionRow>& rows,
        const std::unordered_map<std::string, bool>& live_sessions)
    {
        // Test seam only — see this function's own header comment
        // (AgentSessionJson.hpp). Off (false) in every real call.
        if (g_slow_agent_session_rows_json_for_test.load(std::memory_order_relaxed))
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
        }

        std::vector<std::string> ids;
        ids.reserve(rows.size());
        for (const auto& row : rows)
        {
            ids.push_back(row.session_id);
        }
        // ONE recursive CTE for the whole set — the anti-pattern avoided
        // here is every row calling
        // Storage::list_backlinks (or a fresh ancestry
        // walk) on its own, an O(n) queries-for-n-sessions cost that
        // doesn't scale to `?workspace=all`.
        auto ancestry = Storage::compute_session_ancestry(db, ids);
        if (!ancestry)
        {
            return std::unexpected(ancestry.error());
        }

        // The
        // SAME batching discipline as compute_session_ancestry above, now
        // applied to the three per-row lookups agent_session_row_json_impl
        // used to make directly (repo/workspace summaries cached by id,
        // backlinks batched into one query) — see batch_repo_summaries'
        // own comment for the profiling that found these were the actual
        // dominant cost at scale, not the ancestry CTE.
        auto repo_cache = batch_repo_summaries(db, rows);
        if (!repo_cache)
        {
            return std::unexpected(repo_cache.error());
        }
        auto workspace_cache = batch_workspace_summaries(db, rows);
        if (!workspace_cache)
        {
            return std::unexpected(workspace_cache.error());
        }
        auto backlinks_cache = batch_session_backlinks(db, ids);
        if (!backlinks_cache)
        {
            return std::unexpected(backlinks_cache.error());
        }
        auto git_config_drift_cache = batch_git_config_drift_notifications(db, ids);
        if (!git_config_drift_cache)
        {
            return std::unexpected(git_config_drift_cache.error());
        }
        auto permission_denial_cache = batch_permission_denial_summaries(db, ids);
        if (!permission_denial_cache)
        {
            return std::unexpected(permission_denial_cache.error());
        }

        // ONE registry snapshot for the
        // WHOLE `rows` set, not a find()+needs_input() registry-mutex round
        // trip per row (see AgentSessionRegistry::snapshot_live_sessions's
        // own header comment) — same "batch the per-row cost" discipline
        // already applied to repo/workspace/backlinks just
        // above. No behaviour change: still resolves to the exact same
        // has_live_process/needsInput answer per row. The
        // actual `registry.snapshot_live_sessions()` call is made
        // BEFORE this function — see the registry-taking overload right
        // below and this function's own header comment for why.

        nlohmann::json out = nlohmann::json::array();
        // `out`'s backing vector would otherwise reallocate-and-copy
        // O(log n) times as it grows to `rows.size()` elements one
        // push_back at a time — cheap insurance, though the
        // per-row JSON-building loop itself (agent_session_row_json_impl's
        // own direct-assignment construction, below) is the larger win.
        // One GROUP BY for the whole listed set, same
        // batching discipline as the caches above.
        auto unacked_cache = Storage::unacked_inbound_summaries_for_sessions(db, ids);
        if (!unacked_cache)
        {
            return std::unexpected(unacked_cache.error());
        }
        auto successors = batch_rotation_successors(db, ids);
        if (!successors)
        {
            return std::unexpected(successors.error());
        }
        auto unresolved_deliveries = unresolved_delivery_attempt_counts(db, ids);
        if (!unresolved_deliveries)
        {
            return std::unexpected(unresolved_deliveries.error());
        }
        const auto wake_counts = batch_wake_counts(db, rows);
        // The Claude rows that get the API-error lookup
        // (claude_api_error_row_wanted, decided ONCE here) read their facts in one batch, not two scans per row.
        // The cache holds exactly the wanted rows, so the impl's branch tests membership; a failed read gives
        // every wanted row null fields, as the per-row reads did on an error.
        std::unordered_map<std::string, Storage::ClaudeTurnFacts> claude_turn_cache;
        {
            std::vector<std::string> wanted;
            for (const auto& row : rows)
            {
                if (!is_codex_harness_row(row) && claude_api_error_row_wanted(row))
                {
                    wanted.push_back(row.session_id);
                }
            }
            if (!wanted.empty())
            {
                if (auto facts = Storage::find_claude_turn_facts_for_sessions(db, wanted))
                {
                    claude_turn_cache = std::move(*facts);
                }
                else
                {
                    for (const auto& id : wanted)
                    {
                        claude_turn_cache.try_emplace(id);
                    }
                }
            }
        }
        // ONE settings read for the whole list, only when some row carries an auto-resume record.
        std::optional<Storage::AutoResumeSettings> auto_resume_settings;
        if (std::any_of(rows.begin(), rows.end(), [](const Storage::AgentSessionRow& r) { return r.api_resume_state || r.api_resume_class; }))
        {
            if (auto settings = Storage::get_instance_auto_resume_settings(db))
            {
                auto_resume_settings = std::move(*settings);
            }
        }
        out.get_ref<nlohmann::json::array_t&>().reserve(rows.size());
        ReleaseOriginCache release_cache; // the request's memo: one lookup per distinct origin
        // The parents the list already holds answer `leadDown` with no query.
        std::unordered_map<std::string, const Storage::AgentSessionRow*> listed_rows;
        listed_rows.reserve(rows.size());
        for (const auto& row : rows)
        {
            listed_rows.emplace(row.session_id, &row);
        }
        auto unlisted_lead_down = batch_unlisted_lead_down(db, rows, *backlinks_cache);
        if (!unlisted_lead_down)
        {
            return std::unexpected(unlisted_lead_down.error());
        }
        for (const auto& row : rows)
        {
            auto json_row = agent_session_row_json_impl(
                db, row, live_sessions, *ancestry, *repo_cache, *workspace_cache, *backlinks_cache, *git_config_drift_cache,
                *permission_denial_cache, &claude_turn_cache, auto_resume_settings ? &*auto_resume_settings : nullptr);
            if (!json_row)
            {
                return std::unexpected(json_row.error());
            }
            apply_unacked_inbound(*json_row, row.session_id, *unacked_cache);
            apply_rotation_fields(*json_row, row, *successors);
            apply_wake_counts(*json_row, row, wake_counts);
            apply_binding_fields(db, *json_row, row);
            apply_endpoint_label(db, *json_row, row);
            apply_unresolved_delivery_attempts(*json_row, row.session_id, *unresolved_deliveries);
            apply_release_field(db, *json_row, release_cache);
            apply_lead_down(*json_row, listed_rows, *unlisted_lead_down);
            // v93: no registry on this (snapshot) path -- the stored
            // columns; the registry-taking overload below overlays the live adapter.
            apply_stored_codex_policy(*json_row, row);
            apply_claude_launch_overrides(*json_row, row);
            out.push_back(std::move(*json_row));
        }
        return out;
    }

    std::expected<nlohmann::json, Error> agent_session_rows_json(
        Storage::Database& db, const std::vector<Storage::AgentSessionRow>& rows, Orchestrator::AgentSessionRegistry& registry)
    {
        // Thin wrapper kept for callers on their own thread (never inside a
        // write_queue().submit() lambda) — see the snapshot-taking overload
        // above and AgentSessionJson.hpp's header comment for why a writer
        // job must use that one instead.
        return agent_session_rows_json(db, rows, registry, registry.snapshot_live_sessions());
    }

    std::expected<nlohmann::json, Error> agent_session_rows_json(
        Storage::Database& db, const std::vector<Storage::AgentSessionRow>& rows, Orchestrator::AgentSessionRegistry& registry,
        const std::unordered_map<std::string, bool>& live_sessions)
    {
        auto out = agent_session_rows_json(db, rows, live_sessions);
        if (out)
        {
            apply_live_registry_overlay(*out, rows, registry);
        }
        return out;
    }

    void apply_live_registry_overlay(
        nlohmann::json& rows_json, const std::vector<Storage::AgentSessionRow>& rows, Orchestrator::AgentSessionRegistry& registry)
    {
        if (rows_json.is_array() && rows_json.size() == rows.size())
        {
            for (std::size_t i = 0; i < rows.size(); ++i)
            {
                apply_codex_policy(rows_json[i], rows[i], registry);
            }
        }
    }

    std::string delivery_queue_for_session(const std::string& session_id)
    {
        return session_id + ":delivery";
    }

    nlohmann::json delivery_attempt_json(const Storage::DeliveryAttempt& attempt)
    {
        const bool resolvable = attempt.state == "rejected" || attempt.state == "uncertain";
        const bool unresolved = resolvable || attempt.state == "dispatch_begun";
        // A resolved (retried/discarded) row has an empty body; an unknown
        // envelope version or malformed body previews as empty, never raw
        // (UserMessage.hpp's fail-closed reader).
        std::string text;
        std::size_t image_count = 0;
        if (!attempt.body.empty())
        {
            if (auto message = Orchestrator::read_user_message(attempt.body))
            {
                text = std::move(message->text);
                image_count = message->images.size();
            }
        }
        const bool truncated = text.size() > kDeliveryAttemptTextPreview;
        if (truncated)
        {
            std::size_t cut = kDeliveryAttemptTextPreview;
            // Never split a UTF-8 sequence: back off over continuation bytes.
            while (cut > 0 && (static_cast<unsigned char>(text[cut]) & 0xC0) == 0x80)
            {
                --cut;
            }
            text.resize(cut);
        }
        return nlohmann::json{
            {"attemptId", attempt.id},
            {"state", attempt.state},
            {"resolvable", resolvable},
            {"unresolved", unresolved},
            {"generation", attempt.generation},
            {"requestId", attempt.request_id},
            {"threadId", attempt.thread_id},
            {"turnId", attempt.turn_id},
            {"priority", attempt.priority},
            {"detail", attempt.detail},
            {"text", std::move(text)},
            {"textTruncated", truncated},
            {"imageCount", image_count},
            {"bodyChars", attempt.body.size()},
        };
    }

    std::expected<std::unordered_map<std::string, std::int64_t>, Error> unresolved_delivery_attempt_counts(
        Storage::Database& db, const std::vector<std::string>& session_ids)
    {
        // Same chunked IN (...) discipline as batch_rotation_successors
        // (served by delivery_attempt_queue_idx's leading `queue` column);
        // deliberately here, not a new Storage primitive.
        std::unordered_map<std::string, std::int64_t> out;
        for (std::size_t offset = 0; offset < session_ids.size(); offset += kMaxIdsPerQuery)
        {
            const std::size_t end = std::min(offset + kMaxIdsPerQuery, session_ids.size());
            // The chunk's grouped
            // COUNT lives in DeliveryAttemptStore; queues are bound in the
            // same session order as before.
            std::vector<std::string> queues;
            std::unordered_map<std::string, std::string> session_by_queue;
            for (std::size_t i = offset; i < end; ++i)
            {
                auto queue = delivery_queue_for_session(session_ids[i]);
                queues.push_back(queue);
                session_by_queue.emplace(std::move(queue), session_ids[i]);
            }
            auto counts = Storage::count_unresolved_delivery_attempts_by_queue(db, queues);
            if (!counts)
            {
                return std::unexpected(counts.error());
            }
            for (const auto& [queue, count] : *counts)
            {
                if (auto found = session_by_queue.find(queue); found != session_by_queue.end())
                {
                    out[found->second] = count;
                }
            }
        }
        return out;
    }

    std::expected<DeliveryResolveOutcome, Error> resolve_session_delivery_attempt(
        Storage::Database& db, const std::string& session_id, const std::string& attempt_id, Storage::DeliveryResolution resolution)
    {
        // Writer thread, dispatch_mutex_ NOT held by this thread's caller's
        // caller (UnlockForSlowIo). Everything the caller pre-checked on the
        // reader is re-checked here: the writer serialises every other write
        // (a session delete, another resolver, a starting worker's restart
        // gate), so these reads and the resolve cannot interleave with one.
        auto session = Storage::get_agent_session(db, session_id);
        if (!session)
        {
            return std::unexpected(session.error());
        }
        if (!session->has_value())
        {
            return DeliveryResolveOutcome{.kind = DeliveryResolveOutcome::Kind::SessionGone};
        }
        const auto queue = delivery_queue_for_session(session_id);
        auto resolved = Storage::resolve_delivery_attempt(db, queue, attempt_id, resolution);
        if (!resolved)
        {
            return std::unexpected(resolved.error());
        }
        if (resolved->has_value())
        {
            return DeliveryResolveOutcome{
                .kind = DeliveryResolveOutcome::Kind::Resolved,
                .mailbox_id = std::move(**resolved),
                .state = resolution == Storage::DeliveryResolution::Retry ? "retried" : "discarded",
            };
        }
        // Nothing changed: tell a missing attempt from a stale/duplicate one.
        auto current = Storage::get_delivery_attempt(db, queue, attempt_id);
        if (!current)
        {
            return std::unexpected(current.error());
        }
        if (!current->has_value())
        {
            return DeliveryResolveOutcome{.kind = DeliveryResolveOutcome::Kind::AttemptMissing};
        }
        return DeliveryResolveOutcome{.kind = DeliveryResolveOutcome::Kind::NotResolvable, .state = (**current).state};
    }
} // namespace kaarne::Mcp
