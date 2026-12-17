// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The structured end-of-run artifact orchestrator
// (action="report") writes and action="handoff" (plus a future board
// panel) read INSTEAD of the raw transcript. Worker
// agents are told to call it (profile prompt); the lead reads it.
// Append-only, same shape discipline as JournalStore/TranscriptStore's
// own header comments: many timestamped rows can accumulate under one
// session over time (an interim status, then a final one), none of them
// ever superseded or edited — the most recent row for a session_id is
// simply "the current report," not a mutated single slot.

#include "kaarne/Error.hpp"
#include "kaarne/Storage/Database.hpp"

#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace kaarne::Storage
{
    struct SessionReportRow
    {
        std::string report_id;
        std::string session_id;
        std::string outcome;              // free string ("done"/"blocked"/"failed"/...), never a closed enum
        std::string summary;              // empty = none
        std::string files_changed_json;   // empty = not recorded; a raw JSON array string otherwise (Storage stays JSON-free)
        std::string tests_run;            // empty = not recorded
        std::string open_questions_json;  // empty = not recorded; a raw JSON array string otherwise
        std::optional<std::int64_t> author_id;
        std::string created_at;
        // v68: the mechanical evidence a
        // Verifier's outcome="done" report is checked against
        // (kaarne::Mcp::apply_report_gate, ReportGate.hpp): merged_tip is
        // the 40-char sha it claims landed on the workspace repo's primary
        // checkout, gate_log the absolute path of the log it claims proves
        // the gate. Both empty = not recorded — true for every report this
        // gate doesn't apply to (role != "Verifier", or outcome !=
        // "done"), and ALSO true for a pre-v68 row. Set on a DOWNGRADED
        // row too (whatever was submitted, even if it failed to check out)
        // — an audit trail, not just a pass/fail flag; see apply_report_
        // gate's own header comment.
        std::string merged_tip;
        std::string gate_log;
        // The session that actually CALLED orchestrator(action="report")
        // (deps.own_agent_session_id at the time of the write), distinct
        // from `session_id` above (the session the report is FILED for).
        // The two used to be able to diverge (a session could pass a
        // foreign `sessionId` and have its report land there); the report
        // handler now refuses that, so in practice the two match for every
        // real agent-session caller going forward. nullopt when there was
        // no calling session to attribute (a bare operator/admin filing on
        // a session's behalf, or a pre-v71 row) — surfaced as `reportedBy`
        // (orchestrator get/summary) precisely so a regression that
        // reintroduces mismatched attribution stays visible instead of
        // silently trusted.
        std::optional<std::string> reporter_session_id;
        // v77: a worker's "filed a follow-up" claim
        // used to carry no id at all. filed_task_ids_json is a raw
        // JSON-array-STRING of ids (same "Storage stays JSON-free"
        // convention as files_changed_json/open_questions_json above),
        // each one ALREADY proven to resolve via Storage::resolve_work_id
        // before this row was ever written — see create_session_report's
        // own header comment; empty = not recorded (nothing filed, or a
        // pre-v77 row).
        std::string filed_task_ids_json;
        // Same convention — every path this report claims as evidence,
        // each one ALREADY proven to exist on disk (daemon-side stat) at
        // the moment this row was written. Empty = not recorded.
        std::string evidence_paths_json;
    };

    struct SessionReportDraft
    {
        std::string outcome;
        std::string summary;
        std::string files_changed_json;
        std::string tests_run;
        std::string open_questions_json;
        std::string merged_tip; // v68 — see SessionReportRow's own comment
        std::string gate_log;
        // v77 — see SessionReportRow::filed_task_ids_json/evidence_paths_json's
        // own comments. Both arrive here ALREADY validated by the caller
        // (ToolsOrchestrator.cpp's report handler, or POST
        // /internal/session-reports on the proxied path) — this struct
        // and create_session_report below do no validation of their own,
        // same "Storage is a dumb store" discipline every other field on
        // this draft already follows.
        std::string filed_task_ids_json;
        std::string evidence_paths_json;
    };

    struct SessionReportProvenance
    {
        std::optional<std::int64_t> author_id;
        // v71 — see SessionReportRow::reporter_session_id's own comment.
        std::optional<std::string> reporter_session_id;
    };

    // Refuses (Error) an empty outcome or a session_id that doesn't
    // resolve to a real agent_session row. Returns the minted report_id.
    [[nodiscard]] std::expected<std::string, Error> create_session_report(
        Database& db, std::string_view session_id, const SessionReportDraft& draft, const SessionReportProvenance& provenance);

    // Every report for one session, oldest first — same ordering
    // convention read_transcript_events' own "oldest first, caller
    // decides how much of the tail it wants" gives.
    [[nodiscard]] std::expected<std::vector<SessionReportRow>, Error> list_session_reports(Database& db, std::string_view session_id);

    // nullopt (not an Error) for a session with no report yet — an
    // ordinary, expected state for a still-running or never-reported
    // session, not a failure.
    [[nodiscard]] std::expected<std::optional<SessionReportRow>, Error> get_latest_session_report(Database& db, std::string_view session_id);
} // namespace kaarne::Storage
