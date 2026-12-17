// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// A lane is a BARE ref, refs/heads/kaarne/lane-<name> (the new prefix only), that nobody checks
// out. It is moved only by the `git` tool's lane verbs, each a
// compare-and-swap
//     git update-ref -m "<ledger line>" <ref> <new> <old>
// run with cwd = the CALLER'S OWN worktree (refs are shared by every
// worktree of one repository) -- never in the primary checkout, which the
// lane code only ever reads (rev-parse HEAD, merge-base, for-each-ref,
// reflog, all with --no-optional-locks). The ref's reflog IS the lane
// ledger: lane_create / lane_merge / lane_rebase each write one line, so no
// table and no migration exist for lanes.
//
// This file is the shared, harness-free half: the name grammar, the ledger
// parse, the "due" rule (Q-LANE-LENGTH = A: <= 5 tasks or <= 1 day), the CAS
// helpers, and the lane_status data function the `git` tool's lane_status
// verb and GET /api/lanes both serve. Git runs through an injected runner
// (LaneGitRunner) so the caller decides where the dispatch mutex is
// released; DB reads (attach_lane_db_facts) are separate and run with it
// held. Nothing here writes the database.

#include "kaarne/Error.hpp"
#include "kaarne/Storage/BuildJobStore.hpp"
#include "kaarne/Storage/Database.hpp"
#include "kaarne/Storage/GateAttestationStore.hpp"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace kaarne::Mcp
{
    // A lane is <branch prefix>lane-<name> under Brand::kBranchPrefix only (a name under any other prefix is not
    // managed by this binary; the Chief re-creates the open old lanes under kaarne/ before this lands). A NEW lane gets the same prefix.
    inline constexpr std::string_view kLaneNamePrefix = "lane-";
    inline constexpr std::string_view kZeroSha = "0000000000000000000000000000000000000000";

    // Q-LANE-LENGTH = A: a lane is due for its sweep at 5 merged tasks or
    // one day after it was created, whichever comes first.
    inline constexpr int kLaneDueTasks = 5;
    inline constexpr std::int64_t kLaneDueAgeSeconds = 24 * 60 * 60;

    // ^kaarne/lane-[a-z0-9][a-z0-9-]{0,40}$ is the shape. Never
    // main/master, never a session branch.
    [[nodiscard]] bool is_lane_branch_name(std::string_view name);

    // "" when `name` is a valid lane name; otherwise ONE reason sentence.
    [[nodiscard]] std::string lane_name_refusal(std::string_view name);

    // lane_create only: "" when a NEW lane may take this name, i.e. a valid name under Brand::kActiveBranchPrefix -- the
    // same answer as lane_name_refusal (one prefix for the recogniser and the creator).
    [[nodiscard]] std::string lane_create_name_refusal(std::string_view name);

    // "refs/heads/" + name.
    [[nodiscard]] std::string lane_ref(std::string_view name);

    // `git <args>` in one fixed checkout -> {exit code, combined output}, or
    // an error sentence when git could not be run at all (spawn failure,
    // timeout, a spent budget).
    using LaneGitRunner = std::function<std::expected<std::pair<int, std::string>, std::string>(const std::vector<std::string>& args)>;

    // A bounded runner for `cwd`: every call shares ONE deadline of
    // `budget_ms`, and every call gets the read-safe prefix
    // (--no-optional-locks, no fsmonitor/gc/editor/colour). Does NOT touch
    // any mutex -- the caller releases dispatch_mutex_ around its use.
    [[nodiscard]] LaneGitRunner make_bounded_lane_git_runner(std::filesystem::path cwd, int budget_ms, std::string label);

    // ---- small git reads (any runner) -----------------------------------

    // HEAD of the runner's checkout, lowercase 40-hex.
    [[nodiscard]] std::expected<std::string, std::string> lane_git_head(const LaneGitRunner& git);
    // `rev^{commit}` -> lowercase 40-hex, nullopt when it does not resolve.
    [[nodiscard]] std::expected<std::optional<std::string>, std::string> lane_git_resolve(const LaneGitRunner& git, const std::string& rev);
    // The lane's tip, nullopt when the ref does not exist.
    [[nodiscard]] std::expected<std::optional<std::string>, std::string> lane_git_tip(const LaneGitRunner& git, std::string_view lane);
    // `ancestor` == `descendant` or one of its ancestors.
    [[nodiscard]] std::expected<bool, std::string> lane_git_is_ancestor(
        const LaneGitRunner& git, const std::string& ancestor, const std::string& descendant);
    // `git rev-list --count <from>..<to>`.
    [[nodiscard]] std::expected<std::int64_t, std::string> lane_git_count(const LaneGitRunner& git, const std::string& from, const std::string& to);
    // `git merge-base a b`, nullopt for unrelated histories.
    [[nodiscard]] std::expected<std::optional<std::string>, std::string> lane_git_merge_base(
        const LaneGitRunner& git, const std::string& a, const std::string& b);
    // `git rev-parse --git-common-dir`, absolute, forward slashes, lowercase
    // (a comparison key: two checkouts of ONE repository share it).
    [[nodiscard]] std::expected<std::string, std::string> lane_git_common_dir_key(const LaneGitRunner& git, const std::filesystem::path& cwd);
    // Every lane name under either prefix that passes the grammar, sorted.
    [[nodiscard]] std::expected<std::vector<std::string>, std::string> lane_git_list(const LaneGitRunner& git);

    // The lane a done report's
    // mergedTip landed in: the first lane ref of either prefix (by name) whose
    // tip is `sha` or descends from it, provided `sha` is NOT already on
    // main (not `primary_head` and not one of its ancestors -- every lane
    // descends from main, so without this any old main commit would count).
    // "" when no lane holds it. Reads only.
    [[nodiscard]] std::expected<std::string, std::string> lane_holding_commit(
        const LaneGitRunner& git, const std::string& sha, const std::string& primary_head);

    // ---- the ledger (the ref's reflog) -----------------------------------

    struct LaneLedgerEntry
    {
        std::string sha;          // the ref's value after this entry
        std::int64_t at_unix = 0; // reflog timestamp
        std::string line;         // the full -m message
        std::string verb;         // first word ("lane_create", "lane_merge", "lane_rebase", ... ; "" when empty)
        std::vector<std::pair<std::string, std::string>> fields; // every later "key=value" word, in order

        [[nodiscard]] std::string field(std::string_view key) const;
    };

    // Parses `git reflog show --date=unix --format=%gd%x1f%H%x1f%gs <ref>`
    // output (newest first) into OLDEST-FIRST entries. Lines that are not
    // of that shape (stderr noise) are skipped.
    [[nodiscard]] std::vector<LaneLedgerEntry> parse_lane_reflog(std::string_view output);

    // The ledger of `lane` read through `git` (oldest first). An absent
    // reflog is an empty ledger, not an error.
    [[nodiscard]] std::expected<std::vector<LaneLedgerEntry>, std::string> lane_git_ledger(const LaneGitRunner& git, std::string_view lane);

    struct LaneDue
    {
        int merges = 0;                       // lane_merge entries in the ledger
        std::optional<std::int64_t> created_at; // the lane_create entry (else the oldest entry), unix
        double age_hours = 0.0;
        bool tasks = false; // merges >= kLaneDueTasks
        bool age = false;   // age >= kLaneDueAgeSeconds
        [[nodiscard]] bool any() const { return tasks || age; }
    };

    [[nodiscard]] LaneDue lane_due(const std::vector<LaneLedgerEntry>& oldest_first, std::int64_t now_unix);

    // ---- CAS writes (the caller's OWN worktree runner only) --------------

    // One reason sentence for a ledger line the CAS must refuse to write
    // (empty, a newline, a quote or a backslash -- the line is passed as a
    // single quoted argv entry); "" when fine.
    [[nodiscard]] std::string lane_ledger_line_refusal(std::string_view line);

    struct LaneCasResult
    {
        bool applied = false;
        int exit_code = 0;
        std::string output; // git's combined output (the refusal, when !applied)
    };

    // `git update-ref --create-reflog -m <ledger> refs/heads/<lane> <new> <old>`;
    // `old` = kZeroSha means "the ref must not exist yet". `git` MUST be a
    // runner over the caller's own worktree -- never the primary checkout.
    [[nodiscard]] std::expected<LaneCasResult, std::string> lane_cas_update(
        const LaneGitRunner& own_worktree_git, std::string_view lane, const std::string& new_sha, const std::string& old_sha,
        const std::string& ledger_line);

    // `git update-ref -d refs/heads/<lane> <old>` (git deletes the ref's
    // reflog with it -- the caller reads the ledger first).
    [[nodiscard]] std::expected<LaneCasResult, std::string> lane_cas_delete(
        const LaneGitRunner& own_worktree_git, std::string_view lane, const std::string& old_sha);

    // The ledger verb of a
    // move undone because a sweep registered on the lane's prior tip while
    // the move was in flight: "lane_rollback of=<verb> from=<new> to=<tip>
    // sweep=<jobId|check-failed> session=<id>". lane_due counts a rollback
    // of a lane_merge as one merge fewer.
    inline constexpr std::string_view kLaneRollbackVerb = "lane_rollback";

    // TEST SEAM: the git tool's lane movers (lane_merge, both
    // lane_rebase forms) call run_lane_cas_window_hook(phase, action, lane,
    // tip) at two points: kLaneHookBeforeCas -- after their last "lane
    // frozen" check, immediately before the CAS (a test registers a sweep
    // job exactly inside that window) -- and kLaneHookAfterCas -- after an
    // applied CAS, before the post-move re-check (a test moves the lane
    // again there to prove the rollback never overwrites it). Unset (the
    // default, and always in production) it does nothing. Process-wide; a
    // test sets it with an RAII guard and clears it before returning.
    inline constexpr std::string_view kLaneHookBeforeCas = "before_cas";
    inline constexpr std::string_view kLaneHookAfterCas = "after_cas";
    using LaneCasWindowHook =
        std::function<void(std::string_view phase, std::string_view action, std::string_view lane, const std::string& tip)>;
    void set_lane_cas_window_hook_for_testing(LaneCasWindowHook hook);
    void run_lane_cas_window_hook(std::string_view phase, std::string_view action, std::string_view lane, const std::string& tip);

    // ---- lane_status (the tool verb and GET /api/lanes) -------------------

    struct LaneCommit
    {
        std::string sha;
        std::string subject;
        std::vector<Storage::GateAttestationRow> lane_rows; // scope="lane" and scope="web" rows on this commit (any session)
    };

    struct LaneStatus
    {
        std::string name;
        std::string tip;
        std::string primary_tip;
        std::string merge_base; // "" for unrelated histories
        std::int64_t ahead = 0;  // commits on the lane not on main
        std::int64_t behind = 0; // commits on main not on the lane
        std::vector<LaneCommit> commits; // main..tip, newest first, at most kLaneStatusCommitCap
        bool commits_truncated = false;
        std::vector<LaneLedgerEntry> ledger; // oldest first
        LaneDue due;
        // DB half (attach_lane_db_facts):
        std::vector<Storage::GateAttestationRow> full_rows; // scope="full" rows on the tip (any session)
        std::optional<Storage::BuildJobRow> sweep_job;      // the lane's RUNNING sweep on the tip (find_lane_sweep_job)
        std::string sweep_why;                              // why sweep_job counts as the lane's ("" when none)
    };

    inline constexpr int kLaneStatusCommitCap = 50;

    // The git half, read in `git`'s checkout (the primary, read-only):
    // `lane` given -> exactly that lane (an Error string when it does not
    // exist); nullopt -> every lane ref of either prefix.
    [[nodiscard]] std::expected<std::vector<LaneStatus>, std::string> read_lane_git_status(
        const LaneGitRunner& git, const std::optional<std::string>& lane, std::int64_t now_unix);

    // The job that freezes a lane, and the one-clause reason it counts as
    // THE LANE'S sweep (for the refusal message).
    struct LaneSweepJob
    {
        Storage::BuildJobRow job;
        std::string why;
    };

    // The lane's sweep in flight, or nullopt. A job freezes the lane only
    // when ALL hold:
    //   1. it is RUNNING (a queued job has not started a sweep);
    //   2. it is top-level (attempt_of empty) and a sweep action: `test`/`all`,
    //      or a `webtest` that is not scope=browser (the sweep of a web-only
    //      lane tip);
    //   3. it is not a light job (targets carry neither scope=quick nor
    //      scope=touched -- those never attest a lane tip);
    //   4. its head_sha is `tip`;
    //   5. it is the lane's (lane_sweep_job_belongs, `ledger` oldest first):
    //      the job's session is in the spawned_by subtree of the lane owner's
    //      rotation lineage (the ledger's lane_create owner=), or named
    //      session= in the ledger, or a Verifier-policy session whose job
    //      origin matches the lane (the lane_create task=/origin=, a task of
    //      that origin plan, or a ledger task=). With the
    //      owner's row reaped the subtree is walked from the lineage the
    //      owner rooted, then the origin-matched Verifier rule decides
    //      ("origin-matched Verifier, owner row reaped"); a foreign job is
    //      not the lane's. An operator (sessionless) job counts only in the
    //      lane's sweep worktree (the working_dir of a ledger session=).
    //      SAFE FALLBACK (counts as the lane's): no lane_create owner or an
    //      operator-owned lane, the job session's row gone, an unresolvable
    //      binding; a DB error is an Error, which every mover refuses on.
    [[nodiscard]] std::expected<std::optional<LaneSweepJob>, Error> find_lane_sweep_job(
        Storage::Database& db, std::string_view tip, const std::vector<LaneLedgerEntry>& ledger);

    // Rule 5 alone: nullopt = demonstrably NOT the lane's; otherwise the
    // reason it counts as the lane's. Reads only (agent_session, work_link,
    // the role binding, work tasks).
    [[nodiscard]] std::expected<std::optional<std::string>, Error> lane_sweep_job_belongs(
        Storage::Database& db, const Storage::BuildJobRow& job, const std::vector<LaneLedgerEntry>& ledger);

    // The DB half: full rows on each tip, lane + web rows per lane commit, the
    // sweep job. Reads only.
    [[nodiscard]] std::expected<void, Error> attach_lane_db_facts(Storage::Database& db, std::vector<LaneStatus>& lanes);

    [[nodiscard]] nlohmann::json lane_status_json(const LaneStatus& lane);
    [[nodiscard]] nlohmann::json lane_ledger_json(const std::vector<LaneLedgerEntry>& ledger);
} // namespace kaarne::Mcp
