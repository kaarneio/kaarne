// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The daemon-side store for Claude Code's own PermissionDenied hook.
// Schema.cpp's own
// comment on the `agent_permission_denial` table (right above
// gate_attestation's indexes in kSchemaDdl, v79's own migration rung just
// below it) has the full "why a table, not just a log line" reasoning; the
// short version is that agent-session-guard-refusal's own POST route
// (ApiRoutes.cpp) is deliberately a dumb audit trail with nothing queryable
// behind it, and this feature needs a per-session badge/count/lastDenial —
// a table one write_queue job can group-by/order-by is the same tool this
// codebase already reaches for anywhere else that shape shows up
// (AgentPermissionRequestStore.hpp/.cpp is the closest sibling; this file
// deliberately mirrors its structure).
//
// WRITER: POST /internal/permission-denials (ApiRoutes.cpp), called by the
// provisioned PermissionDenied command hook (packaging/hooks/kaarne-report-
// denial.sh) -- a SEPARATE OS process from this daemon, same "only a sqlite
// row genuinely crosses that process boundary" reasoning
// AgentPermissionRequestStore.hpp's own header comment already documents
// for the sibling table.
//
// READERS: AgentSessionJson.cpp's agent_session_row_json_impl (the shared
// row-shape builder behind orchestrator(get)/orchestrator(sessions)/GET
// /api/agent-sessions alike -- one write here, every board-facing surface
// picks it up for free) via get_permission_denial_summaries' batched form.

#include "kaarne/Error.hpp"
#include "kaarne/Storage/Database.hpp"

#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace kaarne::Storage
{
    struct AgentPermissionDenialRow
    {
        std::int64_t denial_id = 0;
        std::string session_id;
        std::string tool_name;
        std::string tool_input; // opaque JSON text -- this table never queries into it
        std::optional<std::string> reason; // nullopt = the hook couldn't read one off the PermissionDenied event
        std::string created_at; // this daemon's own clock -- never the hook-supplied `timestamp` (see Schema.cpp's own comment)
    };

    // Refuses an empty session_id/tool_name (tool_input MAY be empty/"{}"
    // -- a denied call with no meaningful arguments is still an honest
    // denial, same convention as create_permission_request's own tool_input).
    [[nodiscard]] std::expected<std::int64_t, Error> create_permission_denial(
        Database& db, std::string_view session_id, std::string_view tool_name, std::string_view tool_input,
        std::optional<std::string_view> reason);

    // Every denial row for `session_id`, newest first -- kept for parity
    // with list_permission_requests' own shape; not currently read by any
    // production surface (the board only ever needs the summarized form
    // below), but the natural "give me the whole history" counterpart to
    // create_permission_denial and exactly what a route-level smoke test
    // wants to assert against.
    [[nodiscard]] std::expected<std::vector<AgentPermissionDenialRow>, Error> list_permission_denials(
        Database& db, std::string_view session_id);

    // The board-row shape: the newest denial (nullopt if this session has
    // none at all) plus a total count.
    struct AgentPermissionDenialSummary
    {
        std::optional<AgentPermissionDenialRow> last;
        std::int64_t count = 0;
    };

    // Single-session convenience wrapper over the batched form below (one
    // query each, same "a 1-element IN(...) list is still one real query"
    // shape every other single-row caller in this codebase already accepts
    // -- see AgentSessionJson.cpp's own agent_session_row_json, which calls
    // its batch_* siblings with a one-element vector for the exact same
    // reason).
    [[nodiscard]] std::expected<AgentPermissionDenialSummary, Error> get_permission_denial_summary(
        Database& db, std::string_view session_id);

    // Batched for a whole session LIST (orchestrator sessions / GET
    // /api/agent-sessions) -- two real queries over the WHOLE listed id
    // set (one grouped count, one "newest row per session_id"), never one
    // pair per row -- same batching discipline AgentSessionJson.cpp's
    // own batch_repo_summaries/batch_session_backlinks already established
    // for this exact call site. Missing ids simply don't appear in the
    // returned map (zero denials -- the caller treats a miss as
    // {last: nullopt, count: 0}, not an error).
    [[nodiscard]] std::expected<std::unordered_map<std::string, AgentPermissionDenialSummary>, Error> get_permission_denial_summaries(
        Database& db, const std::vector<std::string>& session_ids);
} // namespace kaarne::Storage
