// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// A task's deliverables:
//   task_deliverable (task_id FK task ON DELETE CASCADE, path, repo_id FK repo ON DELETE SET NULL, repo_path,
//                     kind file|folder, title, ordinal, size_bytes, sha256, modified_ns, entry_count, path_only,
//                     declared_by, declared_at, source declared|accepted|human, removed_by, removed_at;
//                     PRIMARY KEY(task_id, path))                                             -- schema v144.
//
// This store is the table's only writer, and it touches no file: the caller (Mcp/TaskDeliverables) checks and
// measures every path with the dispatch lock released and hands the measures in. A removed row keeps its
// removed_at / removed_by and is no longer listed; declaring the same path again revives it with fresh measures
// and the next ordinal.

#include "kaarne/Error.hpp"
#include "kaarne/Storage/Database.hpp"

#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace kaarne::Storage
{
    // One declared path with its measures, as the caller found it on disk at declaration.
    struct TaskDeliverableDeclaration
    {
        std::string path;                     // absolute, canonical, '/' separated -- the key within the task
        std::optional<std::int64_t> repo_id;  // the registered repo whose local_root holds it (the deepest)
        std::string repo_path;                // below that local_root, '/' separated; "" when repo_id is unset
        std::string kind;                     // "file" | "folder"
        std::optional<std::string> title;     // nullopt: a new row gets none, a re-declared row keeps its own
        std::optional<std::int64_t> size_bytes;
        std::string sha256;                   // "" = not hashed (a folder, or a file over the whole-file cap)
        std::optional<std::int64_t> modified_ns;
        std::optional<std::int64_t> entry_count;
        bool path_only = false;               // outside every content root: Kaarne cannot open it
    };

    struct TaskDeliverable : TaskDeliverableDeclaration
    {
        std::string task_id;
        std::int64_t ordinal = 0;
        std::string declared_by; // "session:<id>" | "principal:<id>" | "operator"
        std::string declared_at; // UTC "YYYY-MM-DD HH:MM:SS"
        std::string source;      // "declared" | "accepted" | "human"
    };

    // How a removal names its row: by path, or (a moved repo) by repo + relative path.
    struct TaskDeliverableKey
    {
        std::string path;
        std::optional<std::int64_t> repo_id;
        std::string repo_path;
    };

    struct TaskDeliverableChange
    {
        std::vector<TaskDeliverableKey> remove;            // applied first
        std::vector<TaskDeliverableDeclaration> declare;   // then these, in order
        std::string actor;                                 // declared_by / removed_by
        std::string source = "declared";                   // of every declared row
    };

    // The listed (not removed) deliverables of a task, ordinal order. An unknown task lists nothing.
    [[nodiscard]] std::expected<std::vector<TaskDeliverable>, Error> list_task_deliverables(Database& db, std::string_view task_id);

    // The listed row a key names, if any: path equal, or repo_id + repo_path equal.
    [[nodiscard]] const TaskDeliverable* find_task_deliverable(const std::vector<TaskDeliverable>& rows, const TaskDeliverableKey& key);

    // Removals, then declarations, in one transaction (the caller's when one is open). Refused, nothing written:
    // an unknown task, a removal naming no listed row of the task, a kind other than file|folder, a source other
    // than declared|accepted|human. The error message names the cause.
    [[nodiscard]] std::expected<void, Error> apply_task_deliverable_change(
        Database& db, std::string_view task_id, const TaskDeliverableChange& change);

    // Every repo with a local_root on this machine, repo_id order: the roots a declared path is matched against.
    struct RepoLocalRoot
    {
        std::int64_t repo_id = 0;
        std::string local_root;
    };
    [[nodiscard]] std::expected<std::vector<RepoLocalRoot>, Error> list_repo_local_roots(Database& db);

    // ---- The move_root job's path rewrite ----------
    // Storage/MoveRoot plans the rewrite; move_task_deliverable_path is its only write. Measures, repo_id/repo_path,
    // title, ordinal, the declaration and the removal columns are never written by it.

    // One stored row, listed or removed.
    struct StoredTaskDeliverable : TaskDeliverable
    {
        std::string removed_by; // "" while listed
        std::string removed_at; // "" while listed

        [[nodiscard]] bool removed() const { return !removed_at.empty(); }
    };

    // Every row of every task, listed and removed, (task_id, path) order.
    [[nodiscard]] std::expected<std::vector<StoredTaskDeliverable>, Error> list_all_task_deliverable_rows(Database& db);

    // The LISTED row (task_id, old_path) is stored at new_path from now on; nothing else in it changes. false: no
    // listed row had that key (nothing written). A row at (task_id, new_path) must not exist (the primary key).
    [[nodiscard]] std::expected<bool, Error> move_task_deliverable_path(
        Database& db, std::string_view task_id, std::string_view old_path, std::string_view new_path);
} // namespace kaarne::Storage
