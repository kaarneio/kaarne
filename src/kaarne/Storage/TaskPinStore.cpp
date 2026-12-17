// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/TaskPinStore.hpp"

#include "kaarne/Platform/Time.hpp"
#include "kaarne/Storage/Statement.hpp"

#include <chrono>
#include <cstdio>
#include <ctime>
#include <optional>
#include <utility>

namespace kaarne::Storage
{
    namespace
    {
        // Join the caller's transaction when one is open (Transaction does not
        // nest), else open one: the idiom of QuestionAttachmentStore.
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

        [[nodiscard]] std::expected<void, Error> commit_own(std::optional<Transaction>& own)
        {
            return own ? own->commit() : std::expected<void, Error>{};
        }

        // Binds (principal_id, task_id) to ?1, ?2.
        [[nodiscard]] std::expected<void, Error> bind_key(Statement& stmt, std::int64_t principal_id, std::string_view task_id)
        {
            if (auto bound = stmt.bind(1, principal_id); !bound)
            {
                return bound;
            }
            return stmt.bind(2, task_id);
        }
    } // namespace

    std::string task_pin_now_text()
    {
        const auto now = std::chrono::system_clock::now();
        const auto since_epoch = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch());
        const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(since_epoch);
        const auto millis = static_cast<int>((since_epoch - seconds).count());
        std::tm tm{};
        if (!Platform::utc_tm(static_cast<std::time_t>(seconds.count()), tm))
        {
            return "1970-01-01 00:00:00.000";
        }
        char buffer[32] = {};
        const auto n = std::strftime(buffer, sizeof buffer, "%Y-%m-%d %H:%M:%S", &tm);
        char fraction[8] = {};
        std::snprintf(fraction, sizeof fraction, ".%03d", millis);
        return std::string(buffer, n) + fraction;
    }

    std::expected<TaskPinResult, Error> pin_task(Database& db, std::int64_t principal_id, std::string_view task_id, std::string_view pinned_at)
    {
        auto own = join_or_begin(db);
        if (!own)
        {
            return std::unexpected(own.error());
        }

        // Already pinned: the first pinned_at stands, nothing is written.
        {
            auto existing = Statement::create(db, "SELECT pinned_at FROM task_pin WHERE principal_id = ?1 AND task_id = ?2");
            if (!existing)
            {
                return std::unexpected(existing.error());
            }
            if (auto bound = bind_key(*existing, principal_id, task_id); !bound)
            {
                return std::unexpected(bound.error());
            }
            auto row = existing->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (*row)
            {
                TaskPinResult result{.outcome = TaskPinOutcome::AlreadyPinned, .pinned_at = existing->column_text(0)};
                if (auto committed = commit_own(*own); !committed)
                {
                    return std::unexpected(committed.error());
                }
                return result;
            }
        }

        // An unknown task is an outcome, not a foreign-key error: the route
        // answers 404 for it without parsing a driver message.
        {
            auto task = Statement::create(db, "SELECT 1 FROM task WHERE task_id = ?1");
            if (!task)
            {
                return std::unexpected(task.error());
            }
            if (auto bound = task->bind(1, task_id); !bound)
            {
                return std::unexpected(bound.error());
            }
            auto row = task->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                return TaskPinResult{.outcome = TaskPinOutcome::UnknownTask, .pinned_at = {}};
            }
        }

        // The ceiling: counted inside the same transaction as the insert.
        {
            auto count = Statement::create(db, "SELECT COUNT(*) FROM task_pin WHERE principal_id = ?1");
            if (!count)
            {
                return std::unexpected(count.error());
            }
            if (auto bound = count->bind(1, principal_id); !bound)
            {
                return std::unexpected(bound.error());
            }
            auto row = count->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (*row && count->column_int64(0) >= kTaskPinLimit)
            {
                return TaskPinResult{.outcome = TaskPinOutcome::LimitReached, .pinned_at = {}};
            }
        }

        const std::string stamp = pinned_at.empty() ? task_pin_now_text() : std::string(pinned_at);
        auto insert = Statement::create(db, "INSERT INTO task_pin (principal_id, task_id, pinned_at) VALUES (?1, ?2, ?3)");
        if (!insert)
        {
            return std::unexpected(insert.error());
        }
        if (auto bound = bind_key(*insert, principal_id, task_id); !bound)
        {
            return std::unexpected(bound.error());
        }
        if (auto bound = insert->bind(3, std::string_view(stamp)); !bound)
        {
            return std::unexpected(bound.error());
        }
        if (auto stepped = insert->step(); !stepped)
        {
            return std::unexpected(stepped.error());
        }
        if (auto committed = commit_own(*own); !committed)
        {
            return std::unexpected(committed.error());
        }
        return TaskPinResult{.outcome = TaskPinOutcome::Pinned, .pinned_at = stamp};
    }

    std::expected<bool, Error> unpin_task(Database& db, std::int64_t principal_id, std::string_view task_id)
    {
        auto own = join_or_begin(db);
        if (!own)
        {
            return std::unexpected(own.error());
        }
        auto erase = Statement::create(db, "DELETE FROM task_pin WHERE principal_id = ?1 AND task_id = ?2");
        if (!erase)
        {
            return std::unexpected(erase.error());
        }
        if (auto bound = bind_key(*erase, principal_id, task_id); !bound)
        {
            return std::unexpected(bound.error());
        }
        if (auto stepped = erase->step(); !stepped)
        {
            return std::unexpected(stepped.error());
        }
        const bool removed = db.changes() > 0;
        if (auto committed = commit_own(*own); !committed)
        {
            return std::unexpected(committed.error());
        }
        return removed;
    }

    std::expected<std::vector<TaskPin>, Error> list_task_pins(Database& db, std::int64_t principal_id)
    {
        auto select = Statement::create(db,
            "SELECT task_id, pinned_at FROM task_pin WHERE principal_id = ?1 ORDER BY pinned_at DESC, task_id ASC");
        if (!select)
        {
            return std::unexpected(select.error());
        }
        if (auto bound = select->bind(1, principal_id); !bound)
        {
            return std::unexpected(bound.error());
        }
        std::vector<TaskPin> out;
        for (;;)
        {
            auto row = select->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                break;
            }
            out.push_back(TaskPin{.task_id = select->column_text(0), .pinned_at = select->column_text(1)});
        }
        return out;
    }
} // namespace kaarne::Storage
