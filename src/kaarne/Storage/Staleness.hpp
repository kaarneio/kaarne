// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include "kaarne/Error.hpp"
#include "kaarne/Storage/Database.hpp"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace kaarne::Storage
{
    // The detection primitive: what has changed on
    // disk since it was last indexed, answered from the v14 stat columns
    // (a directory-walk-cost check, never a content read). Consumed by
    // digest's staleness line and the per-prompt notice now, by
    // `index(action="stale")` and the auto-repair later — one primitive,
    // every disclosure surface reads it.
    struct RepoStaleness
    {
        std::int64_t repo_id{};

        // repo.root_path — the canonical "workspace_slug/repo_key" for
        // every production repo (tests sometimes use filesystem paths as
        // repo identity; this field just echoes whatever the row says).
        std::string repo;

        // The repo's LIVE name (workspace.slug + "/" + repo_key;
        // `repo` itself when the repo has no workspace). `repo` is the id seed (root_path, frozen
        // when the repo was created) and stays what every Storage reader that matches
        // `r.root_path = ?` must be handed (dirty_paths, auto-repair, ...); anything shown to a
        // person prints this field. Filled by stale_paths.
        std::string live_name;

        // Tracked paths whose on-disk stat no longer matches the stored
        // snapshot — the file changed since its last index.
        std::vector<std::string> changed;

        // Tracked paths that no longer exist on disk. NOTE: a repo whose
        // files were ingested from another machine (the HTTP ingest
        // channel) reads as all-missing here — file.path is that
        // machine's path. Callers surfacing this to a human should treat
        // an every-file-missing repo as "not locally present," not as a
        // mass deletion (see summarize's handling in ToolsMemory.cpp).
        std::vector<std::string> missing;

        // Rows with NULL stat columns whose file DOES exist on disk:
        // pre-v14 rows, or content that arrived without a filesystem
        // (MCP `index` with caller-provided text, remote ingest). The
        // cheap check honestly can't classify these — only a re-index
        // (which re-hashes anyway) settles them and records a stat.
        std::size_t unknown = 0;

        std::size_t tracked = 0;

        // The rows stored relative to
        // local_root (the rest are legacy absolute rows), and how many of
        // those read missing. Relative rows of a repo with no local_root are
        // `unknown`, never missing, so they count in tracked_relative only.
        std::size_t tracked_relative = 0;
        std::size_t missing_relative = 0;

        // repo.local_root as stored ("" = none recorded), and whether that
        // folder is absent from disk. Checked AFTER the repo's rows were
        // statted, so a root that went away mid-scan is seen. Always false
        // with no local_root.
        std::string local_root;
        bool root_missing = false;
    };

    // "The repo's tree is not here" -- its missing rows say where the tree
    // is not, never that its files were deleted: the root folder is gone
    // (renamed, unmounted), or every row reads missing (a repo ingested from
    // another machine), or every RELATIVE row does (the tree moved away but a
    // folder of the old name stayed). Absolute rows do not live under the
    // root, so one that still exists proves nothing about it. Nobody may
    // forget rows on, or announce a deletion from, such a report.
    [[nodiscard]] bool tree_not_here(const RepoStaleness& report);

    // How many rows of a repo ONE
    // auto-repair run may forget. At most kAutoRepairForgetMaxFiles and at most
    // kAutoRepairForgetMaxPercent of the rows; a repo too small for that share
    // may still lose kAutoRepairForgetSmallRepo rows, never more than half.
    // The limits are configured here and nowhere else: an explicit
    // index(action="directory") run goes past them, so no knob is needed.
    inline constexpr std::size_t kAutoRepairForgetMaxFiles = 20;
    inline constexpr std::size_t kAutoRepairForgetMaxPercent = 25;
    inline constexpr std::size_t kAutoRepairForgetSmallRepo = 3;

    struct MassMissing
    {
        std::size_t missing{};
        std::size_t tracked{};
        std::size_t limit{};
    };

    // Set when more rows read missing than one auto-repair run may forget --
    // among all rows, or among the relative rows alone (absolute rows do not
    // live under the root, so they must not dilute the share). A folder that
    // moved away while some indexed files stayed, or one that moved inside a
    // root that stayed, looks like this and is not seen by tree_not_here.
    [[nodiscard]] std::optional<MassMissing> mass_missing(const RepoStaleness& report);

    // What the disk says about one tracked path NOW. Gone = a definite "no such
    // file" (or a folder took its place) while the root that holds it exists
    // (local_root; the drive's root for an absolute row). Anything else that is
    // not a file -- access denied, an unmounted root, a relative row with no
    // local_root -- is Unknown, and nobody forgets a row on Unknown.
    enum class DiskState
    {
        Present,
        Gone,
        Unknown,
    };
    [[nodiscard]] DiskState disk_state(std::string_view stored_path, std::string_view local_root);

    // Scope mirrors the read-tools' convention: `repo_root_path` names one
    // repo exactly BY ITS ID SEED (repo.root_path -- a caller holding a name must resolve it first,
    // Storage::find_repo_by_seed_or_name, as the stale action does); else `workspace_slug` covers that workspace's repos;
    // both empty = every repo in the database. An unknown repo/workspace
    // returns an empty list (absence is a normal answer, matching
    // list_indexed_paths). Rows are per-repo, only for repos with at
    // least one tracked file.
    [[nodiscard]] std::expected<std::vector<RepoStaleness>, Error> stale_paths(
        Database& db, std::string_view repo_root_path, std::string_view workspace_slug);

    // The silent-staleness answer — the per-hit
    // annotation primitive: has this one tracked path changed on disk
    // since it was indexed? Three-valued on purpose (the house
    // null-over-fabricated ethos): true = definitely stale (stat
    // mismatch, or the file is gone — either way the indexed rows no
    // longer describe the disk), false = stat matches, nullopt = honest
    // unknown (path untracked, or its row has no stat recorded). Cost:
    // one indexed lookup + one stat — cheap enough for every hit a
    // search/graph call returns. `repo_root`, when non-empty,
    // disambiguates a path tracked by more than one repo.
    [[nodiscard]] std::expected<std::optional<bool>, Error> path_is_stale(
        Database& db, std::string_view path, std::string_view repo_root = {});

    // Is this tracked path a declarations-only
    // (partial) file, i.e. file_state.analysis_mode = 'declarations'?
    // Same file/repo/file_state join as path_is_stale; untracked or
    // mode-less paths are simply not partial (false). Partial files
    // store no bodies and no call/inherit/import edges, so search/graph
    // mark their hits [PARTIAL].
    [[nodiscard]] std::expected<bool, Error> path_is_partial(
        Database& db, std::string_view path, std::string_view repo_root = {});

    // The mark-dirty set (see dirty_path's schema
    // comment). The hook-facing write is index(action="dirty"); these are
    // its storage legs plus the reads the notice and the drain consume.

    // Which repo tracks `path`? nullopt = untracked (a dirty mark would
    // be meaningless — nothing indexed exists to go stale). A path
    // tracked by several repos answers with the first, deterministically
    // (lowest repo_id). The caller's `path` is usually ABSOLUTE
    // (the post-edit hook hands over disk paths) while stored paths are
    // repo-relative — an exact match is tried first (legacy rows,
    // callers already speaking relative), then every repo with a
    // local_root that prefixes `path` is checked for the relativized
    // spelling. `tracked_path` is the path AS STORED — the spelling
    // every follow-up (mark_dirty_path, the drain) must use.
    struct TrackedPathRepo
    {
        std::int64_t repo_id{};
        std::string root_path;
        std::string tracked_path;
    };
    [[nodiscard]] std::expected<std::optional<TrackedPathRepo>, Error> find_repo_for_tracked_path(Database& db, std::string_view path);

    // Upsert one dirty row (re-marking refreshes marked_at).
    [[nodiscard]] std::expected<void, Error> mark_dirty_path(Database& db, std::int64_t repo_id, std::string_view path);

    // All dirty paths for one repo (by canonical root_path), oldest mark
    // first — the drain order the scoped job will want.
    [[nodiscard]] std::expected<std::vector<std::string>, Error> dirty_paths(Database& db, std::string_view repo_root_path);

    // Dirty total for a scope (same repo/workspace/all convention as
    // stale_paths) — joins the staleness notice while auto-repair is
    // off (drain trigger iii).
    [[nodiscard]] std::expected<std::int64_t, Error> count_dirty_paths(
        Database& db, std::string_view repo_root_path, std::string_view workspace_slug);

    // Drain trigger (i): a full directory index of this repo re-hashed
    // everything, so every mark it held is settled — clear them.
    [[nodiscard]] std::expected<void, Error> clear_dirty_paths(Database& db, std::string_view repo_root_path);

    // Drain trigger (ii)'s narrow variant: an auto-repair job re-indexed
    // exactly `paths`, so exactly those marks are settled — marks that
    // arrived while the job ran must survive it (which the full clear
    // above would wrongly eat).
    [[nodiscard]] std::expected<void, Error> clear_dirty_paths_list(
        Database& db, std::string_view repo_root_path, const std::vector<std::string>& paths);

    // The per-repo auto-repair toggle (see
    // repo.auto_repair's schema comment). `enabled` reads false for an
    // unknown repo; `set` answers false when the repo doesn't exist
    // (nothing to flip — creating rows is indexing's job).
    [[nodiscard]] std::expected<bool, Error> auto_repair_enabled(Database& db, std::string_view repo_root_path);
    [[nodiscard]] std::expected<bool, Error> set_auto_repair(Database& db, std::string_view repo_root_path, bool enabled);

    // The count-guard behind the per-prompt staleness notice
    // (it fires only when the stale count grows): the last changed+missing total this session was told
    // about. nullopt = never told. Same served-table pattern as
    // digest_served/nudge_served.
    [[nodiscard]] std::expected<std::optional<std::int64_t>, Error> last_stale_count_served(
        Database& db, std::string_view session_id);
    [[nodiscard]] std::expected<void, Error> record_stale_count_served(
        Database& db, std::string_view session_id, std::int64_t count);

    // Moved from Mcp/Tools/ToolsIndex.cpp
    // (find_default_full_was_partial): how many of `repo_id`'s files with a
    // path in [lower, upper) are stored declarations-only, counting stops at
    // `cap`. 0 when the count row is absent. Prepare/bind/step errors come
    // back unchanged.
    [[nodiscard]] std::expected<std::int64_t, Error> count_declarations_only_files_in_range(
        Database& db, std::int64_t repo_id, std::string_view lower, std::string_view upper, std::int64_t cap);

    // Moved from Mcp/Tools/ToolsMemory.cpp: is any
    // currently-tracked file's path located under `raw_path` (a soft LIKE
    // prefix heuristic, retried repo-relative against each repo's
    // local_root)? See the definition for the full contract.
    [[nodiscard]] std::expected<bool, Error> path_has_indexed_content(Database& db, std::string_view raw_path);

    // Every repo that has a recorded, non-empty
    // local_root (any workspace), in repo_id order. `root_path` is the canonical
    // "workspace_slug/repo_key"; `local_root` is as stored. The directory-index
    // planner uses it to leave out the roots of other registered repos that sit
    // under the folder being walked.
    struct RegisteredLocalRoot
    {
        std::int64_t repo_id{};
        std::string root_path;
        std::string local_root;
    };
    [[nodiscard]] std::expected<std::vector<RegisteredLocalRoot>, Error> list_registered_local_roots(Database& db);
} // namespace kaarne::Storage
