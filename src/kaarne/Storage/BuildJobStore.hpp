// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The storage layer for the `build` MCP tool: one row per
// invocation that actually spawns a worktree's generated
// kaarne-build.bat/.sh (Worktree.cpp's own launcher -- this store never
// re-derives the build recipe, only records what ran and how it ended).
//
// Lifecycle is three writes, always in this order:
//   1. create_build_job -- mints job_id, status='queued'. Everything
//      known BEFORE the subprocess is spawned (session/origin/repo/
//      working_dir/action/system/targets/head_sha) lands here.
//   2. start_build_job_running -- status='running', started_at=now, plus
//      the two fields only known once AgentProcess::spawn actually
//      succeeded (os_pid, the resolved launcher script path as
//      `image_path`) and the log file's own on-disk path (`log_path` --
//      named with job_id, so it can't be computed until step 1 minted
//      one).
//   3. finish_build_job -- status/exit_code/summary_json, finished_at=now.
//      `summary_json` carries the last-N-lines tail (stored raw; the
//      gate-policy pass is what actually parses a one-line summary and a
//      verdict out of it -- this store never interprets it). `verdict` is
//      NEVER written by the three-write lifecycle -- left NULL for the
//      gate-policy pass to fill in later.
//
// A job that never reaches step 2 or 3 (the process hosting the
// background thread died mid-build) is simply a row stuck at 'queued' or
// 'running' forever -- this three-write lifecycle has no reconciliation
// pass for that (concurrency/lifecycle is another component's job, not
// this one's); status value 'orphaned' exists in the CHECK vocabulary for
// that pass to use, but nothing in this lifecycle ever writes it.

#include "kaarne/Error.hpp"
#include "kaarne/Storage/Database.hpp"

#include <cstdint>
#include <expected>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace kaarne::Storage
{
    struct BuildJobRow
    {
        std::string job_id;
        std::string session_id;  // "" = the bare operator (no owning session)
        std::string origin_kind; // "" (ad-hoc) | "plan" | "task" | "question" -- copied from the session's own 'spawned' work_link at spawn time, never a live join
        std::string origin_id;
        std::optional<std::int64_t> repo_id;
        std::string working_dir;
        std::string runner = "local"; // the runner convention; always "local" in v1
        std::string action;           // "configure" | "build" | "test" | "all" -- the kaarne-build.bat/.sh mode this job ran
        std::string system;           // kaarne::Build::to_string(profile.system), resolved once at spawn
        std::string targets_json;     // "" = none; a raw JSON array string otherwise (Storage stays JSON-free)
        std::string head_sha;         // worktree HEAD at spawn -- a Verifier may cite this job by id when this matches exactly
        std::string status;           // queued | running | succeeded | failed | cancelled | orphaned | orphaned-alive
        std::optional<std::int64_t> os_pid;
        std::string image_path; // the resolved launcher script path actually spawned ("" until running)
        std::string log_path;   // build_root()/jobs/<repo-slug>/<branch-slug>/<jobId>.log ("" until running)
        std::string queued_at;
        std::string started_at;  // "" until running
        std::string finished_at; // "" until finished
        std::optional<int> exit_code;
        std::string summary_json; // raw TEXT (Storage stays JSON-free); stored as {"tail": [...]} and nothing else
        std::string verdict;      // never written by the three-write lifecycle -- the gate-policy pass's own
        std::string attempt_of;   // never written by the three-write lifecycle -- no retry mechanism exists yet
        // The four-file canary (ToolsBuild.cpp's own canary_file_paths):
        // "" until recorded. `canary_baseline_json` is written once, right
        // before a TOP-LEVEL job's own subprocess spawns
        // (set_build_job_canary_baseline); `canary_result` is written once
        // the process exits (set_build_job_canary_result) -- "identical" or
        // "MISMATCH <path>". A rerun child (attempt_of non-empty) never
        // records either -- see run_job_to_completion's own `check_canary`
        // parameter.
        std::string canary_baseline_json;
        std::string canary_result;
    };

    // Everything create_build_job needs, all known before the subprocess
    // is ever spawned.
    struct BuildJobDraft
    {
        std::string session_id; // "" = the bare operator
        std::string origin_kind;
        std::string origin_id;
        std::optional<std::int64_t> repo_id;
        std::string working_dir; // required
        std::string runner = "local";
        std::string action;       // required
        std::string system;       // "" = unresolved/unknown
        std::string targets_json; // "" = none
        std::string head_sha;     // "" = unresolved (e.g. `git rev-parse HEAD` failed)
        // "" = a real top-level job; a
        // NON-empty job_id here marks this row as a gate-driven RERUN
        // CHILD of that job (the one red run alone, or the trailing full
        // rerun) — ToolsBuild.cpp's own verdict state machine is the only
        // writer of a non-empty value.
        std::string attempt_of;
    };

    // Refuses (Error) an empty working_dir or action -- everything else is
    // optional. Born 'queued', queued_at=now. Returns the minted job_id
    // (the table's own `bj_` + random-hex DEFAULT).
    [[nodiscard]] std::expected<std::string, Error> create_build_job(Database& db, const BuildJobDraft& draft);

    // Transitions a 'queued' row to 'running' -- sets started_at=now plus
    // the three fields only knowable once the subprocess actually spawned.
    // Conditional on
    // status='queued'. true = the row started; false = it was not queued
    // (a canceller closed it meanwhile, or it already left the queue) or the
    // job_id is unknown -- the row is left exactly as it was, never an Error.
    // A false answer means the job is no longer this caller's to run: abandon
    // it (kill a just-spawned child, close nothing the canceller closed).
    [[nodiscard]] std::expected<bool, Error> start_build_job_running(
        Database& db, std::string_view job_id, std::optional<std::int64_t> os_pid, std::string_view image_path, std::string_view log_path);

    // A PHASED test
    // job runs several processes one after another on ONE row; each later
    // step re-points os_pid/image_path at its own live child (so a TIER 2
    // cancel from another process kills the right tree) WITHOUT touching
    // status/started_at (start_build_job_running only starts a 'queued'
    // row, so it refuses a later step's row). Conditional: only a row
    // still 'running' is updated. true = updated; false = the row is no
    // longer running (cancelled/orphaned meanwhile) -- the caller must not
    // continue that step.
    [[nodiscard]] std::expected<bool, Error> set_build_job_running_process(
        Database& db, std::string_view job_id, std::optional<std::int64_t> os_pid, std::string_view image_path);

    // Terminal transition -- sets status/exit_code/summary_json,
    // finished_at=now. `status` must be one of the CHECK vocabulary's
    // terminal values (succeeded|failed|cancelled|orphaned); refused
    // (Error) otherwise -- this is the one place a caller could otherwise
    // silently violate the schema's own CHECK constraint with a typo'd
    // string. Same no-op-for-unknown-job_id best-effort tier as
    // start_build_job_running above.
    [[nodiscard]] std::expected<void, Error> finish_build_job(
        Database& db, std::string_view job_id, std::string_view status, std::optional<int> exit_code, std::string_view summary_json);

    // The ONE write finish_build_job deliberately leaves for this function
    // (BuildJobStore.hpp's own header comment on step 3): `verdict` is one of green|green_after_rerun|red|
    // inconclusive, computed by ToolsBuild.cpp's job-thread state machine
    // once a `test` job's own rerun chain (if any) has fully concluded.
    // Callable against ANY row regardless of status — a best-effort,
    // no-op-for-unknown-job_id write, same tier as start_build_job_running/
    // finish_build_job above (the background thread calling this has no
    // good recovery path if the row somehow vanished underneath it
    // either). Never validates `verdict` against a fixed vocabulary the
    // way finish_build_job validates `status` — the CHECK constraint
    // living in this table's own schema is deliberately absent for this
    // column (Schema.cpp's own build_job DDL), so a future verdict value
    // never needs a schema migration to add.
    [[nodiscard]] std::expected<void, Error> set_build_job_verdict(Database& db, std::string_view job_id, std::string_view verdict);

    // The
    // canary's two writes, both best-effort/no-op-for-unknown-job_id, same
    // tier as set_build_job_verdict above. `canary_baseline_json` is called
    // once, right before a top-level job's own subprocess spawns (the
    // four-file mtime+sha256 snapshot, ToolsBuild.cpp's own
    // canary_snapshot_to_json); `canary_result` is called once the process
    // exits, after re-snapshotting and comparing against that baseline --
    // "identical" or "MISMATCH <path>" (ToolsBuild.cpp's own
    // compare_canary_snapshots). Neither validates its own string argument
    // against a fixed vocabulary (unlike finish_build_job's `status`) --
    // same "no CHECK constraint on this column" stance as set_build_job_
    // verdict's own header comment.
    [[nodiscard]] std::expected<void, Error> set_build_job_canary_baseline(
        Database& db, std::string_view job_id, std::string_view canary_baseline_json);
    [[nodiscard]] std::expected<void, Error> set_build_job_canary_result(Database& db, std::string_view job_id, std::string_view canary_result);

    // The ONE write reconcile_build_jobs_at_startup (below) makes for its
    // own "pid alive, image matches" branch. Deliberately NOT finish_build_
    // job: this job has not finished — the process is genuinely still
    // running, just no longer observed by any reader thread in this kaarned
    // lifetime — so finished_at/exit_code/summary_json are left exactly as
    // they were (NULL, same as any other 'running' row), only `status`
    // moves to 'orphaned-alive'. Same no-op-for-unknown-job_id best-effort
    // tier as start_build_job_running/finish_build_job above.
    [[nodiscard]] std::expected<void, Error> mark_build_job_orphaned_alive(Database& db, std::string_view job_id);

    // nullopt (not Error) for an unknown job_id.
    [[nodiscard]] std::expected<std::optional<BuildJobRow>, Error> get_build_job(Database& db, std::string_view job_id);

    // Every job for one session, newest first -- `status`(action="status")
    // and a future board panel's own listing need, without a caller
    // hand-rolling the ORDER BY.
    [[nodiscard]] std::expected<std::vector<BuildJobRow>, Error> list_build_jobs_for_session(Database& db, std::string_view session_id);

    // The bounded, newest-first listing GET /api/build-jobs is thin over:
    // `session_id`/`working_dir` are independently optional and ANDed
    // together when both are given (an exact match against the row's own
    // column either way -- `working_dir` is never a path-prefix match).
    // Neither filter given returns the newest `limit` rows across every
    // job this table has ever recorded -- the board's own "Build jobs"
    // card uses exactly that shape (running/queued rows plus the last 10
    // finished, sliced client-side from one bounded fetch), never a
    // second, unfiltered query just to get the global view. `limit` is
    // trusted as already-clamped-sane by the caller, same as every other
    // caller-supplied bound elsewhere in this codebase (the HTTP route is
    // what actually enforces a sane default/ceiling, per the
    // "Storage stays a thin, trusting layer" convention).
    [[nodiscard]] std::expected<std::vector<BuildJobRow>, Error> list_build_jobs(
        Database& db, const std::optional<std::string>& session_id, const std::optional<std::string>& working_dir, std::int64_t limit);

    // GET /api/agent-sessions/worktrees' own per-
    // worktree "last job: <verdict> <ago>" chip must come from ONE
    // bounded query per card refresh, never a per-row lookup against this
    // table (that route is a one-shot fetch per card, not the
    // continuously-polled agent-sessions list route -- but the SAME "no per-row DB read" discipline
    // still applies to it, since a worktree count that grows over time
    // would otherwise reproduce the identical shape of mistake one layer
    // down). One query, one IN-list bound to every session_id the
    // caller's own worktree snapshot already holds; returns at most one
    // row per session_id -- the newest by (queued_at DESC, rowid DESC),
    // the exact ordering every other list function in this file already
    // uses -- keyed by session_id so the caller does a plain map lookup
    // per row instead of a second scan. Empty `session_ids` short-
    // circuits to an empty map without ever touching the database (an
    // empty SQL IN-list is invalid) -- the exact case an empty worktree
    // snapshot produces.
    [[nodiscard]] std::expected<std::unordered_map<std::string, BuildJobRow>, Error> list_latest_build_job_per_session(
        Database& db, const std::vector<std::string>& session_ids);

    // Every job for
    // one session that is still queued|running, i.e. the exact set a
    // session-termination path (the stop route, orchestrator(action=
    // "stop"), drain_and_reap_sessions's own reap pass) must cancel so a
    // job never keeps running/holding a slot after its owning session is
    // gone. A plain subset of list_build_jobs_for_session's own rows,
    // exposed separately so a caller doesn't have to pull every terminal
    // job for a long-lived session just to find the (usually zero, rarely
    // one) still-live ones.
    [[nodiscard]] std::expected<std::vector<BuildJobRow>, Error> list_active_build_jobs_for_session(
        Database& db, std::string_view session_id);

    // Every row
    // still 'queued', oldest first (queued_at ASC, rowid ASC as a
    // tiebreak for same-timestamp rows) -- the exact FIFO order
    // Mcp::Tools::reconcile_queued_build_jobs_at_startup (ToolsBuild.hpp)
    // re-enqueues them into the FRESH in-memory Orchestrator::
    // BuildJobScheduler this new kaarned process just started with an
    // empty queue, so a restart never silently reorders (or drops)
    // whichever jobs were already waiting their turn. See reconcile_
    // build_jobs_at_startup's own TODO comment below for why this is
    // a SEPARATE function rather than folded into that one's own
    // 'running'-only pass.
    [[nodiscard]] std::expected<std::vector<BuildJobRow>, Error> list_queued_build_jobs(Database& db);

    // Every row still 'running', oldest-started first (started_at ASC,
    // rowid ASC tiebreak) -- the analogue of list_queued_build_jobs above
    // for the OTHER half of "what currently occupies a scheduler slot".
    // ToolsBuild.cpp's own per-queued-job etaSec (build_machine_status_
    // json) needs this to know which job(s) are already occupying the
    // SAME (class, repo) bucket a queued row is waiting behind -- a
    // queued job can never start until every currently-running job in
    // its own bucket finishes, regardless of how many OTHER queued jobs
    // sit ahead of it in the in-memory FIFO.
    [[nodiscard]] std::expected<std::vector<BuildJobRow>, Error> list_running_build_jobs(Database& db);

    // The gap left open by build-wait: `status`'s own etaSec
    // is machine-wide and sourced purely from the LIVE process
    // tracker/gate-lock state (is something running right now?) -- it has
    // no notion of how long a given action actually tends to take. This
    // is that missing piece: the median wall-clock duration (finished_at
    // - started_at, in seconds) of the most recent `limit` build_job rows
    // that ACTUALLY ran to completion (status IN ('succeeded','failed') --
    // 'cancelled'/'orphaned'/'orphaned-alive' never represent a genuine
    // elapsed-work duration, so they're excluded) for one exact `action` +
    // `repo_id` pair, newest-finished first. `repo_id` is an EXACT match,
    // nullopt vs a real id are never merged (a bare-operator run with no
    // repo_id is its own history bucket) -- mirrors scheduler_key_for's
    // own repo-first keying (ToolsBuild.cpp) so the estimate is scoped to
    // the exact bucket a queued job actually waits in. nullopt (not an
    // Error) when this action+repo pair has no completed history yet --
    // the caller's own fallback constant (ToolsBuild.cpp's
    // kBuildJobEtaFallbackSec) covers that case, never this function.
    [[nodiscard]] std::expected<std::optional<double>, Error> median_build_job_duration_sec(
        Database& db, std::string_view action, std::optional<std::int64_t> repo_id, int limit = 20);

    // The pid-only last-resort cancel
    // path: used when NO live handle exists in THIS process for `job_id`
    // (Orchestrator::BuildJobRegistry has nothing registered for it -- a
    // prior kaarned lifetime spawned this job, or this process is simply a
    // different one than whichever spawned it). Mirrors Storage::
    // stop_by_pid's own OpenProcess/QueryFullProcessImageNameW pid-reuse
    // guard (AgentSessionStore.cpp) applied to a build_job row instead of
    // an agent_session one -- duplicated rather than shared, same "no
    // shared helper across Storage:: files" convention every store in this
    // directory already follows for its own small per-file copies -- using
    // the row's OWN recorded image_path as the expected image (a build_job
    // row already has a natural home for it, unlike agent_session, so
    // there is no separate caller-supplied `expected_image_path`
    // parameter here the way AgentSessionStore::stop_by_pid needs one).
    //
    // Refuses (touches neither the process nor the row) when: the job
    // doesn't exist, is already terminal (succeeded|failed|cancelled|
    // orphaned), os_pid is NULL, OpenProcess fails, QueryFullProcessImageNameW
    // fails, or the image mismatches -- same "refuse, never guess"
    // discipline as stop_by_pid. On a genuine match: kill_descendant_tree
    // (root_process_handle-pinned, a nonzero settle budget) so cmd -> ninja
    // -> cl grandchildren die exactly the way AgentProcess::kill() would,
    // then TerminateProcess on the recorded pid itself, then
    // finish_build_job(..., "cancelled", ...) -- regardless of whether the
    // bounded wait afterward actually observed the exit (TerminateProcess
    // was already issued, same "intent-plus-action, not a confirmed-dead
    // certificate" tier as stop_by_pid's own header comment).
    [[nodiscard]] std::expected<void, Error> stop_build_job_by_pid(Database& db, std::string_view job_id);

    // Test seam (the twin of AgentSessionStore's
    // set_stop_by_pid_before_terminate_hook_for_testing): it
    // runs inside stop_build_job_by_pid immediately before its terminate
    // call, AFTER the pid-reuse guard has opened and image-verified the
    // process and after the descendant pre-pass, with the recorded pid. Lets
    // a test make "the job's process died right as the stop reached for it"
    // deterministic (kill it inside the hook and wait for it to be signaled)
    // instead of racing the OS's asynchronous teardown against the image
    // query. Unset (the default, and always in production) it does nothing.
    // Process-wide; a test sets it with an RAII guard and clears it (an
    // empty function) before returning.
    using StopBuildJobByPidBeforeTerminateHook = std::function<void(std::int64_t pid)>;
    void set_stop_build_job_by_pid_before_terminate_hook_for_testing(StopBuildJobByPidBeforeTerminateHook hook);

    // STARTUP RECONCILE -- mirrors
    // reconcile_runner_sessions' own pid-liveness discipline
    // (AgentSessionStore.hpp) for build_job rows: a 'running' row can
    // survive a kaarned restart with nobody left tracking its subprocess
    // (the background std::jthread that owned it, run_build_job_in_
    // background in ToolsBuild.cpp, died with the old kaarned process).
    // This is the ONE place that decides what happens to such a row --
    // NEVER re-run (the queue/scheduler owns picking anything back
    // up, not this function), NEVER killed (a genuinely still-alive,
    // correctly-imaged process is left completely untouched), only ever
    // reclassified:
    //
    //   - os_pid NULL: nothing to verify liveness against -- treated the
    //     same as "pid is gone" (orphaned), never assumed alive.
    //   - os_pid set, pid genuinely gone (a snapshot walk confirms it):
    //     orphaned.
    //   - os_pid set, pid alive, but QueryFullProcessImageNameW's live
    //     answer for it no longer matches the row's own recorded
    //     image_path (a DIFFERENT process now happens to own that exact
    //     numeric pid -- the PID-reuse hazard this codebase's standing
    //     rule exists for): orphaned. This is classification only -- no
    //     handle with PROCESS_TERMINATE is ever opened for this check, and
    //     nothing is ever terminated by it.
    //   - os_pid set, pid alive, image matches: 'orphaned-alive'. RESOLVED:
    //     this was a disclosed gap (left 'running' as-is, silently implying
    //     a reader thread still watched it) -- the design chose a distinct
    //     terminal-adjacent status value over
    //     re-attaching a reader thread to the still-alive process (harder:
    //     would need to re-derive the log offset and resume exit-
    //     observation from a position this new kaarned lifetime never
    //     recorded). mark_build_job_orphaned_alive (below) makes this
    //     write -- status only, finished_at/exit_code/summary_json stay
    //     NULL since the job genuinely has not finished. This is STILL
    //     classification only: no handle with PROCESS_TERMINATE is ever
    //     opened for this branch, and nothing is ever terminated by it --
    //     the process is real, still running, and was never asked to be
    //     killed. What changes is honesty: status/tail read paths now say
    //     'orphaned-alive' plainly instead of 'running', so a caller polling
    //     this job stops expecting the daemon to ever resolve it further --
    //     is_terminal_build_status (ToolsBuild.cpp) treats it as terminal
    //     for exactly that reason. A future task MAY still revisit real
    //     reader-thread re-attachment for this branch; nothing here
    //     precludes it.
    //
    //   'queued' rows are left completely untouched BY THIS FUNCTION.
    //   The spawn is synchronous within one call (create_build_job ->
    //   AgentProcess::spawn -> start_build_job_running, all before the
    //   `build` tool call ever returns) -- a row stuck at 'queued' across
    //   a restart means kaarned died in that narrow window before ever
    //   spawning anything, so there is no PROCESS to reconcile at all
    //   here. RESOLVED: the
    //   real queue this comment used to say didn't exist yet now does
    //   (Orchestrator::BuildJobScheduler) -- rebuilding its in-memory FIFO
    //   from these rows needs a live Server (write_queue, the launcher-
    //   path/BuildProfile machinery ToolsBuild.cpp's own run_build_job_
    //   in_background needs), which doesn't exist yet at THIS call site
    //   (Server.cpp calls this against a raw pre-Server `db` local, per
    //   this function's own Server.cpp call site comment) -- see list_
    //   queued_build_jobs above and Mcp::Tools::reconcile_queued_build_
    //   jobs_at_startup (ToolsBuild.hpp), called separately from Server.cpp
    //   once `server` itself exists.
    //
    // Returns the job_ids marked STRICTLY 'orphaned' by this call (empty =
    // nothing needed reconciling) -- same "report what changed" convention
    // as reconcile_runner_sessions. Deliberately excludes job_ids marked
    // 'orphaned-alive': that branch's own process is untouched and still
    // genuinely running, not the "gone/abandoned" fact this return value
    // exists to report -- a caller wanting the alive-but-untracked set too
    // re-fetches by status='orphaned-alive' instead.
    [[nodiscard]] std::expected<std::vector<std::string>, Error> reconcile_build_jobs_at_startup(Database& db);
} // namespace kaarne::Storage
