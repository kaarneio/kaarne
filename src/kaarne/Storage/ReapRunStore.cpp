// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/ReapRunStore.hpp"

#include "kaarne/Storage/Statement.hpp"

#include <algorithm>
#include <cmath>
#include <sstream>

namespace kaarne::Storage
{
    namespace
    {
        [[nodiscard]] Error store_error(std::string message)
        {
            return Error{.code = 0, .message = std::move(message)};
        }

        // Steps a statement to completion and counts the rows it produced (an
        // UPDATE/DELETE ... RETURNING id counts the rows it touched).
        [[nodiscard]] std::expected<int, Error> step_count(Statement& stmt)
        {
            int count = 0;
            while (true)
            {
                auto row = stmt.step();
                if (!row)
                {
                    return std::unexpected(row.error());
                }
                if (!*row)
                {
                    return count;
                }
                ++count;
            }
        }

        constexpr std::string_view kReapRunSelect =
            "SELECT id, kind, trigger, status, started_at, ended_at, duration_ms, worktree_after_hours, build_after_hours, "
            "interval_hours, worktrees_reaped, worktrees_held, worktrees_young, build_dirs_reaped, build_dirs_skipped, "
            "scratch_dirs_reaped, bytes_freed, errors, error_text, dismissed_at FROM reap_run ";

        [[nodiscard]] ReapRunRow row_from_statement(const Statement& stmt)
        {
            ReapRunRow row;
            row.id = stmt.column_int64(0);
            row.kind = stmt.column_text(1);
            row.trigger = stmt.column_text(2);
            row.status = stmt.column_text(3);
            row.started_at = stmt.column_text(4);
            row.ended_at = stmt.column_is_null(5) ? std::string{} : stmt.column_text(5);
            if (!stmt.column_is_null(6))
            {
                row.duration_ms = stmt.column_int64(6);
            }
            row.settings.worktree_after_hours = static_cast<int>(stmt.column_int64(7));
            row.settings.build_after_hours = static_cast<int>(stmt.column_int64(8));
            row.settings.interval_hours = stmt.column_double(9);
            row.counts.worktrees_reaped = static_cast<int>(stmt.column_int64(10));
            row.counts.worktrees_held = static_cast<int>(stmt.column_int64(11));
            row.counts.worktrees_young = static_cast<int>(stmt.column_int64(12));
            row.counts.build_dirs_reaped = static_cast<int>(stmt.column_int64(13));
            row.counts.build_dirs_skipped = static_cast<int>(stmt.column_int64(14));
            row.counts.scratch_dirs_reaped = static_cast<int>(stmt.column_int64(15));
            row.counts.bytes_freed = static_cast<std::uint64_t>(std::max<std::int64_t>(0, stmt.column_int64(16)));
            row.counts.errors = static_cast<int>(stmt.column_int64(17));
            row.error_text = stmt.column_is_null(18) ? std::string{} : stmt.column_text(18);
            row.dismissed_at = stmt.column_is_null(19) ? std::string{} : stmt.column_text(19);
            return row;
        }

        [[nodiscard]] std::string plural(int n, std::string_view one, std::string_view many)
        {
            return std::to_string(n) + " " + std::string(n == 1 ? one : many);
        }

        // 24 -> "24", 0.5 -> "0.5" (hours on the start notice).
        [[nodiscard]] std::string hours_text(double hours)
        {
            if (std::floor(hours) == hours)
            {
                return std::to_string(static_cast<long long>(hours));
            }
            std::ostringstream out;
            out << hours;
            return out.str();
        }
    } // namespace

    std::expected<std::int64_t, Error> begin_reap_run(
        Database& db, std::string_view kind, std::string_view trigger, const ReapRunSettings& settings)
    {
        if (kind.empty())
        {
            return std::unexpected(store_error("begin_reap_run: `kind` is required"));
        }
        if (trigger != "scheduled" && trigger != "manual")
        {
            return std::unexpected(store_error("begin_reap_run: `trigger` must be scheduled or manual"));
        }
        auto insert = Statement::create(
            db,
            "INSERT INTO reap_run (kind, trigger, status, started_at, worktree_after_hours, build_after_hours, interval_hours) "
            "VALUES (?1, ?2, 'running', {NOW}, ?3, ?4, ?5) RETURNING id");
        if (!insert)
        {
            return std::unexpected(insert.error());
        }
        if (auto r = insert->bind(1, kind); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(2, trigger); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(3, static_cast<std::int64_t>(settings.worktree_after_hours)); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(4, static_cast<std::int64_t>(settings.build_after_hours)); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(5, settings.interval_hours); !r)
        {
            return std::unexpected(r.error());
        }
        auto row = insert->step();
        if (!row)
        {
            return std::unexpected(row.error());
        }
        if (!*row)
        {
            return std::unexpected(store_error("begin_reap_run: INSERT returned no id"));
        }
        const std::int64_t id = insert->column_int64(0);
        if (auto done = step_count(*insert); !done)
        {
            return std::unexpected(done.error());
        }
        return id;
    }

    std::expected<void, Error> finish_reap_run(
        Database& db, std::int64_t id, std::string_view status, const ReapRunCounts& counts, std::int64_t duration_ms,
        std::string_view error_text)
    {
        if (status != "ok" && status != "error" && status != "interrupted")
        {
            return std::unexpected(store_error("finish_reap_run: `status` must be ok, error or interrupted"));
        }
        auto update = Statement::create(
            db,
            "UPDATE reap_run SET status = ?2, ended_at = {NOW}, duration_ms = ?3, worktrees_reaped = ?4, "
            "worktrees_held = ?5, worktrees_young = ?6, build_dirs_reaped = ?7, build_dirs_skipped = ?8, "
            "scratch_dirs_reaped = ?9, bytes_freed = ?10, errors = ?11, error_text = ?12 WHERE id = ?1 RETURNING id");
        if (!update)
        {
            return std::unexpected(update.error());
        }
        const auto bind_int = [&update](int index, std::int64_t value) { return update->bind(index, value); };
        for (const auto& r : {
                 bind_int(1, id),
                 update->bind(2, status),
                 bind_int(3, std::max<std::int64_t>(0, duration_ms)),
                 bind_int(4, std::max(0, counts.worktrees_reaped)),
                 bind_int(5, std::max(0, counts.worktrees_held)),
                 bind_int(6, std::max(0, counts.worktrees_young)),
                 bind_int(7, std::max(0, counts.build_dirs_reaped)),
                 bind_int(8, std::max(0, counts.build_dirs_skipped)),
                 bind_int(9, std::max(0, counts.scratch_dirs_reaped)),
                 bind_int(10, static_cast<std::int64_t>(std::min<std::uint64_t>(counts.bytes_freed, INT64_MAX))),
                 bind_int(11, std::max(0, counts.errors)),
                 error_text.empty() ? update->bind_null(12) : update->bind(12, error_text),
             })
        {
            if (!r)
            {
                return std::unexpected(r.error());
            }
        }
        auto touched = step_count(*update);
        if (!touched)
        {
            return std::unexpected(touched.error());
        }
        if (*touched == 0)
        {
            return std::unexpected(store_error("finish_reap_run: no reap run " + std::to_string(id)));
        }
        return {};
    }

    std::expected<std::vector<ReapRunRow>, Error> list_reap_runs(
        Database& db, int limit, bool include_dismissed, std::optional<std::string> since_utc)
    {
        std::string sql(kReapRunSelect);
        sql += "WHERE 1 = 1 ";
        if (!include_dismissed)
        {
            sql += "AND dismissed_at IS NULL ";
        }
        if (since_utc)
        {
            sql += "AND started_at >= ?2 ";
        }
        sql += "ORDER BY id DESC LIMIT ?1";
        auto stmt = Statement::create(db, sql);
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, static_cast<std::int64_t>(std::clamp(limit, 1, 1000))); !r)
        {
            return std::unexpected(r.error());
        }
        if (since_utc)
        {
            if (auto r = stmt->bind(2, *since_utc); !r)
            {
                return std::unexpected(r.error());
            }
        }
        std::vector<ReapRunRow> rows;
        while (true)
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
            rows.push_back(row_from_statement(*stmt));
        }
        return rows;
    }

    std::expected<bool, Error> dismiss_reap_run(Database& db, std::int64_t id)
    {
        auto update = Statement::create(
            db, "UPDATE reap_run SET dismissed_at = COALESCE(dismissed_at, {NOW}) WHERE id = ?1 RETURNING id");
        if (!update)
        {
            return std::unexpected(update.error());
        }
        if (auto r = update->bind(1, id); !r)
        {
            return std::unexpected(r.error());
        }
        auto touched = step_count(*update);
        if (!touched)
        {
            return std::unexpected(touched.error());
        }
        return *touched > 0;
    }

    std::expected<int, Error> close_interrupted_reap_runs(Database& db)
    {
        auto update = Statement::create(
            db,
            "UPDATE reap_run SET status = 'interrupted', ended_at = {NOW}, "
            "error_text = COALESCE(error_text, 'the daemon stopped before the run finished') "
            "WHERE status = 'running' RETURNING id");
        if (!update)
        {
            return std::unexpected(update.error());
        }
        return step_count(*update);
    }

    std::expected<int, Error> prune_reap_runs(Database& db, int keep)
    {
        auto del = Statement::create(
            db,
            "DELETE FROM reap_run WHERE id NOT IN (SELECT id FROM reap_run ORDER BY id DESC LIMIT ?1) RETURNING id");
        if (!del)
        {
            return std::unexpected(del.error());
        }
        if (auto r = del->bind(1, static_cast<std::int64_t>(std::max(1, keep))); !r)
        {
            return std::unexpected(r.error());
        }
        return step_count(*del);
    }

    bool reap_run_is_silent(const ReapRunRow& row)
    {
        const auto& c = row.counts;
        return row.status != "running" && c.worktrees_reaped == 0 && c.build_dirs_reaped == 0 && c.scratch_dirs_reaped == 0 &&
               c.errors == 0;
    }

    std::string reap_run_notice_text(const ReapRunRow& row)
    {
        if (row.status == "running")
        {
            return "Reap run started — worktrees ≥" + hours_text(row.settings.worktree_after_hours) + " h, builds ≥" +
                   hours_text(row.settings.build_after_hours) + " h";
        }
        const auto& c = row.counts;
        std::string text = row.status == "interrupted" ? "Reap run interrupted — " : "Reap run finished — ";
        if (reap_run_is_silent(row))
        {
            text += "nothing reaped";
            if (c.worktrees_held > 0)
            {
                text += ", " + std::to_string(c.worktrees_held) + " held";
            }
            return text;
        }
        text += plural(c.worktrees_reaped, "worktree", "worktrees") + ", " + plural(c.build_dirs_reaped, "build dir", "build dirs");
        if (c.scratch_dirs_reaped > 0)
        {
            text += ", " + plural(c.scratch_dirs_reaped, "scratch dir", "scratch dirs");
        }
        text += " reaped, " + std::to_string(c.worktrees_held) + " held; " + plural(c.errors, "error", "errors");
        return text;
    }
} // namespace kaarne::Storage
