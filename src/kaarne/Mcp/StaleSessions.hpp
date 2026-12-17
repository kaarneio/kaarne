// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The
// stale rule, its inputs, and the maintenance listing / dry-run planning the
// /api/agent-sessions/stale and /api/agent-sessions/purge routes share.
//
// A session is STALE iff
//   status in {exited, killed}
//   AND closedAt is at least N hours old (N = the daemon's
//       session_reap_after_hours setting, read once per process; 0 = 24.
//       Reusing the setting does NOT turn the automatic reaper on)
//   AND it is not the target of a HELD BRANCH: its working_dir is an
//       orchestrator worktree whose branch has commits that are not merged
//       into the primary checkout's HEAD (git for-each-ref --no-merged)
//   AND it has no live registry process
//   AND it is not a rotation predecessor whose successor is live
//   AND no session below it (spawned_by, any depth) is still running.
// The exclusions are checked in that order, and the first one that applies
// names the verdict. The rule itself (evaluate_session_staleness) is pure.
// The DB facts come from three small queries per request (load_stale_db_facts).
// The held-branch facts are read-only git: one `worktree list` plus one
// `for-each-ref --no-merged` per repo, cached for 30 s. Callers must run
// resolve_stale_worktree_facts outside dispatch_mutex_ and off the WriteQueue
// writer thread.
//
// That git round never runs on
// a caller's thread any more. One background refresher thread (started on
// demand, gone when its queue is empty) runs each repo's round single-flight
// and stamps the snapshot when git has FINISHED; a failed or timed-out round
// keeps the last good snapshot and is not retried for 30 s. A caller reads
// the cache once for its whole path list (one round per repo per pass, never
// one per path), queues what is missing or expired, and never waits on a git
// mutex: see ResolveOptions for how long it may wait for the refresher.

#include "kaarne/Error.hpp"
#include "kaarne/Storage/AgentSessionStore.hpp"
#include "kaarne/Storage/Database.hpp"

#include <nlohmann/json.hpp>

#include <chrono>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace kaarne::Mcp::Stale
{
    enum class Exclusion
    {
        None,           // stale
        NotFinished,    // status is not exited/killed
        NoClosedAt,     // finished but closedAt missing/unparseable -- never guessed stale
        TooRecent,      // closed less than N hours ago
        HeldBranch,     // its worktree's branch holds commits not merged into the primary's HEAD
        LiveProcess,    // the registry still has a live process for it
        LiveSuccessor,  // a rotation predecessor whose successor is live
        LiveDescendant, // a session below it (spawned_by, any depth) is running
    };

    // "heldBranch", "liveSuccessor", ... -- the `excluded` keys and the
    // purge route's refusal reasons. "" for Exclusion::None.
    [[nodiscard]] std::string_view exclusion_key(Exclusion exclusion);

    struct RuleInput
    {
        std::string_view status;
        std::string_view closed_at; // storage "YYYY-MM-DD HH:MM:SS" UTC (ISO 'T'/'Z' also accepted)
        std::int64_t now_epoch_seconds = 0;
        int older_than_hours = 24;
        bool held_branch = false;
        bool live_process = false;
        bool live_successor = false;
        bool live_descendant = false;
    };

    struct Verdict
    {
        bool stale = false;
        Exclusion exclusion = Exclusion::NotFinished;
        std::int64_t age_seconds = -1; // -1 = no parseable closedAt
        std::string reason;            // "exited 31h ago" when stale, "" otherwise
    };

    // THE RULE. Boundary: age >= older_than_hours * 3600 is stale; one second
    // less is not.
    [[nodiscard]] Verdict evaluate_session_staleness(const RuleInput& input);

    // "YYYY-MM-DD HH:MM:SS" (or with 'T' / trailing 'Z') as UTC epoch seconds.
    [[nodiscard]] std::optional<std::int64_t> parse_utc_timestamp(std::string_view text);

    // The daemon's N: session_reap_after_hours (0 = 24), resolved on first use
    // and then fixed for the life of the process ("read at startup").
    [[nodiscard]] int default_stale_after_hours();

    [[nodiscard]] std::int64_t now_epoch_seconds();

    struct DbFacts
    {
        std::unordered_set<std::string> running;
        // Every session with a running session at or below it via spawned_by
        // (the running rows themselves included).
        std::unordered_set<std::string> has_running_below;
        // predecessor id -> successor id, for every rotation link.
        std::unordered_map<std::string, std::string> successor_of;
    };

    // Three small queries; no per-row walk.
    [[nodiscard]] std::expected<DbFacts, Error> load_stale_db_facts(Storage::Database& db);

    struct WorktreeFacts
    {
        std::filesystem::path path;
        std::string branch; // "" = unknown (detached / not listed and no derivable name)
        bool exists = false;
        bool held = false;
    };
    using WorktreeFactsMap = std::unordered_map<std::string, WorktreeFacts>; // keyed by worktree_key()

    // The path-identity key used across this module (generic separators, no
    // trailing slash, case-folded on Windows).
    [[nodiscard]] std::string worktree_key(const std::filesystem::path& path);

    // True iff `working_dir` is an orchestrator worktree a purge could reap:
    // under central_worktrees_root(), not a hardcoded protected slug.
    [[nodiscard]] bool is_managed_worktree(const std::string& working_dir);

    // How a caller of resolve_stale_worktree_facts reads the refresher's cache.
    //   Poll  (the board, GET /:id, orchestrator sessions/get): any good
    //         snapshot answers at once, however old (an expired one is
    //         refreshed in the background meanwhile); with none yet the
    //         caller waits at most `wait` (kStalePollWait) for the first round.
    //   Fresh (DELETE /:id's held check, plan_stale = GET .../stale and the
    //         purge): only a snapshot younger than the 30 s TTL counts -- the
    //         guarantee these destructive decisions always had -- and the
    //         caller waits at most `wait` (kStaleFreshWait) for one.
    // Either way, what is still unknown when the wait ends is answered
    // conservatively: held = the directory exists (never guessed safe).
    enum class Freshness
    {
        Poll,
        Fresh,
    };
    // <= 2 s overall for the poll path: the route's slow-io
    // window also covers its re-lock of dispatch_mutex_ after this wait.
    inline constexpr std::chrono::milliseconds kStalePollWait{1000};
    inline constexpr std::chrono::milliseconds kStaleFreshWait{25000};
    struct ResolveOptions
    {
        Freshness freshness = Freshness::Poll;
        std::chrono::milliseconds wait = kStalePollWait;
    };
    [[nodiscard]] inline ResolveOptions fresh_resolve_options()
    {
        return ResolveOptions{.freshness = Freshness::Fresh, .wait = kStaleFreshWait};
    }

    // Git, read-only, cached, on the refresher thread (see above). Never call
    // under dispatch_mutex_ or on the WriteQueue writer thread (the wait is
    // bounded, but it is still a wait). A path whose repo cannot be resolved
    // is returned held=true when it still exists (conservative), held=false
    // when the directory is already gone (nothing on disk to lose; purge
    // never deletes branches).
    [[nodiscard]] WorktreeFactsMap resolve_stale_worktree_facts(
        const std::vector<std::filesystem::path>& worktree_paths, const ResolveOptions& options = {});

    // The refresher thread's owner handle. While one lives nothing changes;
    // when the LAST one is destroyed the refresher is stopped (between two git
    // calls -- run_git itself is bounded by its own timeouts) and joined, and
    // a later caller may start a new one. The daemon's GET /api/agent-sessions
    // route holds one, so the end of a Server's HTTP serving joins the thread.
    // A process that never takes one (a stdio server, a unit test) gets the
    // same join at exit. The thread touches nothing but this module's own
    // cache and run_git: never db(), the session registry or dispatch_mutex_.
    class RefresherOwner
    {
    public:
        RefresherOwner();
        ~RefresherOwner();
        RefresherOwner(const RefresherOwner&) = delete;
        RefresherOwner& operator=(const RefresherOwner&) = delete;
    };

    // Stops and joins the refresher (any git call inside a test's
    // ScopedGitRunnerOverride must be released first), then empties every
    // cache and restores the default TTLs.
    void clear_stale_caches_for_test();
    // Shorter snapshot TTL / failure hold for a test; clear_stale_caches_for_test restores 30 s / 30 s.
    void set_stale_ttls_for_test(std::chrono::milliseconds snapshot_ttl, std::chrono::milliseconds failure_ttl);

    using VerdictMap = std::unordered_map<std::string, Verdict>;
    using LiveSessions = std::unordered_map<std::string, bool>; // AgentSessionRegistry::snapshot_live_sessions()

    // Phase A (pure): the managed worktrees of the rows that pass every check
    // except the held-branch one -- the only rows git has to be asked about.
    [[nodiscard]] std::vector<std::filesystem::path> held_check_paths(
        const std::vector<Storage::AgentSessionRow>& rows, const DbFacts& facts, const LiveSessions& live, std::int64_t now,
        int older_than_hours);

    // Phase B (pure): the verdict for every row. A managed worktree missing
    // from `worktrees` is treated as held (never guessed safe).
    [[nodiscard]] VerdictMap evaluate_rows(
        const std::vector<Storage::AgentSessionRow>& rows, const DbFacts& facts, const LiveSessions& live, std::int64_t now,
        int older_than_hours, const WorktreeFactsMap& worktrees);

    // Convenience for a caller that may read `db` directly (it holds the lock
    // that protects it): facts + phase A, then `run_git_unlocked` (which must
    // release that lock around resolve_stale_worktree_facts), then phase B.
    // `run_git_unlocked` is called at most once, and only when phase A found
    // something to check.
    using GitPhase = std::function<WorktreeFactsMap(const std::vector<std::filesystem::path>&)>;
    [[nodiscard]] std::expected<VerdictMap, Error> compute_verdicts(
        Storage::Database& db, const std::vector<Storage::AgentSessionRow>& rows, const LiveSessions& live, std::int64_t now,
        int older_than_hours, const GitPhase& run_git_unlocked);

    // `stale` + `staleReason` on a session JSON row. `always` = false keeps the
    // row unchanged unless it is stale (sparse rows).
    void apply_stale_fields(nlohmann::json& row_json, const VerdictMap& verdicts, const std::string& session_id, bool always);

    // ---------------------------------------------------------------------
    // Maintenance listing (GET /api/agent-sessions/stale) and purge planning
    // (POST /api/agent-sessions/purge).
    // ---------------------------------------------------------------------

    struct SessionLinks
    {
        std::optional<std::string> origin_kind;
        std::optional<std::string> origin_id;
        std::optional<std::string> spawned_by;
    };

    // Everything the DB has to say, gathered in ONE pass (run it as one
    // WriteQueue job): every session row (all workspaces -- the shared-
    // worktree prediction needs them all), the facts, and the origin /
    // spawned_by links of the in-scope finished rows.
    struct StaleScan
    {
        std::vector<Storage::AgentSessionRow> all_rows;
        std::vector<std::size_t> in_scope; // indexes into all_rows: in the caller's workspaces (and `only_ids`, when given)
        std::vector<std::string> missing_ids; // `only_ids` with no row at all
        bool ids_mode = false;                // scanned for explicit `only_ids` (purge) rather than a listing
        DbFacts facts;
        std::unordered_map<std::string, SessionLinks> links;
    };
    [[nodiscard]] std::expected<StaleScan, Error> scan_for_stale(
        Storage::Database& db, const std::optional<std::vector<std::int64_t>>& workspace_ids,
        const std::optional<std::vector<std::string>>& only_ids);

    struct PlanItem
    {
        const Storage::AgentSessionRow* row = nullptr;
        Verdict verdict;
        std::optional<WorktreeFacts> worktree; // set for a managed worktree
        std::optional<std::uint64_t> checkout_bytes;
        std::optional<std::filesystem::path> build_dir; // existing build dir of the worktree
        std::optional<std::uint64_t> build_bytes;
    };

    struct StalePlan
    {
        int older_than_hours = 24;
        std::vector<PlanItem> stale;                               // oldest closedAt first
        std::vector<std::pair<std::string, std::string>> refused;  // (id, reason) -- only_ids mode
        std::unordered_map<std::string, std::vector<std::string>> excluded_ids; // exclusion key -> ids (finished, old enough, excluded)
        // Worktrees / build dirs a purge of `stale` would reclaim: a worktree
        // shared with a running row or a surviving lineage member is left
        // out (the delete path keeps it); a dirty worktree is still listed
        // (the delete path keeps it too -- the list errs to the safe side).
        std::vector<std::filesystem::path> worktrees;
        std::vector<std::filesystem::path> build_dirs;
        std::uint64_t build_bytes = 0;
        std::uint64_t checkout_bytes = 0;
        bool sizes_complete = true;
        std::string fingerprint;
    };

    struct PlanOptions
    {
        int older_than_hours = 24;
        std::int64_t now = 0;
        bool measure_sizes = true;
        std::chrono::milliseconds size_budget{4000};
    };

    // Git + filesystem: call OUTSIDE dispatch_mutex_ and off the writer thread.
    [[nodiscard]] StalePlan plan_stale(const StaleScan& scan, const LiveSessions& live, const PlanOptions& options);

    // sha256 over olderThanHours + the sorted stale ids with each row's
    // status/closedAt/workingDir/worktree exists+held.
    [[nodiscard]] std::string stale_fingerprint(const std::vector<PlanItem>& items, int older_than_hours);

    [[nodiscard]] nlohmann::json plan_item_json(const PlanItem& item, const StaleScan& scan);
    // GET /api/agent-sessions/stale's body.
    [[nodiscard]] nlohmann::json stale_listing_json(const StalePlan& plan, const StaleScan& scan, std::int64_t now);

    // True iff `path` is (or is under) <build_root>/evidence -- never touched.
    [[nodiscard]] bool is_evidence_path(const std::filesystem::path& path);
} // namespace kaarne::Mcp::Stale
