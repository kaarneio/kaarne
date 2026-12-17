// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/RunnerCommandStore.hpp"

#include "kaarne/Storage/Statement.hpp"

#include <algorithm>

namespace kaarne::Storage
{
    namespace
    {
        constexpr std::string_view kRunnerCommandColumns =
            "command_id, runner_id, kind, COALESCE(payload, ''), COALESCE(created_at, ''), COALESCE(delivered_at, '')";

        [[nodiscard]] RunnerCommandRow read_runner_command_row(Statement& stmt)
        {
            RunnerCommandRow row;
            row.command_id = stmt.column_int64(0);
            row.runner_id = stmt.column_text(1);
            row.kind = stmt.column_text(2);
            row.payload = stmt.column_text(3);
            row.created_at = stmt.column_text(4);
            row.delivered_at = stmt.column_text(5);
            return row;
        }
    } // namespace

    std::expected<RunnerCommandRow, Error> enqueue_runner_command(
        Database& db, std::string_view runner_id, std::string_view kind, std::string_view payload)
    {
        // model_pull / model_serve / store_set are model-host kinds too.
        const bool model_kind = kind == "model_apply" || kind == "model_stop" || kind == "model_pull" || kind == "model_serve" || kind == "store_set";
        if (kind != "launch" && kind != "followup" && kind != "interrupt" && kind != "cancel" && !model_kind)
        {
            return std::unexpected(Error{.code = 0,
                .message = "runner command kind must be one of \"launch\", \"followup\", \"interrupt\", \"cancel\", "
                           "\"model_apply\", \"model_stop\", \"model_pull\", \"model_serve\", \"store_set\""});
        }

        auto runner_exists =
            Statement::create(db, "SELECT model_host FROM runner WHERE runner_id = ? AND revoked_at IS NULL");
        if (!runner_exists)
        {
            return std::unexpected(runner_exists.error());
        }
        if (auto r = runner_exists->bind(1, runner_id); !r)
        {
            return std::unexpected(r.error());
        }
        auto runner_row = runner_exists->step();
        if (!runner_row)
        {
            return std::unexpected(runner_row.error());
        }
        if (!*runner_row)
        {
            return std::unexpected(Error{.code = 0, .message = "no active runner \"" + std::string(runner_id) + "\""});
        }
        if (model_kind && runner_exists->column_int64(0) == 0)
        {
            return std::unexpected(Error{.code = 0,
                .message = "runner \"" + std::string(runner_id) + "\" is not a model host; \"" + std::string(kind) + "\" is refused"});
        }

        auto insert = Statement::create(
            db, "INSERT INTO runner_command (runner_id, kind, payload, created_at) VALUES (?, ?, ?, {NOW}) RETURNING command_id");
        if (!insert)
        {
            return std::unexpected(insert.error());
        }
        if (auto r = insert->bind(1, runner_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(2, kind); !r)
        {
            return std::unexpected(r.error());
        }
        if (payload.empty())
        {
            if (auto r = insert->bind_null(3); !r)
            {
                return std::unexpected(r.error());
            }
        }
        else if (auto r = insert->bind(3, payload); !r)
        {
            return std::unexpected(r.error());
        }
        // RETURNING command_id (the INTEGER PRIMARY KEY rowid
        // alias, so the value last_insert_rowid() read) instead of the
        // SQLite-only function in the read-back below. Stepped to DONE so
        // the statement completes -- and an autocommit write commits --
        // before the read-back, with any error surfacing through step().
        auto inserted = insert->step();
        if (!inserted)
        {
            return std::unexpected(inserted.error());
        }
        if (!*inserted)
        {
            return std::unexpected(Error{.code = 0, .message = "enqueue_runner_command: INSERT returned no id"});
        }
        const std::int64_t command_id = insert->column_int64(0);
        for (;;)
        {
            auto more = insert->step();
            if (!more)
            {
                return std::unexpected(more.error());
            }
            if (!*more)
            {
                break;
            }
        }

        auto select = Statement::create(
            db,
            "SELECT " + std::string(kRunnerCommandColumns) + " FROM runner_command WHERE command_id = ?");
        if (!select)
        {
            return std::unexpected(select.error());
        }
        if (auto r = select->bind(1, command_id); !r)
        {
            return std::unexpected(r.error());
        }
        auto selected = select->step();
        if (!selected)
        {
            return std::unexpected(selected.error());
        }
        if (!*selected)
        {
            return std::unexpected(Error{.code = 0, .message = "enqueue_runner_command: insert appeared to succeed but the row can't be found"});
        }
        return read_runner_command_row(*select);
    }

    std::expected<std::vector<RunnerCommandRow>, Error> claim_pending_commands(Database& db, std::string_view runner_id)
    {
        // UPDATE ... RETURNING (SQLite 3.35+, this codebase's own vendored
        // version is well past that) claims and reads back the truthful
        // delivered_at in one atomic statement -- no separate SELECT
        // racing another poll's UPDATE in between.
        const std::string sql = "UPDATE runner_command SET delivered_at = {NOW} "
                                 "WHERE runner_id = ? AND delivered_at IS NULL "
                                 "RETURNING " +
            std::string(kRunnerCommandColumns);
        auto stmt = Statement::create(db, sql);
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, runner_id); !r)
        {
            return std::unexpected(r.error());
        }
        std::vector<RunnerCommandRow> out;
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
            out.push_back(read_runner_command_row(*stmt));
        }
        // RETURNING's own row order isn't guaranteed to match insertion
        // order -- sort by command_id so the runner still sees
        // launch/followup/interrupt/cancel in the order they were queued.
        std::sort(out.begin(), out.end(), [](const auto& a, const auto& b) { return a.command_id < b.command_id; });
        return out;
    }
} // namespace kaarne::Storage
