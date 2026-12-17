// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The daemon's half of a task's deliverables: it
// checks a declared path, measures it (size, time, SHA-256 of a file up to kContentBinaryMaxBytes, a folder's entry
// count), says which registered repo holds it and whether Kaarne can open it, and on every read compares the path on
// disk with the measures stored at declaration: present | changed | missing (size and time compared; a file is hashed
// again only when they differ). Storage/TaskDeliverableStore keeps the rows.
//
// Two kinds of function, never mixed: load_deliverable_snapshot reads the database (dispatch_mutex_ held, or on the
// write queue / snapshot reader); everything else touches only the filesystem and the config (the build-log root)
// and must run with the dispatch lock RELEASED.

#include "kaarne/Error.hpp"
#include "kaarne/Storage/Database.hpp"
#include "kaarne/Storage/TaskDeliverableStore.hpp"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace kaarne::Mcp
{
    inline constexpr std::string_view kDeliverablePathOnlyNote = "path only: Kaarne cannot open it";

    // What one path is on disk now.
    struct DeliverableMeasure
    {
        bool exists = false;
        bool is_folder = false;
        std::optional<std::int64_t> size_bytes;  // a file
        std::optional<std::int64_t> modified_ns; // ns since 1970, UTC
        std::optional<std::int64_t> entry_count; // a folder: its direct entries
        std::string sha256;                      // only when asked for, and only a file up to the whole-file cap
    };

    // Filesystem only. `hash` = also hash a file up to kContentBinaryMaxBytes.
    [[nodiscard]] DeliverableMeasure measure_deliverable_path(std::string_view path, bool hash);

    // Filesystem only. A path declared as a deliverable: absolute and existing, else the refusal reason (a sentence
    // naming the path). Measured, canonical, matched against `repos` (the deepest local_root holding it) and against
    // every content root (path_only when none admits it).
    [[nodiscard]] std::expected<Storage::TaskDeliverableDeclaration, std::string> examine_deliverable_path(
        std::string_view raw_path, const std::vector<Storage::RepoLocalRoot>& repos);

    // Filesystem only. The key a removal names: an absolute path (it need not exist any more), else the reason.
    [[nodiscard]] std::expected<Storage::TaskDeliverableKey, std::string> deliverable_removal_key(
        std::string_view raw_path, const std::vector<Storage::RepoLocalRoot>& repos);

    // Filesystem only. The row's state now: "present" | "changed" | "missing"; `current` (optional) gets the measure.
    [[nodiscard]] std::string deliverable_state(
        const Storage::TaskDeliverable& row, const std::vector<Storage::RepoLocalRoot>& repos, DeliverableMeasure* current = nullptr);

    // The path a row is read at now: its repo's live local_root + repo_path, else the declared path.
    [[nodiscard]] std::string deliverable_current_path(const Storage::TaskDeliverable& row, const std::vector<Storage::RepoLocalRoot>& repos);

    struct DeliverableSnapshot
    {
        std::vector<Storage::TaskDeliverable> rows;
        std::vector<Storage::RepoLocalRoot> repos;
        std::unordered_map<std::int64_t, std::string> repo_names; // live names of the repos the rows name
    };

    // Database only. The repo list is read when the task has rows, or always with for_declaring (a declaration matches
    // its paths against it even on a task that has none yet).
    [[nodiscard]] std::expected<DeliverableSnapshot, Error> load_deliverable_snapshot(
        Storage::Database& db, std::string_view task_id, bool for_declaring = false);

    // Caps on one write (HTTP write route): paths named in one call, and rows a task
    // lists after the call. A declared file is stat'ed and may be hashed (up to 25 MB), so an unbounded list is an
    // unbounded request; a task's list is a handover list, not a file index.
    inline constexpr std::size_t kDeliverablesPerCallMax = 50;
    inline constexpr std::size_t kDeliverablesPerTaskMax = 200;

    struct DeliverableRequestItem
    {
        std::string path;
        std::optional<std::string> title;
    };

    // Filesystem only (dispatch lock RELEASED). Turns a request -- paths to declare and paths to remove -- into the
    // change the store applies, examining EVERY path before anything is written: the removal key, the removal naming a
    // listed row, the declared path absolute and existing, the two caps. A refusal is one message naming every
    // offending path and why ("nothing was written: ...; ..."), the text the work tool's refusal carries too.
    [[nodiscard]] std::expected<Storage::TaskDeliverableChange, std::string> plan_deliverable_change(
        const DeliverableSnapshot& snapshot, std::string_view task_id, const std::vector<DeliverableRequestItem>& declare,
        const std::vector<std::string>& remove, std::string actor, std::string source);

    // Filesystem only. One object per row, ordinal order: path, kind, ordinal, title?, repoId?/repo?/repoPath?, state,
    // declared{bytes?, sha256?, entries?, modifiedAt?}, current{...} (when it exists), pathOnly (+ pathOnlyNote),
    // declaredBy, declaredAt, source.
    [[nodiscard]] nlohmann::json deliverables_json(const DeliverableSnapshot& snapshot);
} // namespace kaarne::Mcp
