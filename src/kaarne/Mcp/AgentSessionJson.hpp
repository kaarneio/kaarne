// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// agent_session_row_json used to be a static
// helper private to ApiRoutes.cpp; pulled out here so
// Tools/ToolsOrchestrator.cpp's new `sessions`/`get` actions can shape the
// exact same board-row JSON the HTTP list route already serves, instead of
// drifting a second copy of the resumable/needsInput/runnerStale/origin
// derivation logic. Both call sites live inside kaarne_mcp already, so this
// needed no new library link.

#include "kaarne/Error.hpp"
#include "kaarne/Orchestrator/AgentSessionRegistry.hpp"
#include "kaarne/Storage/AgentSessionStore.hpp"
#include "kaarne/Storage/Database.hpp"
#include "kaarne/Storage/DeliveryAttemptStore.hpp" // The delivery-attempt surface below
#include "kaarne/Storage/RepoStore.hpp"            // RepoSummary (agent_session_repo_ref_json)
#include "kaarne/Storage/WorkStore.hpp"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace kaarne::Mcp
{
    // The `usage` block every session row carries:
    // {turns, inputTokens, cacheCreationTokens, cacheReadTokens,
    // outputTokens, contextTokens}. Shared with work get's task rollup.
    [[nodiscard]] nlohmann::json agent_session_usage_json(const Storage::AgentSessionUsage& usage);

    // The {id, repoKey, label} reference a session row carries for its
    // `repo` (where it ran) and, since v103, its
    // `scopeRepo` (what it was launched scoped to). repoKey is the root_path
    // without its "<workspace>/" prefix; label falls back to repoKey. Also
    // echoed as `scopeRepo` by the POST /api/agent-sessions response.
    [[nodiscard]] nlohmann::json agent_session_repo_ref_json(const Storage::RepoSummary& repo);

    // The board-row shape: repo/status/resumable/runnerStale/title/harness/
    // runner/externalSessionId/origin/needsInput/openQuestionCount/
    // timestamps/spawn settings/isQuick/depth/rootSessionId/
    // parentSessionId, and `release`: null, or
    // {goalId, tag, title, status, stageId, stageTitle, stageStatus} resolved
    // from the origin (task -> its goal/stage override else the plan's; plan ->
    // its own; question -> its plan's), one lookup per distinct origin per
    // call. `registry` supplies the live-process bits
    // (resumable/runnerStale/needsInput) — false/honest defaults for a
    // session this server-process's registry never spawned (e.g. read back
    // after a kaarned restart).
    //
    // This is
    // the SINGLE-row convenience overload: it computes ancestry
    // (depth/rootSessionId) for just this one session id via one extra
    // small query, the same cost class as the find_repo_summary/
    // find_workspace_summary/list_backlinks lookups this function already
    // does per row. Do NOT call this in a loop over many rows — that
    // reintroduces the exact O(n) recursive-CTE-per-row anti-pattern this
    // task exists to avoid; use `agent_session_rows_json` for any LIST
    // route/action instead, which computes ancestry for the whole set in
    // one query.
    [[nodiscard]] std::expected<nlohmann::json, Error> agent_session_row_json(
        Storage::Database& db, const Storage::AgentSessionRow& row, Orchestrator::AgentSessionRegistry& registry);

    // The batch form every LIST call site (GET /api/agent-sessions,
    // orchestrator(action="sessions")) should use: one
    // Storage::compute_session_ancestry() call for the WHOLE `rows` set,
    // not one per row — see that function's own header comment for why
    // (GET /api/agent-sessions?workspace=all lists everything across every
    // workspace). Returns the same per-row shape
    // agent_session_row_json does, in the same order as `rows`.
    [[nodiscard]] std::expected<nlohmann::json, Error> agent_session_rows_json(
        Storage::Database& db, const std::vector<Storage::AgentSessionRow>& rows, Orchestrator::AgentSessionRegistry& registry);

    // The registry-taking overload above,
    // fed the caller's OWN snapshot (the same one the stale verdicts were
    // computed from), so a list call still takes exactly ONE registry
    // snapshot. Caller's own thread only, as above.
    [[nodiscard]] std::expected<nlohmann::json, Error> agent_session_rows_json(
        Storage::Database& db, const std::vector<Storage::AgentSessionRow>& rows, Orchestrator::AgentSessionRegistry& registry,
        const std::unordered_map<std::string, bool>& live_sessions);

    // Snapshot form: takes an ALREADY-CAPTURED live-session snapshot
    // (`registry.snapshot_live_sessions()`, taken on the CALLER's own
    // thread, before a `write_queue().submit(...)`) instead of the
    // registry itself. This is the overload every write_queue writer-job
    // lambda must use: the registry-taking overload above reaches into
    // AgentSessionRegistry::mutex_, and doing that FROM the single writer
    // thread is exactly the AB-BA shape already closed for
    // FollowUpQueue's mailbox-backed methods (drain thread holds mutex_
    // and blocks in write_queue.submit(...).get(); the writer thread,
    // running a job, blocks trying to take the same mutex_ — neither side
    // can ever make progress). The registry-taking overload above stays
    // for callers on their own thread that never run inside a submit()
    // lambda (e.g. the bounded/default list paths, which stay under
    // dispatch_mutex_ and take the registry directly, same as before).
    [[nodiscard]] std::expected<nlohmann::json, Error> agent_session_rows_json(
        Storage::Database& db, const std::vector<Storage::AgentSessionRow>& rows,
        const std::unordered_map<std::string, bool>& live_sessions);

    // What the registry-taking overloads above
    // add to the snapshot form's rows: the LIVE Codex adapter's state
    // (pendingApproval / needsInput, its terminal failure, ...). For a caller
    // that built `rows_json` (same order as `rows`) with the snapshot overload
    // on a connection that must not take a registry (a SnapshotReader read, a
    // write_queue job) and overlays it afterwards on its OWN thread. A size
    // mismatch leaves `rows_json` unchanged.
    void apply_live_registry_overlay(
        nlohmann::json& rows_json, const std::vector<Storage::AgentSessionRow>& rows, Orchestrator::AgentSessionRegistry& registry);

    // Test seam —
    // same "atomic flag, one fixed sleep_for(300ms), off by default"
    // convention as AgentSessionToolCall.hpp's own
    // set_slow_add_tool_call_fields_for_test. Injects the sleep ONCE per
    // agent_session_rows_json call (not per row, and never in
    // agent_session_row_json, the single-row path production's :id route
    // uses) — a controllable stand-in for "this pass is genuinely slow"
    // that doesn't depend on row count, so the explicit-`?limit=all`
    // DispatchMutexProbe test (ApiRoutes.cpp's own real-server test) can
    // reliably prove the write_queue job runs OUTSIDE dispatch_mutex_
    // regardless of how fast the batched repo/workspace/backlinks lookups
    // actually are.
    void set_slow_agent_session_rows_json_for_test(bool slow);

    // Every row above carries
    // lineageId / rotationIteration / rotatedFromSessionId /
    // rotatedToSessionId / rotatedAtTokens (always present, null for a
    // session that never rotated; rotatedToSessionId is the LIVE successor --
    // the row whose rotated_from_session_id is this id).
    //
    // The live successor's id of one session, nullopt when it has none.
    [[nodiscard]] std::expected<std::optional<std::string>, Error> rotation_successor_id(
        Storage::Database& db, const std::string& session_id);

    // `leadDown`, on
    // every row above and on the caller's own orchestrator(wait) results:
    // null unless the row's spawned_by parent has api_resume_state
    // scheduled|resuming|gave_up|needs_owner, then {leadSessionId, since
    // (the episode's first error, ISO-8601 UTC), class, state, nextAt (null
    // once nothing is scheduled)}. Derived, no column; passive (no turn).
    // lead_down_for_session resolves `session_id`'s parent and reads it
    // (two small reads, no registry: safe in a writer job). A session with
    // no parent answers null.
    [[nodiscard]] std::expected<nlohmann::json, Error> lead_down_for_session(Storage::Database& db, const std::string& session_id);

    // The bounded `lineage` block of a single-session read (GET
    // /api/agent-sessions/:id, orchestrator get): null for a session with no
    // lineage_id, else {lineageId, length, truncated, sessions:[{sessionId,
    // rotationIteration, status, rotatedAtTokens, createdAt}]} (compact on
    // purpose -- each predecessor is the previous entry), oldest iteration
    // first, at most
    // Storage::kMaxLineageRows entries (the NEWEST ones; `truncated` says
    // older links were cut).
    [[nodiscard]] std::expected<nlohmann::json, Error> lineage_block_json(Storage::Database& db, const Storage::AgentSessionRow& row);

    // The `lineage=<lineageId>` list filter: every member of that lineage
    // (bounded to kMaxLineageRows, oldest first) narrowed by filter.status /
    // filter.include_quick, and filter.heads_only (only the newest member).
    // Workspace narrowing is the caller's.
    [[nodiscard]] std::expected<std::vector<Storage::AgentSessionRow>, Error> lineage_member_rows(
        Storage::Database& db, const std::string& lineage_id, const Storage::AgentSessionFilter& filter);

    // The board's "interrupted"
    // signal, `lastInterrupt` on the HTTP session JSON: {by, at, message}
    // (`at` ISO-8601 UTC) — the same shape orchestrator(get/sessions) rows
    // already carry (ToolsOrchestrator.cpp's own last_interrupt_json).
    // `session_last_interrupt_json` reads the live, in-memory
    // AgentSessionRegistry::last_interrupt() record (null when this
    // process's registry holds none) — a quick map read under the
    // registry's own mutex_, so it must NEVER be called from inside a
    // write_queue().submit() job (the rule this file's
    // snapshot overload above documents); ApiRoutes.cpp merges it next to
    // `waiting`, on the route's own thread, for exactly that reason. In the
    // daemon that registry holds every lead interrupt, local or proxied
    // (a nested lead records its own on the daemon through
    // RegistryProxyClient.hpp's proxy_record_interrupt).
    [[nodiscard]] nlohmann::json interrupt_record_json(const Orchestrator::AgentSessionRegistry::InterruptRecord& record);
    [[nodiscard]] nlohmann::json session_last_interrupt_json(Orchestrator::AgentSessionRegistry& registry, const std::string& session_id);

    // The delivery-
    // attempt surface shared by GET/POST /api/agent-sessions/:id/delivery-
    // attempts* (ApiRoutes.cpp) and orchestrator(action="delivery_attempts")
    // (ToolsOrchestrator.cpp), so the two never drift.
    //
    // The session's delivery queue: AgentSessionRegistry::LiveSession builds
    // its SessionDelivery on `session_id + ":delivery"`
    // (AgentSessionRegistry.hpp, LiveSession's constructor) -- duplicated
    // here, not exported from there.
    [[nodiscard]] std::string delivery_queue_for_session(const std::string& session_id);

    // One attempt as JSON: {attemptId, state, resolvable (rejected|uncertain
    // -- the only states Storage::resolve_delivery_attempt accepts),
    // unresolved (dispatch_begun|rejected|uncertain -- the restart gate's
    // own set), generation, requestId, threadId, turnId, priority, detail,
    // text (the stored message's text, at most kDeliveryAttemptTextPreview
    // chars), textTruncated, imageCount, bodyChars}. The stored body itself
    // (possibly megabytes of base64) is never echoed.
    inline constexpr std::size_t kDeliveryAttemptTextPreview = 2000;
    [[nodiscard]] nlohmann::json delivery_attempt_json(const Storage::DeliveryAttempt& attempt);

    // Count of unresolved (dispatch_begun|rejected|uncertain) attempts per
    // session id, one GROUP BY per id chunk; ids with none are absent. Also
    // feeds `unresolvedDeliveryAttempts` on every session row above.
    [[nodiscard]] std::expected<std::unordered_map<std::string, std::int64_t>, Error> unresolved_delivery_attempt_counts(
        Storage::Database& db, const std::vector<std::string>& session_ids);

    // The WRITER-JOB body of a resolution: runs on the WriteQueue thread
    // (callers submit it with dispatch_mutex_ released -- UnlockForSlowIo)
    // and RE-VALIDATES there, after the unlock: the session row must still
    // exist, then Storage::resolve_delivery_attempt re-reads and fences the
    // attempt's state inside its own IMMEDIATE transaction. Never touches
    // AgentSessionRegistry (the writer-job rule).
    struct DeliveryResolveOutcome
    {
        enum class Kind
        {
            Resolved,      // mailbox_id: the fresh mailbox id (Retry) or empty (Discard)
            SessionGone,   // no agent_session row any more
            AttemptMissing, // no such attempt on this session's queue
            NotResolvable, // state is not rejected/uncertain (stale/duplicate) -- nothing changed
        };
        Kind kind = Kind::NotResolvable;
        std::string mailbox_id;
        std::string state; // the attempt's state as read (NotResolvable) or written (Resolved)
    };
    [[nodiscard]] std::expected<DeliveryResolveOutcome, Error> resolve_session_delivery_attempt(
        Storage::Database& db, const std::string& session_id, const std::string& attempt_id, Storage::DeliveryResolution resolution);
} // namespace kaarne::Mcp
