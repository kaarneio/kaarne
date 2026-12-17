// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/TaskDeliverableStore.hpp"

#include "kaarne/Storage/Statement.hpp"

#include <chrono>
#include <format>
#include <optional>
#include <utility>

namespace kaarne::Storage
{
    namespace
    {
        // Join the caller's transaction when one is open (Transaction does not nest), else open one.
        [[nodiscard]] std::expected<std::optional<Transaction>, Error> join_or_begin(Database& db)
        {
            std::optional<Transaction> own;
            if (!db.in_transaction())
            {
                auto begun = Transaction::begin(db);
                if (!begun)
                {
                    return std::unexpected(begun.error());
                }
                own.emplace(std::move(*begun));
            }
            return own;
        }

        // UTC "YYYY-MM-DD HH:MM:SS", bound as a value (no SQL time token: the same text on every backend).
        [[nodiscard]] std::string now_text()
        {
            return std::format("{:%Y-%m-%d %H:%M:%S}", std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now()));
        }

        [[nodiscard]] Error refusal(std::string message)
        {
            return Error{.code = 0, .message = std::move(message)};
        }

        [[nodiscard]] std::expected<void, Error> bind_optional(Statement& stmt, int index, const std::optional<std::int64_t>& value)
        {
            return value ? stmt.bind(index, *value) : stmt.bind_null(index);
        }

        [[nodiscard]] std::expected<void, Error> bind_text_or_null(Statement& stmt, int index, std::string_view value)
        {
            return value.empty() ? stmt.bind_null(index) : stmt.bind(index, value);
        }

        [[nodiscard]] std::optional<std::int64_t> optional_int(const Statement& stmt, int column)
        {
            return stmt.column_is_null(column) ? std::nullopt : std::optional<std::int64_t>(stmt.column_int64(column));
        }

        // Runs one statement to completion.
        [[nodiscard]] std::expected<void, Error> run(Statement& stmt)
        {
            auto stepped = stmt.step();
            if (!stepped)
            {
                return std::unexpected(stepped.error());
            }
            return {};
        }

        [[nodiscard]] std::expected<bool, Error> task_exists(Database& db, std::string_view task_id)
        {
            auto stmt = Statement::create(db, "SELECT 1 FROM task WHERE task_id = ?1");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto bound = stmt->bind(1, task_id); !bound)
            {
                return std::unexpected(bound.error());
            }
            return stmt->step();
        }

        // The row of (task, path) whether listed or removed: nullopt = none; else whether it is removed.
        [[nodiscard]] std::expected<std::optional<bool>, Error> stored_row_removed(Database& db, std::string_view task_id, std::string_view path)
        {
            auto stmt = Statement::create(db, "SELECT removed_at IS NOT NULL FROM task_deliverable WHERE task_id = ?1 AND path = ?2");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto bound = stmt->bind(1, task_id); !bound)
            {
                return std::unexpected(bound.error());
            }
            if (auto bound = stmt->bind(2, path); !bound)
            {
                return std::unexpected(bound.error());
            }
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                return std::optional<bool>{};
            }
            return std::optional<bool>(stmt->column_int64(0) != 0);
        }

        [[nodiscard]] std::expected<std::int64_t, Error> next_ordinal(Database& db, std::string_view task_id)
        {
            auto stmt = Statement::create(db, "SELECT COALESCE(MAX(ordinal), 0) + 1 FROM task_deliverable WHERE task_id = ?1");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto bound = stmt->bind(1, task_id); !bound)
            {
                return std::unexpected(bound.error());
            }
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            return *row ? stmt->column_int64(0) : std::int64_t{1};
        }

        // Binds the measured columns ?3..?12 shared by the insert and the revive/refresh update:
        // repo_id, repo_path, kind, size_bytes, sha256, modified_ns, entry_count, path_only, declared_by, source.
        [[nodiscard]] std::expected<void, Error> bind_measures(
            Statement& stmt, const TaskDeliverableDeclaration& item, const TaskDeliverableChange& change)
        {
            if (auto r = bind_optional(stmt, 3, item.repo_id); !r)
            {
                return r;
            }
            if (auto r = item.repo_id ? stmt.bind(4, item.repo_path) : stmt.bind_null(4); !r)
            {
                return r;
            }
            if (auto r = stmt.bind(5, item.kind); !r)
            {
                return r;
            }
            if (auto r = bind_optional(stmt, 6, item.size_bytes); !r)
            {
                return r;
            }
            if (auto r = bind_text_or_null(stmt, 7, item.sha256); !r)
            {
                return r;
            }
            if (auto r = bind_optional(stmt, 8, item.modified_ns); !r)
            {
                return r;
            }
            if (auto r = bind_optional(stmt, 9, item.entry_count); !r)
            {
                return r;
            }
            if (auto r = stmt.bind(10, std::int64_t{item.path_only ? 1 : 0}); !r)
            {
                return r;
            }
            if (auto r = stmt.bind(11, change.actor); !r)
            {
                return r;
            }
            return stmt.bind(12, change.source);
        }
    } // namespace

    std::expected<std::vector<TaskDeliverable>, Error> list_task_deliverables(Database& db, std::string_view task_id)
    {
        auto stmt = Statement::create(
            db,
            "SELECT task_id, path, repo_id, repo_path, kind, title, ordinal, size_bytes, sha256, modified_ns, entry_count, path_only, "
            "declared_by, declared_at, source FROM task_deliverable WHERE task_id = ?1 AND removed_at IS NULL ORDER BY ordinal, path");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto bound = stmt->bind(1, task_id); !bound)
        {
            return std::unexpected(bound.error());
        }
        std::vector<TaskDeliverable> rows;
        for (;;)
        {
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                break;
            }
            TaskDeliverable item;
            item.task_id = stmt->column_text(0);
            item.path = stmt->column_text(1);
            item.repo_id = optional_int(*stmt, 2);
            item.repo_path = stmt->column_is_null(3) ? std::string{} : stmt->column_text(3);
            item.kind = stmt->column_text(4);
            if (!stmt->column_is_null(5))
            {
                item.title = stmt->column_text(5);
            }
            item.ordinal = stmt->column_int64(6);
            item.size_bytes = optional_int(*stmt, 7);
            item.sha256 = stmt->column_is_null(8) ? std::string{} : stmt->column_text(8);
            item.modified_ns = optional_int(*stmt, 9);
            item.entry_count = optional_int(*stmt, 10);
            item.path_only = stmt->column_int64(11) != 0;
            item.declared_by = stmt->column_text(12);
            item.declared_at = stmt->column_text(13);
            item.source = stmt->column_text(14);
            rows.push_back(std::move(item));
        }
        return rows;
    }

    const TaskDeliverable* find_task_deliverable(const std::vector<TaskDeliverable>& rows, const TaskDeliverableKey& key)
    {
        for (const auto& row : rows)
        {
            if (row.path == key.path)
            {
                return &row;
            }
        }
        if (key.repo_id)
        {
            for (const auto& row : rows)
            {
                if (row.repo_id == key.repo_id && row.repo_path == key.repo_path)
                {
                    return &row;
                }
            }
        }
        return nullptr;
    }

    std::expected<void, Error> apply_task_deliverable_change(Database& db, std::string_view task_id, const TaskDeliverableChange& change)
    {
        if (change.source != "declared" && change.source != "accepted" && change.source != "human")
        {
            return std::unexpected(refusal("a deliverable's source is declared, accepted or human, not `" + change.source + "`"));
        }
        for (const auto& item : change.declare)
        {
            if (item.kind != "file" && item.kind != "folder")
            {
                return std::unexpected(refusal("a deliverable is a file or a folder, not `" + item.kind + "`"));
            }
            if (item.path.empty())
            {
                return std::unexpected(refusal("a deliverable needs a path"));
            }
        }
        const std::string now = now_text();
        auto own = join_or_begin(db);
        if (!own)
        {
            return std::unexpected(own.error());
        }
        auto exists = task_exists(db, task_id);
        if (!exists)
        {
            return std::unexpected(exists.error());
        }
        if (!*exists)
        {
            return std::unexpected(refusal("no task with id `" + std::string(task_id) + "`"));
        }

        if (!change.remove.empty())
        {
            auto listed = list_task_deliverables(db, task_id);
            if (!listed)
            {
                return std::unexpected(listed.error());
            }
            for (const auto& key : change.remove)
            {
                const TaskDeliverable* row = find_task_deliverable(*listed, key);
                if (row == nullptr)
                {
                    return std::unexpected(refusal("`" + key.path + "` is not a deliverable of task " + std::string(task_id)));
                }
                auto stmt = Statement::create(
                    db, "UPDATE task_deliverable SET removed_at = ?4, removed_by = ?3 WHERE task_id = ?1 AND path = ?2 AND removed_at IS NULL");
                if (!stmt)
                {
                    return std::unexpected(stmt.error());
                }
                if (auto r = stmt->bind(1, task_id); !r)
                {
                    return std::unexpected(r.error());
                }
                if (auto r = stmt->bind(2, row->path); !r)
                {
                    return std::unexpected(r.error());
                }
                if (auto r = stmt->bind(3, change.actor); !r)
                {
                    return std::unexpected(r.error());
                }
                if (auto r = stmt->bind(4, now); !r)
                {
                    return std::unexpected(r.error());
                }
                if (auto r = run(*stmt); !r)
                {
                    return r;
                }
                // A later key in the same call must not find the row again.
                listed->erase(listed->begin() + (row - listed->data()));
            }
        }

        for (const auto& item : change.declare)
        {
            auto stored = stored_row_removed(db, task_id, item.path);
            if (!stored)
            {
                return std::unexpected(stored.error());
            }
            // A listed row is refreshed in place (ordinal kept, title kept unless given); a removed row is revived
            // at the end of the list; a new path is appended.
            const bool listed = stored->has_value() && !**stored;
            std::int64_t ordinal = 0;
            if (!listed)
            {
                auto next = next_ordinal(db, task_id);
                if (!next)
                {
                    return std::unexpected(next.error());
                }
                ordinal = *next;
            }
            std::string sql;
            if (!stored->has_value())
            {
                sql = "INSERT INTO task_deliverable (task_id, path, repo_id, repo_path, kind, size_bytes, sha256, modified_ns, entry_count, "
                      "path_only, declared_by, source, title, ordinal, declared_at) "
                      "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12, ?13, ?14, ?15)";
            }
            else
            {
                sql = "UPDATE task_deliverable SET repo_id = ?3, repo_path = ?4, kind = ?5, size_bytes = ?6, sha256 = ?7, modified_ns = ?8, "
                      "entry_count = ?9, path_only = ?10, declared_by = ?11, source = ?12, "
                      "title = CASE WHEN ?15 = 1 THEN ?13 ELSE title END, "
                      "ordinal = CASE WHEN ?14 = 0 THEN ordinal ELSE ?14 END, "
                      "declared_at = ?16, removed_at = NULL, removed_by = NULL WHERE task_id = ?1 AND path = ?2";
            }
            auto stmt = Statement::create(db, sql);
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, task_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = stmt->bind(2, item.path); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = bind_measures(*stmt, item, change); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = item.title ? stmt->bind(13, *item.title) : stmt->bind_null(13); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = stmt->bind(14, ordinal); !r)
            {
                return std::unexpected(r.error());
            }
            // The insert takes the time as ?15; the update takes "title given" as ?15 and the time as ?16.
            if (stored->has_value())
            {
                if (auto r = stmt->bind(15, std::int64_t{item.title ? 1 : 0}); !r)
                {
                    return std::unexpected(r.error());
                }
            }
            if (auto r = stmt->bind(stored->has_value() ? 16 : 15, now); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = run(*stmt); !r)
            {
                return r;
            }
        }
        return own->has_value() ? (*own)->commit() : std::expected<void, Error>{};
    }

    std::expected<std::vector<RepoLocalRoot>, Error> list_repo_local_roots(Database& db)
    {
        auto stmt = Statement::create(db, "SELECT repo_id, local_root FROM repo WHERE local_root IS NOT NULL AND local_root <> '' ORDER BY repo_id");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        std::vector<RepoLocalRoot> roots;
        for (;;)
        {
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                break;
            }
            roots.push_back(RepoLocalRoot{.repo_id = stmt->column_int64(0), .local_root = stmt->column_text(1)});
        }
        return roots;
    }

    std::expected<std::vector<StoredTaskDeliverable>, Error> list_all_task_deliverable_rows(Database& db)
    {
        auto stmt = Statement::create(
            db,
            "SELECT task_id, path, repo_id, repo_path, kind, title, ordinal, size_bytes, sha256, modified_ns, entry_count, path_only, "
            "declared_by, declared_at, source, removed_by, removed_at FROM task_deliverable ORDER BY task_id, path");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        std::vector<StoredTaskDeliverable> rows;
        for (;;)
        {
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                break;
            }
            StoredTaskDeliverable item;
            item.task_id = stmt->column_text(0);
            item.path = stmt->column_text(1);
            item.repo_id = optional_int(*stmt, 2);
            item.repo_path = stmt->column_is_null(3) ? std::string{} : stmt->column_text(3);
            item.kind = stmt->column_text(4);
            if (!stmt->column_is_null(5))
            {
                item.title = stmt->column_text(5);
            }
            item.ordinal = stmt->column_int64(6);
            item.size_bytes = optional_int(*stmt, 7);
            item.sha256 = stmt->column_is_null(8) ? std::string{} : stmt->column_text(8);
            item.modified_ns = optional_int(*stmt, 9);
            item.entry_count = optional_int(*stmt, 10);
            item.path_only = stmt->column_int64(11) != 0;
            item.declared_by = stmt->column_text(12);
            item.declared_at = stmt->column_text(13);
            item.source = stmt->column_text(14);
            item.removed_by = stmt->column_is_null(15) ? std::string{} : stmt->column_text(15);
            item.removed_at = stmt->column_is_null(16) ? std::string{} : stmt->column_text(16);
            rows.push_back(std::move(item));
        }
        return rows;
    }

    namespace
    {
        // Runs a write bound to (?1.., text values) and says whether it changed a row.
        [[nodiscard]] std::expected<bool, Error> write_one(Database& db, std::string_view sql, const std::vector<std::string_view>& values)
        {
            auto stmt = Statement::create(db, sql);
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            for (std::size_t i = 0; i < values.size(); ++i)
            {
                if (auto r = stmt->bind(static_cast<int>(i + 1), values[i]); !r)
                {
                    return std::unexpected(r.error());
                }
            }
            if (auto r = run(*stmt); !r)
            {
                return std::unexpected(r.error());
            }
            return db.changes() > 0;
        }
    } // namespace

    std::expected<bool, Error> move_task_deliverable_path(Database& db, std::string_view task_id, std::string_view old_path, std::string_view new_path)
    {
        if (new_path.empty())
        {
            return std::unexpected(refusal("a deliverable needs a path"));
        }
        return write_one(db, "UPDATE task_deliverable SET path = ?3 WHERE task_id = ?1 AND path = ?2 AND removed_at IS NULL",
                         {task_id, old_path, new_path});
    }
} // namespace kaarne::Storage
