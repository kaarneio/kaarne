// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace kaarne::Indexing
{
    // Infers `language` from a path's extension when a caller (the `index`
    // tool, or a per-file fallback inside a directory index job) doesn't
    // supply one explicitly. Empty return means unsupported —
    // Storage::index_file falls back to analysis_mode "text" for that, not
    // an error (an unrecognized file type is expected, routine input, not
    // a caller mistake).
    [[nodiscard]] std::string infer_language(std::string_view path);

    // Walks upward from `dir` toward the filesystem root, stopping at the
    // first `.git` found (a worktree's `.git` is a file, not a directory,
    // hence checking existence rather than is_directory). Existence alone
    // is enough to know this is (part of) a git working tree. Used only to
    // choose which warning to report when Discovery::discover_git_tracked_files
    // couldn't produce an authoritative answer — it distinguishes "not a
    // git repo at all" from "is a git repo, but git itself couldn't be
    // consulted" (not installed, or the call otherwise failed).
    [[nodiscard]] bool has_git_ancestor(std::filesystem::path dir);

    // Recursively walks `root`, returning every regular file whose
    // extension matches `extension` exactly (e.g. ".gd") — or, when
    // `extension` is nullopt, every regular file period, no filter at all
    // (the omitted-extension mode `index(action="directory")`
    // exposes, one caller-supplied string fewer to typo — see
    // ToolsIndex.cpp's directory handler and DirectoryIndexJob.cpp's
    // plan_directory_index for how the result gets grouped back apart by
    // each file's OWN extension before deletion detection ever runs, so
    // omitting `extension` here never collapses into one undifferentiated
    // "everything" set downstream). The exclusion rules below (noise
    // directories, dotfiles) apply identically either way — omitting
    // `extension` widens WHICH extensions match, not what counts as noise.
    // Two modes:
    //
    // `git_tracked_files` given (root is a git working tree and git itself
    // answered successfully — see Discovery::discover_git_tracked_files):
    // git's real answer is authoritative for which FILES are included;
    // well-known noise directories (Discovery::is_walk_noise_directory)
    // are pruned for walk performance. Dot-prefixed directories and files
    // are skipped too (the HARD dotfile rule — a git-tracked
    // `.github/workflows/*` is skipped too).
    //
    // `git_tracked_files` null (no usable git answer): falls back to the
    // built-in heuristic — dot-prefixed names and a small hardcoded list
    // are excluded outright, both for directories and individual files
    // (some dotfiles carry a non-empty std::filesystem extension per the
    // standard's own rule — e.g. ".env.local".extension() == ".local" — so
    // the `extension` filter alone would not reliably have excluded them).
    //
    // Either way, a walk error (permission denied, a symlink loop, the
    // directory itself vanishing or becoming momentarily inaccessible
    // between a caller's own existence check and this call — a real TOCTOU
    // gap, not hypothetical) stops the walk where it is rather than
    // throwing — whatever was already found is still indexed.
    //
    // `walk_complete`, when non-null, is set to false if the walk did not
    // finish cleanly (iterator construction failed, or a later
    // `increment()` failed before reaching the natural end) — false is the
    // "this result is NOT a confirmed, exhaustive answer" signal. This
    // matters most when it stays completely empty: a construction failure
    // (root existed moments ago but is transiently locked/unreadable now —
    // antivirus scan, cloud-sync hydration, etc.) previously produced an
    // empty vector INDISTINGUISHABLE from "this directory genuinely has no
    // matching files" — and a caller doing deletion detection on that
    // silently-empty result (plan_directory_index) had no way to tell "walk
    // failed" from "confirmed empty," so it happily treated every
    // previously-indexed file as deleted. This is exactly how
    // a repo's entire search index could be wiped in one call; see
    // tests/directory_index_test.cpp's regression test. Left null by
    // existing non-deletion-detection callers (KaarneIndexRemote.cpp's
    // build_manifest) that don't need the distinction today.
    //
    // `max_depth` (onboarding guard): when set, only files
    // at most that many directory levels below `root` are returned
    // (root/f is depth 0, root/a/f depth 1, ...); a directory at the cap is
    // not descended into. nullopt (the default, every pre-existing caller)
    // is the unbounded walk. `depth_pruned_directories`, when non-null,
    // receives how many non-noise directories the cap stopped at (0 when no
    // cap is set), so the caller can warn that the walk was truncated.
    //
    // `entry_budget` (the index_walk_
    // budget_entries admin setting): when non-zero, the walk stops as soon
    // as it has visited that many directory entries (files AND directories,
    // pruned noise directories included, counted once each). A stopped walk
    // sets `*walk_complete` false (so deletion detection is skipped) and
    // `*budget_exceeded` true, and returns what it found so far. 0 = no
    // budget (every pre-existing caller). `entries_visited` receives the
    // number of entries counted (never more than the budget).
    //
    // `dot_entries_skipped`, when non-null, receives how many
    // dot-prefixed entries the hard dotfile rule skipped: each pruned
    // dot-directory once (`.git` itself not counted) plus each dot-file
    // that matched the extension filter.
    [[nodiscard]] std::vector<std::filesystem::path> find_matching_files(
        const std::filesystem::path& root,
        const std::optional<std::string>& extension,
        const std::unordered_set<std::string>* git_tracked_files,
        bool* walk_complete = nullptr,
        std::optional<int> max_depth = std::nullopt,
        std::size_t* depth_pruned_directories = nullptr,
        std::size_t entry_budget = 0,
        std::size_t* entries_visited = nullptr,
        bool* budget_exceeded = nullptr,
        std::size_t* dot_entries_skipped = nullptr);
} // namespace kaarne::Indexing
