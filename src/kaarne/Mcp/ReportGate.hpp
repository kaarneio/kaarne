// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// Make "done" mechanically honest. Premature "done" reports (an Implementer self-
// closing its own task, a Verifier reporting PASS off a stale log re-read,
// a Verifier that did a real gate+review but never ran the merge command)
// used to be caught only by a lead independently running
// `git log`/re-reading the doctest line by hand. This file is the
// mechanical replacement for that manual check: a Verifier's
// orchestrator(report, outcome="done") must carry a `mergedTip` (the sha it
// claims landed) and a `gateLog` (the log it claims proves the gate),
// verified here against ground truth — the primary checkout's own `git
// rev-parse HEAD` and the gate log's own `[doctest] test cases:` line —
// before the report is allowed to actually record outcome="done".
//
// Deliberately a pure, DB-free, role-string-in/result-out function: both
// call sites that can end up owning a Verifier's report row need it —
// ToolsOrchestrator.cpp's handle_orchestrator_report_action (the direct/
// non-proxied path, where deps.db already IS the authoritative db and the
// process's own env already IS the primary checkout's) and ApiRoutes.cpp's
// POST /internal/session-reports (the daemon-side landing point for every
// PROXIED report a nested/worktree session sends — RegistryProxyClient's
// own doc: the nested caller's local db has no session_id row at all in
// the two-Server proxy test, so the role lookup and the gate check can only
// ever happen on the side that owns the real db and the real checkout).
// Neither call site's DB access belongs in here — see each call site's own
// comment for why the role lookup happens on the caller's own thread,
// before any write_queue job (a writer
// job must never touch AgentSessionRegistry, and more generally this
// function does no DB I/O of its own at all, so it is safe to call from
// either side of that boundary).
//
// The gate half of
// this check no longer re-parses the submitted gateLog's text: it asks the
// gate_attestation table (Storage/GateAttestationStore.hpp) — the SAME
// record kaarne-guard-git.sh/.ps1 consult before letting the merge itself
// through — whether the REPORTING session attested a green gate on exactly
// `mergedTip`. The lookup is injected (`attestation_for`) so this file
// stays DB-free: each caller runs the plain read on its own thread, before
// any write_queue job, exactly like its existing role lookup. The doctest
// parsing that used to live here as the report-time check is now the
// WRITER-side check (`build action=attest`, and the auto-attestation on a
// succeeded `build action=test` job — ToolsBuild.cpp), exposed below so
// there is exactly one parser.
#include "kaarne/Error.hpp"
#include "kaarne/Storage/GateAttestationStore.hpp"

#include <expected>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

namespace kaarne::Mcp
{
    // One parsed `[doctest] test cases: T | P passed | F failed | S skipped`
    // line. `line` is the whole line as it appeared (trailing CR stripped).
    struct DoctestGateSummary
    {
        std::string line;
        long long total = 0;
        long long passed = 0;
        long long failed = 0;
        long long skipped = 0;
    };

    // The LAST doctest summary line in `text` (a log that concatenates more
    // than one run is judged by its newest one), or nullopt if none parses.
    // Numeric capture, never a substring test — "10 failed" contains
    // "0 failed".
    [[nodiscard]] std::optional<DoctestGateSummary> find_doctest_summary_in_text(std::string_view text);

    // Same, streamed line-by-line from a file (a gate log can run to many
    // MB). nullopt if the file can't be opened or has no summary line.
    [[nodiscard]] std::optional<DoctestGateSummary> read_doctest_summary_file(const std::filesystem::path& path);

    // Resolves the gate attestation verdict for one commit sha on behalf of
    // the REPORTING session — see apply_report_gate below.
    using GateAttestationLookup = std::function<std::expected<Storage::GateAttestationVerdict, Error>(const std::string& commit_sha)>;

    struct ReportGateResult
    {
        // The FINAL outcome to store/mirror — identical to the outcome
        // argument unless the gate downgraded it (always to "progress").
        std::string outcome;
        // What to persist on the session_report row's own merged_tip/
        // gate_log columns — nullopt means "leave them unset," which is
        // the case for every report this gate doesn't apply to (any role
        // without kRoleCapPrimaryMergeFfGated — i.e. other than "Verifier" —
        // or an outcome other than "done"). Set
        // (to whatever was submitted) on BOTH a pass and a fail so a
        // downgraded row still carries the evidence that failed to check
        // out — the audit trail a reasonDowngraded string alone can't
        // give once the primary checkout's tip has moved on again.
        std::optional<std::string> merged_tip;
        std::optional<std::string> gate_log;
        // nullopt = not downgraded. Set = exactly why the caller's
        // outcome="done" was replaced with "progress" — surfaced verbatim
        // in the tool result (never a silent downgrade, per the task's own
        // scope) and folded into the stored summary so it survives a
        // later `orchestrator(get)`/`summary` read too.
        std::optional<std::string> reason_downgraded;
    };

    // WHETHER
    // the gate applies is decided from the reporting session's own launch
    // binding (session_authority, Mcp/RoleBinding.hpp), never from its name:
    //  - `applies`: the bound policy is verifier-like (any harness family of
    //    its key holds the merge bit, or its category is the merging
    //    verifier) -- EVERY variant of it, the zero-gate-bit Codex reviewer
    //    included, so a verifier-like role never gets the weaker unchecked
    //    "done";
    //  - `refuse_done`: non-empty when the session's binding cannot be
    //    resolved (fail-closed) -- an outcome="done" is downgraded
    //    with that reason, never stored as done.
    // An ad-hoc session (no role, no binding) and every non-verifier policy
    // pass through unchanged, exactly as before.
    struct ReportGateApplicability
    {
        bool applies = false;
        std::string refuse_done;
    };

    // Resolved on the CALLER's own thread (one plain Storage read; never in a
    // writer job, never via AgentSessionRegistry).
    [[nodiscard]] ReportGateApplicability report_gate_applicability(Storage::Database& db, std::string_view session_id);

    // A no-op passthrough (outcome unchanged, everything else nullopt)
    // unless the gate applies (above) AND `outcome == "done"`.
    //
    // Reads `KAARNE_PROJECT_ROOT` (this process's own env — kaarne::getenv_
    // string, same convention ToolsBuild.cpp's own primary-checkout
    // refusal check already uses) to find the workspace repo's PRIMARY
    // checkout, then shells out a read-only `git rev-parse HEAD` against
    // it (kaarne::Orchestrator::resolve_commit) — never writes, never
    // touches the caller's own worktree.
    //
    // The
    // tip check also passes a mergedTip that is a LANE tip -- equal to or an
    // ancestor of some refs/heads/kaarne/lane-* tip and not already on main
    // (Mcp/LaneRefs.hpp lane_holding_commit, read-only git in the same
    // primary checkout) -- a task landed in a lane is done. The attestation
    // check below still decides; for a lane row it is check_report_gate_
    // attestation's own lane-tip rule (MergeAdmission.hpp).
    //
    // After the tip check, `attestation_for(mergedTip)` must
    // come back `allowed` (a green gate_attestation row for exactly that
    // sha, owned by the reporting session) — otherwise the report is
    // downgraded with the verdict's own reason. `gateLog` is no longer
    // required or parsed; on a pass the stored gate_log is the matching
    // attestation's own log_path (the evidence that was actually
    // verified), on a downgrade whatever was submitted (audit trail).
    //
    // A task Verifier that landed its task with git lane_merge has no main
    // mergedTip; it reports `laneMergedSha` (= the lane_merge reply's head)
    // instead. That claim stands only when ALL of these hold, else the
    // report is downgraded naming the first that failed:
    //  - it is a 40-hex sha, and equals mergedTip when both are given;
    //  - a refs/heads/kaarne/lane-* tip is it or descends from it and it is
    //    not on main (lane_holding_commit);
    //  - that lane's ledger (its reflog) holds a `lane_merge sha=<it>
    //    session=<the reporting session>` line -- the merge THIS session ran;
    //  - `attestation_for(it)` is allowed (the session's own row for exactly
    //    that sha; check_report_gate_attestation's lane rule for a lane row).
    // On a pass the stored merged_tip is the lane sha. Read-only git in the
    // primary checkout under the same budget. With no laneMergedSha every
    // path above is unchanged.
    struct ReportGateLaneClaim
    {
        std::optional<std::string> lane_merged_sha; // as submitted; nullopt/"" = no lane claim
        std::string session_id;                     // the reporting session (the ledger's session=)
    };

    [[nodiscard]] ReportGateResult apply_report_gate(const ReportGateApplicability& gate, const std::string& outcome,
        const std::optional<std::string>& merged_tip_arg, const std::optional<std::string>& gate_log_arg,
        const GateAttestationLookup& attestation_for, const ReportGateLaneClaim& lane_claim = {});

    // `orchestrator(get)`/
    // `summary` surface `gateCases` (the doctest summary line itself, so a
    // lead reads ground truth off the response instead of re-opening the
    // log by hand) for any report row whose evidence already passed
    // apply_report_gate above. Re-reads the log at CALL time rather than
    // storing the parsed line on the row — the row only has two new nullable
    // columns (merged_tip/gate_log), and a log
    // path is stable evidence to re-derive from. Same "last summary line
    // wins" read as apply_report_gate's own internal helper; nullopt if
    // `gate_log_path` doesn't exist or has no doctest summary line (a
    // report's OWN gate_log is only ever written after apply_report_gate
    // already confirmed this line exists, so a miss here means the file
    // has since been moved/deleted, not a report-time bug).
    [[nodiscard]] std::optional<std::string> read_gate_log_summary_line(const std::string& gate_log_path);
} // namespace kaarne::Mcp
