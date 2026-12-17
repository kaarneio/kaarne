// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The storage layer for "this session ran a green full-suite gate against
// this exact commit."
//
// WHY THIS EXISTS: the report gate (ReportGate.cpp) guarded a Verifier's REPORT,
// never the merge itself -- a read-only Verifier could run
// `git -C <primary> merge --ff-only <branch>` after only reading the
// Implementer's gate logs, and the kaarne-guard-git hook let it through (any
// Verifier ff-only merge was allowed). A gate attestation is the ONE record both
// the hook (GET /internal/gate-attestations, ApiRoutes.cpp) and the report gate
// consult, so the two can never disagree about whether a gate happened.
//
// WRITERS (ToolsBuild.cpp only): a top-level `build action=test|all` job
// that ended succeeded with a 0-failed doctest summary (source="build_job"),
// and `build action=attest` for a gate run by hand under the GATE PROTOCOL
// (source="manual") -- each performs its own validation BEFORE calling
// create_gate_attestation; this store only enforces the structural
// invariants (a full 40-hex sha, a known source, an existing session,
// cases_failed == 0).

#include "kaarne/Error.hpp"
#include "kaarne/Storage/Database.hpp"
#include "kaarne/Storage/Statement.hpp"

#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace kaarne::Storage
{
    struct GateAttestationRow
    {
        std::string attestation_id;
        std::string session_id;
        std::string commit_sha; // full lowercase 40-hex
        std::string source;     // "build_job" | "manual"
        std::string log_path;
        std::optional<std::int64_t> cases_total;
        std::int64_t cases_failed = 0; // always 0 -- CHECKed by the schema
        std::optional<std::int64_t> repo_id;
        // "" for a plain source="manual" row; a REBASED-WEB-ONLY manual row
        // carries its marker string here -- see
        // format_rebased_web_only_marker below.
        std::string build_job_id;
        std::string created_at; // ISO-8601 UTC with ms, e.g. 2026-09-23T10:00:00.123Z
        // WHAT was green. "full" = the whole
        // doctest suite (every pre-v97 row, every test/all job, every manual
        // attest); "web" = a green top-level `build action=webtest` job whose
        // change against the primary tip was web-only (MergeAdmission.hpp).
        // "lane" = a green
        // light-tier job -- admits
        // a merge into a lane branch (either prefix) only, never into main, never the
        // full-suite verdict or the case-count watermark.
        std::string scope = "full";
        std::string base_sha; // "web": the primary tip the change was classified against; "lane": the lane tip it was gated against (40-hex); "" for "full"
    };

    struct GateAttestationDraft
    {
        std::string session_id; // required -- must name an existing agent_session row
        std::string commit_sha; // required -- 40 hex chars, any case (stored lowercased)
        std::string source;     // required -- "build_job" | "manual"
        std::string log_path;   // required
        std::optional<std::int64_t> cases_total;
        std::int64_t cases_failed = 0; // refused unless 0
        std::optional<std::int64_t> repo_id;
        std::string build_job_id;
        // v97: "full" (default -- every existing writer) | "web". A "web" row
        // requires source="build_job" (only a daemon webtest job writes one;
        // `build action=attest` can never produce one) and a 40-hex base_sha.
        // A "full" row must not carry a base_sha. v109: "lane" -- the same
        // two rules as "web" (source="build_job" only, so `build
        // action=attest` can never write one; base_sha = the lane tip,
        // 40-hex, required).
        std::string scope = "full";
        std::string base_sha;
    };

    // True for exactly 40 hex digits (either case).
    [[nodiscard]] bool is_full_commit_sha(std::string_view value);

    // A scope="full", source="manual" row `build
    // action=attest` writes for a sha N whose full gate ran on the
    // pre-rebase sha S_old, the primary tip having moved web-only. No schema
    // change: `source` and `scope` are CHECK-constrained, so the marker,
    // both job ids, S_old and its gate base B_old ride in the free-text
    // `build_job_id` column as ONE string:
    //   "rebased-web-only gate=<full-gate jobId> web=<webtest jobId> old=<S_old> base=<B_old>"
    // The row is otherwise a plain full attestation for (N, session) --
    // check_gate_attestation (and so the merge hook and the report gate) admits
    // it exactly like any other full row. `log_path` is the full gate's log,
    // `cases_total` the full gate's count.
    inline constexpr std::string_view kRebasedWebOnlyMarker = "rebased-web-only";

    struct RebasedWebOnlyMarker
    {
        std::string gate_job_id;  // the full-gate test/all job (headSha = old_sha)
        std::string web_job_id;   // the webtest job (headSha = the row's commit_sha)
        std::string old_sha;      // S_old, 40-hex lowercase
        std::string old_base_sha; // B_old, 40-hex lowercase
    };

    [[nodiscard]] std::string format_rebased_web_only_marker(const RebasedWebOnlyMarker& marker);

    // nullopt unless `build_job_id` is EXACTLY the format above (the marker
    // word, the four key=value fields in order, non-empty job ids without
    // spaces, two full 40-hex shas).
    [[nodiscard]] std::optional<RebasedWebOnlyMarker> parse_rebased_web_only_marker(std::string_view build_job_id);

    // Inserts one row, returns its minted attestation_id. Refused (Error)
    // for a missing/unknown session, a non-40-hex commit, an unknown
    // source, an empty log_path, or a non-zero cases_failed -- an
    // attestation is by definition a GREEN gate.
    [[nodiscard]] std::expected<std::string, Error> create_gate_attestation(Database& db, const GateAttestationDraft& draft);

    // Newest first (created_at, then insertion order). `limit` <= 0 means
    // unbounded.
    [[nodiscard]] std::expected<std::vector<GateAttestationRow>, Error> list_gate_attestations_for_session(
        Database& db, std::string_view session_id, int limit = 0);

    // Every attestation (any session) for exactly `commit_sha` (case-
    // insensitive), newest first.
    [[nodiscard]] std::expected<std::vector<GateAttestationRow>, Error> list_gate_attestations_for_commit(
        Database& db, std::string_view commit_sha);

    // The most recent FULL-scope attestation's cases_total for `repo_id`
    // (or, when repo_id is nullopt, among rows with no repo_id) -- the "last
    // known case count" `build action=attest` refuses to go below. nullopt
    // when no such row carries a count yet. A "web" row's cases_total counts
    // node tests, not doctest cases, so it never takes part (v97).
    [[nodiscard]] std::expected<std::optional<std::int64_t>, Error> latest_gate_attestation_case_count(
        Database& db, const std::optional<std::int64_t>& repo_id);

    // FULL-scope attestations (v97: never a "web" row, whose count is node
    // tests) for `repo_id` (or, when repo_id is nullopt, among rows
    // with no repo_id) whose cases_total is STRICTLY ABOVE `above`, highest
    // count first (newest first among equals), at most `limit` rows -- the
    // candidate set the per-lineage watermark walks:
    // the caller keeps the first
    // row whose commit is an ancestor of the log's commit.
    [[nodiscard]] std::expected<std::vector<GateAttestationRow>, Error> list_gate_attestations_above_count(
        Database& db, const std::optional<std::int64_t>& repo_id, std::int64_t above, int limit = 200);

    // The single verdict both consumers share: may `session_id` treat
    // `commit_sha` as FULL-SUITE gated? `allowed` only when a scope="full"
    // row exists for EXACTLY (commit_sha, session_id) -- v97: a "web" row
    // never allows, and never shapes a reason either (every read below is
    // full-only; "web" admission is MergeAdmission's job).
    // Otherwise `reason` names which of the
    // three failure shapes applies -- no attestation for this commit at
    // all; attestation(s) exist but only from OTHER sessions (reading
    // someone else's gate is not a gate); or this session's own latest
    // attestation is for a DIFFERENT commit (a rebase/new commit
    // invalidates it). `matching` is the newest matching row when allowed.
    //
    // The allow and every
    // read the three reasons above stand on stay full-only. One more
    // refusal shape, checked first: when (commit_sha, session_id) has no
    // full row but has a scope="lane" row, `lane` is that (newest) row and
    // `reason` says a lane attestation admits a merge into a lane
    // branch, not into main (MergeAdmission names the lane itself -- this
    // layer has no git).
    struct GateAttestationVerdict
    {
        bool allowed = false;
        std::string reason; // "" when allowed
        std::optional<GateAttestationRow> matching;
        std::optional<GateAttestationRow> lane; // v109: the lane row a refusal stood on (never set when allowed)
    };
    [[nodiscard]] std::expected<GateAttestationVerdict, Error> check_gate_attestation(
        Database& db, std::string_view commit_sha, std::string_view session_id);

    // The newest scope="web" row for
    // EXACTLY (commit_sha (case-insensitive), session_id), or nullopt (also
    // for a non-40-hex sha or an empty session). Says only "this session's
    // web tests were green on this sha, and the change was web-only against
    // row.base_sha"; whether a merge may land on it is decided again against
    // the primary's tip at merge time (MergeAdmission).
    [[nodiscard]] std::expected<std::optional<GateAttestationRow>, Error> find_web_attestation(
        Database& db, std::string_view commit_sha, std::string_view session_id);

    // The newest
    // scope="lane" row for EXACTLY (commit_sha (case-insensitive),
    // session_id), or nullopt (also for a non-40-hex sha or an empty
    // session). Says only "this session's light-tier job was green on this
    // sha, gated against lane tip row.base_sha"; it never admits main.
    [[nodiscard]] std::expected<std::optional<GateAttestationRow>, Error> find_lane_attestation(
        Database& db, std::string_view commit_sha, std::string_view session_id);

    // v109 -- the refusal sentence for a lane row offered where only a
    // full gate counts. `lane_name` (e.g. "kaarne/lane-x") when the caller
    // could resolve it; "" -> "a <active prefix>lane-* branch (lane tip <base>)".
    // Shared by check_gate_attestation (no git, so no name) and
    // MergeAdmission (which resolves the name in the primary checkout).
    [[nodiscard]] std::string lane_attestation_refusal(const GateAttestationRow& lane_row, std::string_view lane_name);

    // Moved from Mcp/Tools/ToolsWork.cpp:
    // "SELECT session_id FROM gate_attestation WHERE attestation_id = ?"
    // prepared and bound (a prepare or bind failure is the Error); the
    // caller steps it.
    [[nodiscard]] std::expected<Statement, Error> prepare_attestation_owner_query(Database& db, std::string_view attestation_id);
} // namespace kaarne::Storage
