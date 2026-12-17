// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The ONE decision "may this folder go, and if not, why not" for every entry of the folder census
// (FolderCensus.hpp). Pure: decide_reclaim() reads only its input struct -- no clock, no disk, no
// database, no process table. Everything it needs (the manifest, the owner session state joined by
// working_dir or session id, the newest write, the protected-slug flag, a live process or lock, the
// per-kind switch) is gathered by the caller and handed in, so the whole rule set is table-testable
// and the removal path can re-run the SAME function on freshly re-read inputs right before a delete.
//
// RULES this encodes:
//   - a folder without a manifest is `unmanifested`: listed with its reason, reclaimed LAST.
//   - retention per kind (ReclaimRetention below holds the numbers).
//   - every kind has its own switch, all OFF by default: with a switch off the decision is
//     KEEP (reason switch-off / unmanifested-listed) and `would_reclaim` says what it would do.
//   - evidence is never reclaimed.
//   - a resumable session keeps its worktree; no reaper deletes a branch (this
//     module never names one); a worktree is joined to its session by working_dir, never by
//     the folder's name.
//
// WHAT IT RECLAIMS. Only folders under the BUILD root of the classes extra-build, test-scratch,
// job-logs, job-temp, scratch and legacy (ReclaimClass). Worktree checkouts, session build dirs,
// database backups, cargo targets, the desktop output, dot-dirs, loose files and links are another
// mechanism's (or nobody's) to remove: they are listed with reason not-this-reaper and never
// reclaimed here.
//
// ORDER of the checks (the first that applies decides): outside the roots, not-this-reaper kinds,
// evidence, the primary checkout's build dir, protected slugs, then the class's own rule (owner
// state, newest write, keepUntil, live process or lock), and only then the switches. A check that
// cannot be answered (unreadable subtree, unknown write time, unparseable time, unknown session
// status) is `doubt` = keep.

#include "kaarne/Orchestrator/DirManifest.hpp"
#include "kaarne/Orchestrator/Worktree.hpp"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace kaarne::Orchestrator
{
    enum class ReclaimAction
    {
        Keep,
        Reclaim,
    };

    [[nodiscard]] std::string_view reclaim_action_name(ReclaimAction action) noexcept; // "keep" | "reclaim"

    enum class ReclaimReason
    {
        // ---- keep ----
        OutsideRoots,        // "outside-roots": the path is not strictly under a census root
        NotThisReaper,       // "not-this-reaper": a checkout, session build dir, db backup, shared output, file or link
        Evidence,            // "evidence": never reclaimed
        KaarneMain,           // "kaarne-main": the primary checkout's build dir (<slot>-main)
        ProtectedSlug,       // "protected-slug": is_hardcoded_protected_build_dir_slug, or a -suffix sibling of one
        LiveSession,         // "live-session": the owner session is running / sleeping / its process is alive
        ResumableWorktree,   // "resumable-worktree": a resumable session's checkout
        NoOwnerRow,          // "no-owner-row": no session row owns it -- listed only
        Doubt,               // "doubt": an input could not be read or parsed
        LiveProcessOrLock,   // "live-process-or-lock": a held build lock, a running build job, the gate owner or a process names it
        KeepUntilNotReached, // "keep-until-not-reached": the manifest's keepUntil is in the future
        Young,               // "young": inside its retention (written or closed too recently)
        WorktreeExists,      // "worktree-exists": job logs of a worktree that still exists (the 20-log prune covers them)
        UnmanifestedListed,  // "unmanifested-listed": would be reclaimed, but reclaim_unmanifested_enabled is off
        SwitchOff,           // "switch-off": would be reclaimed, but this kind's switch is off
        // ---- reclaim ----
        OwnerTerminalPastRetention, // "owner-terminal-past-retention": owner session terminal longer than the retention
        TestScratchPastCap,         // "test-scratch-past-cap": test scratch untouched for the hard cap
        JobTempOrphan,              // "job-temp-orphan": no running job, idle past the retention
        JobLogsWorktreeGone,        // "job-logs-worktree-gone": the worktree is gone, idle past the retention
        KeepUntilPassed,            // "keep-until-passed": an adopted (legacy) folder past its keepUntil
    };

    [[nodiscard]] std::string_view reclaim_reason_name(ReclaimReason reason) noexcept;
    [[nodiscard]] std::span<const ReclaimReason> all_reclaim_reasons() noexcept;
    [[nodiscard]] bool reclaim_reason_is_reclaim(ReclaimReason reason) noexcept;

    // The retention class a folder is judged by -- one switch each (plus `unmanifested`).
    enum class ReclaimClass
    {
        None,        // "none": not a class this reaper reclaims
        ExtraBuild,  // "extra-build"
        TestScratch, // "test-scratch"
        JobLogs,     // "job-logs"
        JobTemp,     // "job-temp"
        Scratch,     // "scratch"
        Legacy,      // "legacy"
    };

    [[nodiscard]] std::string_view reclaim_class_name(ReclaimClass reclaim_class) noexcept;
    [[nodiscard]] std::span<const ReclaimClass> all_reclaim_classes() noexcept; // the six real classes (not None)

    // per-kind switches, every one OFF by default (code and config). A user turns
    // kinds on one at a time in config.json (RootsConfig.hpp resolve_reclaim_switches).
    struct ReclaimSwitches
    {
        bool job_temp = false;
        bool job_logs = false;
        bool test_scratch = false;
        bool scratch = false;
        bool extra_build = false;
        bool legacy = false;
        bool unmanifested = false; // a second gate for folders without a manifest (reclaimed last)

        [[nodiscard]] bool on(ReclaimClass reclaim_class) const noexcept;
    };

    // The retention numbers. Every value is a duration, so a test can shrink them.
    struct ReclaimRetention
    {
        std::chrono::hours extra_build{24};             // owner session terminal + 24 h (and idle 24 h)
        std::chrono::hours test_scratch{24};            // owner session terminal + 24 h (and idle 24 h)
        std::chrono::hours test_scratch_cap{24 * 7};    // hard cap: untouched for 7 d, whatever the owner state
        std::chrono::hours job_logs_idle{24 * 14};      // worktree gone AND idle 14 d
        std::chrono::hours job_temp_idle{24};           // no running job AND idle 24 h
        std::chrono::hours scratch{24 * 7};             // owner session terminal + 7 d (and idle 7 d)
        std::chrono::hours legacy_idle{24};             // adopted folder: keepUntil passed AND idle 24 h
        std::chrono::hours unmanifested_min_idle{48};   // an unmanifested folder also needs this much idle
    };

    // What the session rows say about a folder's owner.
    enum class ReclaimOwnerState
    {
        NotLooked, // the class needs no owner (job-temp, job-logs) or none was asked for
        NoRow,     // no session row matches (or nothing names an owner)
        Live,      // a matching row is running / sleeping, or an exited/killed row's process is still alive
        Terminal,  // every matching row is exited/killed, the newest close time is `terminal_at`
        Doubt,     // a matching row has an unknown status or an unparseable close time
    };

    [[nodiscard]] std::string_view reclaim_owner_state_name(ReclaimOwnerState state) noexcept;

    struct ReclaimOwner
    {
        ReclaimOwnerState state = ReclaimOwnerState::NotLooked;
        std::string session_id; // the deciding row (the live one, else the newest terminal one)
        std::optional<std::chrono::system_clock::time_point> terminal_at;
        bool resumable = false; // any matching row is resumable (status running|exited|sleeping + external session id)
        std::string detail;     // one human sentence
    };

    // Who to look for. Either half may be empty; both empty = nothing names an owner (NoRow).
    struct ReclaimOwnerQuery
    {
        std::string session_id;             // the manifest's ownerSessionId (an exact id, never a folder name)
        std::filesystem::path working_dir;  // the manifest's ownerWorkingDir, or the worktree a sibling build belongs to
    };

    // Pure over its inputs: the rows whose session_id equals query.session_id OR whose working_dir is the
    // same path as query.working_dir (case-folded on Windows, '/'-separated -- folder_census_path_key).
    // `pid_alive` answers for an exited/killed row's os_pid (empty = every pid counts as gone).
    [[nodiscard]] ReclaimOwner resolve_reclaim_owner(const ReclaimOwnerQuery& query, const std::vector<SessionAgeRecord>& records,
        const std::function<bool(std::int64_t)>& pid_alive);

    enum class ReclaimTristate
    {
        Unknown,
        No,
        Yes,
    };

    // One census entry plus everything the caller gathered about it.
    struct ReclaimInput
    {
        // ---- the census entry (FolderCensusEntry) ----
        std::string root;  // "build" | "worktrees" | "backups"
        std::string area;  // "" = a top-level child; "t", "tmp", "jobs/Kaarne", "Kaarne", "extra-build" ...
        std::string name;  // the leaf
        std::filesystem::path path;
        bool directory = true;
        bool link = false;
        std::uint64_t bytes = 0;
        std::int64_t newest_mtime = 0; // Unix seconds, 0 = unknown
        std::uint64_t walk_errors = 0;
        std::string census_kind;       // a DirKind name, or worktree | db-backup | file | link | unmanifested
        std::optional<DirManifest> manifest; // set exactly when the folder is manifested
        std::string unmanifested_reason;     // the manifest reader's reason name (+ detail), "" when manifested
        std::string worktree_pairing;        // build-root repo-slot entries: paired | sibling | orphan; "" otherwise
        std::string sibling_of;              // the worktree leaf a sibling build belongs to

        // ---- gathered by the caller ----
        bool under_roots = true;            // the path is strictly under one of the census roots
        bool protected_slug = false;        // is_hardcoded_protected_build_dir_slug on the name, sibling_of or owner leaf
        std::string protected_detail;       // which slug
        ReclaimOwner owner;                 // resolve_reclaim_owner (NotLooked when not asked)
        ReclaimTristate worktree_exists = ReclaimTristate::Unknown; // job-logs: the worktree its logs belong to
        std::optional<std::string> live_reference; // a held lock / running job / gate owner / process naming it

        ReclaimSwitches switches;
        ReclaimRetention retention;
        std::chrono::system_clock::time_point now{};
    };

    struct ReclaimDecision
    {
        ReclaimAction action = ReclaimAction::Keep;
        ReclaimReason reason = ReclaimReason::Doubt;
        std::string text;                       // the printed reason
        ReclaimClass reclaim_class = ReclaimClass::None;
        bool unmanifested = false;
        // Removal order (ascending): 0 = manifested, 1 = unmanifested (reclaimed last).
        int order_group = 0;
        // The rules say reclaim; only a switch keeps it (switch-off / unmanifested-listed), or action is
        // Reclaim. "What would go if every switch were on" = every entry with would_reclaim.
        bool would_reclaim = false;
    };

    // The rule set. Pure and total: never throws, never reads anything but `input`.
    [[nodiscard]] ReclaimDecision decide_reclaim(const ReclaimInput& input);

    // The class an entry is judged by (manifest kind, else its place under the build root). Pure.
    [[nodiscard]] ReclaimClass reclaim_class_of(const ReclaimInput& input);
} // namespace kaarne::Orchestrator
