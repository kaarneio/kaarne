// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The job renames Kaarne's own folders; for the user's own folders it walks
// the user through the rename.
//
// The job kind "move_root" for the JobRunner (Storage/JobStore.hpp): a
// folder moved on disk, old prefix -> new prefix. Not a runner of its own --
// the dry run, the confirm with the expected count, the hold on the repos,
// the database copy before the first writing phase and resume after a
// restart are all JobRunner's.
//
// params_json:
//   {"from": "<old prefix>", "to": "<new prefix>",
//    "kaarneRoots": [{"name": "worktrees_root", "path": "C:/Projects/worktrees"}, ...],
//                    (the one roots key, written and read; params
//                    without it as an array, [] for none, are refused naming it)
//    "folders":    [{"from": "...", "to": "..."}, ...],
//    "rewriteLinks": true,         (optional: the link pass below)
//    "rewriteDeliverables": true}  (optional: the deliverable pass below)
// `from`/`to` is the main pair; `folders` are more pairs that move with it
// (the CLI adds Kaarne's per-checkout folders <worktrees_root>/<name> and
// <build_root>/<name> when the folder is the root of a registered checkout
// and its name changes -- never for a folder inside a checkout,
// each derived pair carries "reason", the params one line
// "derivedFolders"). A pair is KAARNE-OWNED
// when its `from` is one of the roots (`kaarneRoots`) or lies under one: the job renames
// it. Any other pair is USER-OWNED: the job never touches it; the dry run
// prints the step, and the job waits at awaiting_confirmation until the user
// has renamed it (confirm is refused until then).
//
// A stored path is rewritten (repo.local_root, agent_session.working_dir,
// build_job.working_dir / log_path / image_path, gate_attestation.log_path,
// session_report.gate_log / evidence_paths) by the LONGEST pair whose `from`
// prefixes it, and only when the rewritten path exists on disk. The
// rename_map gets one local_root_prefix row per pair. A last phase checks that
// every re-rooted repo reads 0 missing files.
//
// The reverse is the same job with `from` and `to` swapped (and every
// `folders` pair swapped); the user's own renames are theirs to reverse.
//
// THE LINK PASS (`kaarne move-root <old> <new> --rewrite-links`):
// with "rewriteLinks" true the job does one thing, for folders that HAVE moved
// (just now, or by an earlier job): the text of every memory_link / work_link
// target_id of kind file or path under a pair's `from` gets the pair's `to`.
// No folder is renamed, no repo re-rooted, no other stored path rewritten, no
// rename_map row written: running the whole move again for a folder that moved
// earlier would add a second rename_map row and could change other rows. A text
// is rewritten whether or not its file is there (the folder moved, so the old
// text is dead either way; newPathMissing counts them). A row whose rewritten
// twin exists is dropped. Counts per table and per prefix in the dry run; one
// audit entry per changed row in the report ("links"); confirm is refused
// until every pair's folder is at its new place and gone from the old one.
// Pairs whose new and old folders overlap are refused. Undo: the job's
// database copy (the swapped job is no reverse of the link pass).
//
// DELIVERABLE PATHS: the stored path of every
// LISTED task_deliverable row under a pair's `from` gets the pair's `to` -- the
// link pass's prefix rule (the longest pair, the rest kept byte for byte, whether
// or not the file is there). The whole move does it in its own phase (counted in
// its dry run); "rewriteDeliverables" true (`--rewrite-deliverables`) does it
// alone, for folders that HAVE moved, like the link pass (the same gate; with
// "rewriteLinks" too, both passes run). Only the path column is written: the
// measures describe the file, not its path (a rename keeps them), repo_id /
// repo_path stay (a repo row is read at its repo's live root), removed rows stay
// where they were declared. A row whose new path a row of the same task holds
// already (listed or removed, or a row this job moves there first) is a
// CONFLICT: both rows are left exactly as they are, the report lists it with its
// twin, and the expected count is the rewrite count; verify accepts exactly the
// reported conflicts left under a `from`. Every listed row under a `from` is
// rewritten or reported as a conflict. One audit entry per rewritten row in the
// report ("deliverables"); a second run rewrites nothing and reports the same
// conflicts. Reverse: the swapped pass, once the folders are back -- not a true
// one (it also takes the rows declared under the new prefix since); the true
// undo is the job's database copy.
//
// Not done by any job, printed in the report: `git worktree repair`, the
// config.json keys build_root / cache_root / worktrees_root and the env names
// KAARNE_BUILD_ROOT / KAARNE_CACHE_ROOT / KAARNE_WORKTREES_ROOT, `kaarne
// setup` (hooks, .mcp.json). Workspace links are not changed by move_root.

#include "kaarne/Error.hpp"
#include "kaarne/Storage/Database.hpp"
#include "kaarne/Storage/JobStore.hpp"

#include <cstdint>
#include <expected>
#include <string>
#include <string_view>
#include <vector>

namespace kaarne::Storage
{
    inline constexpr std::string_view kMoveRootKind = "move_root";
    // Rows read and rewritten per batch of a rewrite phase.
    inline constexpr int kMoveRootBatchRows = 200;
    // Link rows the dry run of the link pass lists (all are counted; the job report's audit lists every changed row).
    inline constexpr int kMoveRootListedLinks = 200;

    struct MoveRootRoot
    {
        std::string name;
        std::string path;
    };

    struct MoveRootPair
    {
        std::string from;
        std::string to;
        // Why the CLI derived this pair (params "reason"; the dry run's folder "why"). Empty for
        // the main pair and for a pair given by hand.
        std::string reason;
    };

    struct MoveRootParams
    {
        std::string from;
        std::string to;
        std::vector<MoveRootRoot> kaarne_roots;
        std::vector<MoveRootPair> folders;
        // The CLI's one line on Kaarne's per-checkout folders -- "derived N: ..." or "none: <why>"
        // (params "derivedFolders"; the dry run prints it as is). Empty when no caller derived any.
        std::string derived_folders;
        // The link pass alone ("rewriteLinks"; see the file comment).
        bool rewrite_links = false;
        // The deliverable pass alone ("rewriteDeliverables"; see the file comment).
        bool rewrite_deliverables = false;

        // A pass for folders that have moved already (links and/or deliverables): no folder renamed, no repo re-rooted.
        [[nodiscard]] bool pass_only() const { return rewrite_links || rewrite_deliverables; }
    };

    [[nodiscard]] std::string move_root_params_json(const MoveRootParams& params);
    // Refuses: unparsable JSON, an empty or relative from/to, from == to, a pair
    // whose one side lies under the other, two pairs with the same from, a
    // rewriteLinks / rewriteDeliverables that is not a boolean, and (either
    // pass) a pair's `to` that overlaps another pair's `from`.
    [[nodiscard]] std::expected<MoveRootParams, Error> parse_move_root_params(std::string_view params_json);
    // The swapped job: every pair reversed, the same Kaarne roots plus their
    // renamed spelling (a renamed root is still Kaarne's).
    [[nodiscard]] MoveRootParams reversed_move_root_params(const MoveRootParams& params);

    // The dry run alone, read-only (the job's own dry run is this plus the
    // confirm gate). `report_json` is the report the job stores.
    [[nodiscard]] std::expected<JobDryRun, Error> move_root_dry_run(Database& db, const MoveRootParams& params);

    // The job kind to register on a JobRunner.
    [[nodiscard]] JobKind move_root_job_kind();
} // namespace kaarne::Storage
