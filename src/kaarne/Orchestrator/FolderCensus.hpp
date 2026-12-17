// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The FOLDER census: every top-level child of every root Kaarne fills, with
// what it is, who it is for, until when, and how big it is.
//
//   roots    the build root, the worktrees root and the database backups dir
//   entries  one per folder or loose file at the census granularity below
//   totals   per root, per kind and per area -- the entries add up to the
//            root's own total, so the unexplained remainder is zero by
//            construction (nothing is counted twice, nothing is skipped
//            except what a reparse point points at)
//
// GRANULARITY. Under the build root, the containers expand one level and
// their children are the entries: t/, tmp/, scratch/, extra-build/, evidence/, every
// repo slot (a top-level dir that has a namesake under the worktrees root,
// or that holds `<name>-main`) and jobs/<repo>/ (jobs/ expands two levels:
// a job-logs folder is jobs/<repo>/<worktree leaf>). Every other top-level
// child (cargo-target-*, desktop/, census.json, a dot-dir, a loose file) is
// one entry. A container that carries its own manifest is a leaf. Under the
// worktrees root every top-level dir is a repo slot whose children (the
// checkouts) are the entries. Under the backups dir every child is an entry.
// Loose files inside a container are entries of their own (kind "file").
//
// KIND. A folder's kind comes from its manifest, read ONLY through
// read_dir_manifest(). A folder without a valid manifest is `unmanifested`
// with the reader's reason (listed, sorted last, the
// reason shown). Three kinds are not manifests but are what the folder says
// about itself: `worktree` (a checkout under the worktrees root: it has a
// `.git` FILE), `db-backup` (a child of the backups dir), and `file` /
// `link` for a loose file / a reparse point (never followed).
//
// SIZE. Logical file sizes (what `dir` and Explorer's "Size" show), every
// file counted, no denylist; a reparse point is listed with 0 bytes and is
// never entered (the `<worktree>/build` junction, a junction an agent left in
// t/). newestMtime = the newest file's last-write time inside the entry (the
// entry's own mtime when it holds no file), Unix seconds.
//
// PAIRING. A build-root entry inside a repo slot is `paired` when a
// worktree of the same name exists under the worktrees root (or it is the
// primary checkout's `<slot>-main`), `sibling` when its name is an existing
// worktree's leaf plus `-<suffix>` (-release, -zi, -pg ...), else `orphan`.
// The unowned listing of `orchestrator worktrees` reads this instead of a
// git spawn per worktree.
//
// This module is READ-ONLY: it walks, stats and reads `.kaarne-dir.json`
// and nothing else. It deletes nothing and writes nothing except through
// write_build_census_json (Worktree.cpp), which persists it.

#include "kaarne/Orchestrator/DirManifest.hpp"
#include "kaarne/Orchestrator/Worktree.hpp"

#include <chrono>
#include <functional>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json_fwd.hpp>

namespace kaarne::Orchestrator
{
    inline constexpr int kFolderCensusSchema = 1;

    // The refresher computes the folder census at most this often (the walk
    // covers every root, so it is slower than the 5-minute build census).
    inline constexpr std::chrono::seconds kFolderCensusMinInterval{1800};

    struct FolderCensusRoots
    {
        std::filesystem::path build_root;     // empty = not censused
        std::filesystem::path worktrees_root; // empty = not censused
        std::filesystem::path backups_dir;    // empty = not censused
    };

    // build_root(), central_worktrees_root() and the backups dir the daemon
    // writes to for `database_path` (resolve_backup_settings). An empty
    // `database_path` resolves the dir from the environment's database.
    [[nodiscard]] FolderCensusRoots resolve_folder_census_roots(const std::string& database_path);

    struct FolderCensusEntry
    {
        std::string root;            // "build" | "worktrees" | "backups"
        std::string area;            // the container path under the root, "/"-separated ("" = a top-level child)
        std::string name;            // the leaf
        std::filesystem::path path;
        bool directory = false;
        bool link = false;           // a reparse point: listed, never entered, 0 bytes
        std::uint64_t bytes = 0;
        std::uint64_t files = 0;
        std::int64_t newest_mtime = 0; // Unix seconds, 0 = unknown
        std::uint64_t walk_errors = 0; // entries that could not be read (permission, vanished mid-walk)
        std::string kind;            // a DirKind name, or worktree | db-backup | file | link | unmanifested
        // The manifest reader's answer, verbatim (directories only; files and
        // links carry Unmanifested/Missing and kind file|link|db-backup).
        DirManifestStatus manifest_status = DirManifestStatus::Unmanifested;
        UnmanifestedReason unmanifested_reason = UnmanifestedReason::Missing;
        std::string reason_detail;
        std::optional<DirManifest> manifest;
        std::string worktree;        // build-root repo-slot entries: paired | sibling | orphan; "" otherwise
        std::string sibling_of;      // the worktree leaf a `sibling` belongs to
    };

    struct FolderCensusBucket
    {
        std::uint64_t entries = 0;
        std::uint64_t bytes = 0;
        std::uint64_t files = 0;
    };

    struct FolderCensusRootTotal
    {
        std::string root;
        std::filesystem::path path;
        bool present = false;          // the root exists on disk
        FolderCensusBucket total;      // == the sum of this root's entries
        std::uint64_t walk_errors = 0;
    };

    struct FolderCensus
    {
        int schema = kFolderCensusSchema;
        std::optional<std::chrono::system_clock::time_point> at;
        std::chrono::milliseconds duration{0};
        std::vector<FolderCensusRootTotal> roots;
        std::vector<FolderCensusEntry> entries;
        FolderCensusBucket total;
        std::map<std::string, FolderCensusBucket> by_kind;  // kind -> sum
        std::map<std::string, FolderCensusBucket> by_area;  // "<root>:<area>" ("<root>:" = top-level children) -> sum
        std::map<std::string, FolderCensusBucket> by_manifest; // "manifested" | "unmanifested" (directories only)
        bool stopped = false; // should_stop() ended the walk early: partial, never to be persisted
    };

    // Walks the three roots. Never throws; an unreadable child is counted in
    // walk_errors. `now` stamps `at`. `should_stop` (optional) is polled once
    // per directory walked; when it answers true the walk ends at once and
    // the result carries stopped=true (the daemon's shutdown never waits for a
    // multi-minute walk).
    [[nodiscard]] FolderCensus run_folder_census(const FolderCensusRoots& roots,
        std::chrono::system_clock::time_point now = std::chrono::system_clock::now(), const std::function<bool()>& should_stop = {});

    // ONE entry, read fresh from disk exactly as the walk above reads
    // it (stat, size/newest-write walk that never enters a reparse point, the manifest) -- the
    // reclaim pass's re-check right before a delete. `root` / `area` are copied into the entry; the
    // pairing fields (worktree, sibling_of) are left empty for the caller. Never throws.
    [[nodiscard]] FolderCensusEntry census_folder_entry(std::string_view root, const std::string& area, const std::filesystem::path& path);

    // The census.json `folders` value, and back. from_json is tolerant: a
    // missing / wrong-schema / malformed value is nullopt.
    [[nodiscard]] nlohmann::json folder_census_to_json(const FolderCensus& census);
    [[nodiscard]] std::optional<FolderCensus> folder_census_from_json(const nlohmann::json& value);

    // build_root()/census.json's `folders`, parsed (nullopt when the file or
    // the key is missing or malformed). Read-only.
    [[nodiscard]] std::optional<FolderCensus> read_folder_census();

    // A case-folded, "/"-separated, no-trailing-slash key for a path -- the
    // join key between the census and anything else (worktree listings,
    // session working dirs).
    [[nodiscard]] std::string folder_census_path_key(const std::filesystem::path& path);

    // Index of a census by path key (entries only, no copies).
    [[nodiscard]] std::map<std::string, const FolderCensusEntry*> index_folder_census(const FolderCensus& census);

    // ---------------------------------------------------------------
    // One session-age pass per git toplevel (the 3.87 TB double count).
    // ---------------------------------------------------------------

    // The git toplevel `repo_root` sits in, found from files alone (no git):
    // the nearest ancestor-or-self holding a `.git` directory; for a `.git`
    // FILE (a linked worktree) the main checkout it points at. nullopt when
    // neither is found.
    [[nodiscard]] std::optional<std::filesystem::path> git_toplevel_from_files(const std::filesystem::path& repo_root);

    struct DistinctRepoRoots
    {
        std::vector<std::filesystem::path> roots;   // one per toplevel, in input order; a root that IS its toplevel wins
        std::vector<std::filesystem::path> skipped; // the roots another root of the same toplevel already covers
    };

    // Collapses repo roots that live in the same git toplevel (C:/Projects/app,
    // C:/Projects/app/src/kaarne, C:/Projects/app/web ...) into one: `git worktree
    // list` from any of them lists the same worktrees and the session-age
    // pass names them all after the same slot. A root with no toplevel found
    // stays itself.
    [[nodiscard]] DistinctRepoRoots distinct_repo_roots_by_toplevel(const std::vector<std::filesystem::path>& repo_roots);

    // What ONE `orchestrator worktrees` call may spend on git:
    //   * at most kWorktreesCensusMaxGitSpawns git processes in all: one `git worktree list` per distinct toplevel
    //     plus one `git status` per aged owned tree, the status budget being the cap minus the lists. A toplevel whose
    //     list the cap cannot pay for is reported in WorktreesCensusPasses::roots_not_examined; a tree whose status it
    //     cannot pay for is a "skip" with not_examined set (counted in WorktreesCensusPasses::not_examined).
    //   * no git process STARTS after kWorktreesCensusGitTimeBound; one already started ends within run_git's own 30 s
    //     timeout, so the git part of a call is bounded by kWorktreesCensusGitTimeBound + 30 s; `sizes=true` walks stop
    //     starting at the same instant. Everything else is the file checks of the pass (exists / reparse / resolves).
    // So a call costs at most 64 git spawns and about 60 s, plus the file checks.
    inline constexpr std::uint64_t kWorktreesCensusMaxGitSpawns = 64;
    inline constexpr std::chrono::seconds kWorktreesCensusGitTimeBound{30};

    struct WorktreesCensusBounds
    {
        std::uint64_t max_git_spawns = kWorktreesCensusMaxGitSpawns;
        // Empty = a steady-clock deadline kWorktreesCensusGitTimeBound after the call starts. A test injects it.
        std::function<bool()> out_of_time;
    };

    struct WorktreesCensusPasses
    {
        std::vector<SessionAgeReapReport> reports;  // one per distinct toplevel
        std::vector<std::string> repo_errors;       // "<root>: <message>"
        std::vector<std::filesystem::path> skipped_roots; // covered by another root of the same toplevel
        std::uint64_t git_spawns = 0;                // run_git spawns on this thread during the passes
        // The bound and what it left out -- never silent.
        std::uint64_t git_spawn_cap = 0;
        std::uint64_t git_time_bound_seconds = 0;
        std::uint64_t git_budgeted = 0;              // spawns the passes paid for (lists + statuses)
        bool time_bound_passed = false;
        int not_examined = 0;                        // trees skipped for want of a `git status`
        int sizes_not_measured = 0;
        std::vector<std::filesystem::path> roots_not_examined; // toplevels whose `git worktree list` the bound refused
    };

    // The read-only session-age passes `orchestrator worktrees` shows: one
    // per distinct toplevel, ALWAYS dry_run=true and include_unowned=false
    // (whatever `options` says) -- an unowned tree is classified without
    // touching git; its listing comes from the census
    // (build_unowned_listing). Git spawns: one `git worktree list` per
    // toplevel plus the owned trees the session-age rules classify as
    // candidates (their `git status`).
    [[nodiscard]] WorktreesCensusPasses run_worktrees_census_passes(const std::vector<std::filesystem::path>& repo_roots,
        const std::vector<SessionAgeRecord>& records, SessionAgeReapOptions options, WorktreesCensusBounds bounds = {});

    // ---------------------------------------------------------------
    // The unowned listing, served from the census.
    // ---------------------------------------------------------------

    struct UnownedTreeInput
    {
        std::filesystem::path worktree_path;
        std::string branch;                 // "" = detached
    };

    struct UnownedListingRow
    {
        std::string what;                   // "tree" | "orphan-build-dir"
        std::filesystem::path path;
        std::filesystem::path build_dir;    // trees: the central build dir the census pairs with it
        std::string branch;
        std::optional<std::uint64_t> checkout_bytes; // trees only; nullopt = not in the census
        std::optional<std::uint64_t> build_bytes;
        std::optional<double> idle_days;    // from the census' newest mtime
        std::string state;                  // young | idle | unknown
        std::string kind;                   // the census kind of the build dir (orphans) / of the checkout (trees)
        std::string manifest;               // "manifested" | "unmanifested" (build dir)
        std::string reason;
    };

    struct UnownedListing
    {
        bool census_available = false;
        std::string census_at;              // ISO-8601 UTC, "" when unavailable
        std::vector<UnownedListingRow> rows; // trees first (input order), then orphan build dirs (census order)
        std::uint64_t trees = 0;
        std::uint64_t trees_idle = 0;
        std::uint64_t orphans = 0;
        std::uint64_t orphans_idle = 0;
        std::uint64_t tree_checkout_bytes = 0;
        std::uint64_t tree_build_bytes = 0;
        std::uint64_t orphan_bytes = 0;
    };

    // Pure over its inputs: the unowned trees (from the session-age pass'
    // own `git worktree list`, one per toplevel) joined with the census by
    // path, and every census `orphan` build dir exactly once (the census
    // lists each folder once, whatever number of repo roots share a slot).
    // No git, no walk.
    // The unowned, in-root, present trees of the passes (by path, once).
    [[nodiscard]] std::vector<UnownedTreeInput> unowned_trees_from_reports(const std::vector<SessionAgeReapReport>& reports);

    [[nodiscard]] UnownedListing build_unowned_listing(const std::optional<FolderCensus>& census,
        const std::vector<UnownedTreeInput>& unowned_trees, double idle_threshold_days, std::chrono::system_clock::time_point now);
} // namespace kaarne::Orchestrator
