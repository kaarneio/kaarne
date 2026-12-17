// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/Mailbox.hpp"
#include "kaarne/Platform/Time.hpp"

#include "kaarne/Storage/Statement.hpp"

#include <algorithm>
#include <cstdio>
#include <ctime>
#include <vector>

namespace kaarne::Storage
{
    namespace
    {
        // now + delta, rendered in the SAME "YYYY-MM-DDTHH:MM:SS.mmmZ"
        // shape the mailbox table's own `created`/`timeout` column
        // defaults produce via `strftime('%Y-%m-%dT%H:%M:%fZ','now')`
        // (SQLite's `%f` = two-digit seconds + a 3-digit fraction) --
        // both sides of every `timeout`/`created` comparison in this file
        // need byte-identical formatting for lexicographic TEXT
        // comparison (`? >= timeout`) to mean what it looks like it means.
        // Cross-platform gmtime split follows ToolsOrchestrator.cpp's own
        // system_clock_to_iso precedent (Mcp/Tools/ToolsOrchestrator.cpp).
        [[nodiscard]] std::string iso8601_now_plus(std::chrono::milliseconds delta)
        {
            using namespace std::chrono;
            const auto tp = system_clock::now() + delta;
            const auto since_epoch = tp.time_since_epoch();
            const auto whole_seconds = duration_cast<seconds>(since_epoch);
            const auto millis = duration_cast<milliseconds>(since_epoch - whole_seconds).count();
            const std::time_t seconds_t = whole_seconds.count();
            std::tm utc{};
            Platform::utc_tm(seconds_t, utc);
            char buffer[40] = {};
            std::snprintf(
                buffer, sizeof(buffer), "%04d-%02d-%02dT%02d:%02d:%02d.%03lldZ", utc.tm_year + 1900, utc.tm_mon + 1, utc.tm_mday,
                utc.tm_hour, utc.tm_min, utc.tm_sec, static_cast<long long>(millis));
            return buffer;
        }

        [[nodiscard]] std::string iso8601_now()
        {
            return iso8601_now_plus(std::chrono::milliseconds{0});
        }

        // Same 'm_' || lower(hex(randomblob(16))) shape as the mailbox
        // table's own DEFAULT (Schema.cpp) -- generated explicitly here
        // (rather than relying on the column default via an INSERT that
        // omits `id`) so mailbox_send always knows the id it's about to
        // return without a second round trip, same reasoning
        // AgentNotificationStore.cpp's generate_notification_id gives.
        [[nodiscard]] std::expected<std::string, Error> generate_mailbox_id(Database& db)
        {
            auto stmt = Statement::create(db, "SELECT {NEWID('m_')}");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            return stmt->column_text(0);
        }

        // Database::changes() (the driver's own rows-changed count) -- same "0 rows = false, not a silent no-op
        // success" discipline as AgentPermissionRequestStore.cpp's decide_
        // permission_request / WorkspaceStore.cpp's assign_repo, applied
        // here to the fencing-token guarded UPDATE/DELETE pair below.
        [[nodiscard]] std::expected<bool, Error> row_changed(Database& db)
        {
            return db.changes() > 0;
        }
    } // namespace

    std::expected<std::string, Error> mailbox_send(
        Database& db, std::string_view queue, std::string_view body, std::chrono::milliseconds delay, int priority)
    {
        if (queue.empty())
        {
            return std::unexpected(Error{.code = 0, .message = "mailbox_send: `queue` is required and cannot be empty"});
        }

        auto id = generate_mailbox_id(db);
        if (!id)
        {
            return std::unexpected(id.error());
        }

        auto insert = Statement::create(
            db,
            "INSERT INTO mailbox (id, created, queue, body, timeout, received, priority) VALUES (?1, ?2, ?3, ?4, ?5, 0, ?6)");
        if (!insert)
        {
            return std::unexpected(insert.error());
        }
        const std::string created = iso8601_now();
        const std::string visible_at = iso8601_now_plus(delay);
        if (auto r = insert->bind(1, *id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(2, created); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(3, queue); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(4, body); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(5, visible_at); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(6, static_cast<std::int64_t>(priority)); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return *id;
    }

    std::expected<std::size_t, Error> mailbox_transfer_prefix(
        Database& db, std::string_view from, std::string_view to, std::size_t limit,
        const std::function<bool(std::string_view)>& transferable)
    {
        if (from.empty() || to.empty() || from == to || limit > 64 || !transferable)
        {
            return std::unexpected(Error{.code = 0, .message = "mailbox_transfer_prefix: invalid queues, limit or predicate"});
        }
        if (limit == 0)
        {
            return std::size_t{0};
        }
        auto transaction = Transaction::begin(db);
        if (!transaction)
        {
            return std::unexpected(transaction.error());
        }
        std::vector<std::string> ids;
        {
            // rowid tie-break: `id` is random hex, so ordering ties by id
            // (the branch's first version) reordered same-millisecond sends.
            auto select = Statement::create(
                db,
                "SELECT id, body, received, thread_id IS NULL AND direction IS NULL AND read_at IS NULL FROM mailbox "
                "WHERE queue = ?1 ORDER BY priority DESC, created, {SEQ} LIMIT ?2");
            if (!select)
            {
                return std::unexpected(select.error());
            }
            if (auto r = select->bind(1, from); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = select->bind(2, static_cast<std::int64_t>(limit)); !r)
            {
                return std::unexpected(r.error());
            }
            while (true)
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
                if (select->column_int64(2) != 0 || select->column_int64(3) == 0 || !transferable(select->column_text(1)))
                {
                    break; // FIFO barrier: nothing behind it moves either
                }
                ids.push_back(select->column_text(0));
            }
        }
        for (const auto& id : ids)
        {
            {
                auto update = Statement::create(
                    db,
                    "UPDATE mailbox SET queue = ?1 WHERE id = ?2 AND queue = ?3 AND received = 0 "
                    "AND thread_id IS NULL AND direction IS NULL AND read_at IS NULL");
                if (!update)
                {
                    return std::unexpected(update.error());
                }
                if (auto r = update->bind(1, to); !r)
                {
                    return std::unexpected(r.error());
                }
                if (auto r = update->bind(2, id); !r)
                {
                    return std::unexpected(r.error());
                }
                if (auto r = update->bind(3, from); !r)
                {
                    return std::unexpected(r.error());
                }
                if (auto r = update->step(); !r)
                {
                    return std::unexpected(r.error());
                }
            }
            auto changed = row_changed(db);
            if (!changed)
            {
                return std::unexpected(changed.error());
            }
            if (!*changed)
            {
                return std::unexpected(Error{.code = 0, .message = "mailbox_transfer_prefix: row changed during transfer"});
            }
        }
        if (auto committed = transaction->commit(); !committed)
        {
            return std::unexpected(committed.error());
        }
        return ids.size();
    }

    std::expected<std::optional<MailboxMessage>, Error> mailbox_receive(
        Database& db, std::string_view queue, std::chrono::milliseconds visibility_timeout, int max_receive)
    {
        // The atomic claim, in the shape of the reference pseudocode:
        // one UPDATE...WHERE id=(SELECT...) RETURNING, no
        // Transaction::begin() span at all -- SQLite's own single-
        // statement atomicity is the whole lock, exactly as long as this
        // one step() call, never longer, by construction.
        auto stmt = Statement::create(db, R"sql(
            update mailbox
            set timeout = ?1, received = received + 1
            where id = (
                select id from mailbox
                where queue = ?2 and ?3 >= timeout and received < ?4
                order by priority desc, created, {SEQ}
                limit 1
            )
            returning id, body, received
        )sql");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }

        const std::string now = iso8601_now();
        const std::string claim_until = iso8601_now_plus(visibility_timeout);
        if (auto r = stmt->bind(1, claim_until); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(2, queue); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(3, now); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(4, static_cast<std::int64_t>(max_receive)); !r)
        {
            return std::unexpected(r.error());
        }

        auto has_row = stmt->step();
        if (!has_row)
        {
            return std::unexpected(has_row.error());
        }
        if (!*has_row)
        {
            return std::optional<MailboxMessage>{}; // queue empty or everything delayed/in-flight/dead
        }

        return std::optional<MailboxMessage>{MailboxMessage{
            .id = stmt->column_text(0),
            .body = stmt->column_text(1),
            .received = stmt->column_int64(2),
        }};
    }

    std::expected<bool, Error> mailbox_extend(
        Database& db, std::string_view queue, std::string_view id, std::int64_t received, std::chrono::milliseconds delay)
    {
        auto update = Statement::create(db, "UPDATE mailbox SET timeout = ?1 WHERE queue = ?2 AND id = ?3 AND received = ?4");
        if (!update)
        {
            return std::unexpected(update.error());
        }
        const std::string new_timeout = iso8601_now_plus(delay);
        if (auto r = update->bind(1, new_timeout); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = update->bind(2, queue); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = update->bind(3, id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = update->bind(4, received); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = update->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return row_changed(db);
    }

    std::expected<bool, Error> mailbox_delete(Database& db, std::string_view queue, std::string_view id, std::int64_t received)
    {
        auto del = Statement::create(db, "DELETE FROM mailbox WHERE queue = ?1 AND id = ?2 AND received = ?3");
        if (!del)
        {
            return std::unexpected(del.error());
        }
        if (auto r = del->bind(1, queue); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = del->bind(2, id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = del->bind(3, received); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = del->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return row_changed(db);
    }

    std::expected<MailboxStats, Error> mailbox_stats(Database& db, std::string_view queue, int max_receive)
    {
        // See MailboxStats's own comment (Mailbox.hpp) for exactly what
        // each bucket means and why `max_receive` is required. Numbered
        // parameters (?1/?2/?3), not plain `?`, because ?2 (max_receive)
        // and ?3 (now) are each reused across multiple CASE branches --
        // same idiom WorkClaimStore.cpp's active_task_claim_holder already
        // uses for a repeated parameter. COALESCE(SUM(...), 0): SUM over
        // zero matching rows is NULL, not 0, and an empty/nonexistent
        // queue is a completely ordinary answer here, not an error.
        auto stmt = Statement::create(db, R"sql(
            select
                coalesce(sum(case when received >= ?2 then 1 else 0 end), 0) as dead,
                coalesce(sum(case when received < ?2 and received > 0 and timeout > ?3 then 1 else 0 end), 0) as in_flight,
                coalesce(sum(case when received < ?2 and received = 0 and timeout > ?3 then 1 else 0 end), 0) as delayed,
                coalesce(sum(case when received < ?2 and timeout <= ?3 then 1 else 0 end), 0) as ready
            from mailbox
            where queue = ?1
        )sql");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        const std::string now = iso8601_now();
        if (auto r = stmt->bind(1, queue); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(2, static_cast<std::int64_t>(max_receive)); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(3, now); !r)
        {
            return std::unexpected(r.error());
        }
        auto row = stmt->step();
        if (!row)
        {
            return std::unexpected(row.error());
        }
        // Aggregate query with no GROUP BY -- always exactly one row, even
        // over zero matching source rows (every bucket comes back 0 via
        // the COALESCE above), so `!*row` here would mean something is
        // structurally wrong with the query itself, not "queue is empty".
        if (!*row)
        {
            return std::unexpected(Error{.code = 0, .message = "mailbox_stats: aggregate query returned no row"});
        }

        MailboxStats stats;
        stats.dead = stmt->column_int64(0);
        stats.in_flight = stmt->column_int64(1);
        stats.delayed = stmt->column_int64(2);
        stats.ready = stmt->column_int64(3);
        return stats;
    }

    std::expected<std::unordered_map<std::string, MailboxStats>, Error> mailbox_stats_for_queues(
        Database& db, const std::vector<std::string>& queues, int max_receive)
    {
        constexpr std::size_t kChunk = 400;
        std::unordered_map<std::string, MailboxStats> out;
        for (const auto& queue : queues)
        {
            out.try_emplace(queue);
        }
        const std::string now = iso8601_now();
        for (std::size_t first = 0; first < queues.size(); first += kChunk)
        {
            const std::size_t last = std::min(queues.size(), first + kChunk);
            // ?1 = max_receive, ?2 = now (each reused across the CASE branches), ?3.. = the queue names.
            std::string sql = R"sql(
                select queue,
                    coalesce(sum(case when received >= ?1 then 1 else 0 end), 0) as dead,
                    coalesce(sum(case when received < ?1 and received > 0 and timeout > ?2 then 1 else 0 end), 0) as in_flight,
                    coalesce(sum(case when received < ?1 and received = 0 and timeout > ?2 then 1 else 0 end), 0) as delayed,
                    coalesce(sum(case when received < ?1 and timeout <= ?2 then 1 else 0 end), 0) as ready
                from mailbox
                where queue in ()sql";
            for (std::size_t i = first; i < last; ++i)
            {
                sql += (i == first ? "?" : ",?") + std::to_string(i - first + 3);
            }
            sql += ") group by queue";
            auto stmt = Statement::create(db, sql);
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, static_cast<std::int64_t>(max_receive)); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = stmt->bind(2, now); !r)
            {
                return std::unexpected(r.error());
            }
            for (std::size_t i = first; i < last; ++i)
            {
                if (auto r = stmt->bind(static_cast<int>(i - first + 3), std::string_view(queues[i])); !r)
                {
                    return std::unexpected(r.error());
                }
            }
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
                MailboxStats stats;
                stats.dead = stmt->column_int64(1);
                stats.in_flight = stmt->column_int64(2);
                stats.delayed = stmt->column_int64(3);
                stats.ready = stmt->column_int64(4);
                out[stmt->column_text(0)] = stats;
            }
        }
        return out;
    }

    // Moved unchanged from Orchestrator/FollowUpQueue.cpp.
    // Non-destructive: SELECT only, never touches `timeout`/
    // `received` the way mailbox_receive()'s own claim UPDATE would —
    // safe to call as often as a dashboard's own peek_queue() poll
    // wants without ever bumping a message toward `max_receive` just
    // from being looked at. Same ordering mailbox_receive() itself
    // claims in (`ORDER BY priority DESC, created`), so the index
    // remove_at() is handed by a caller's own earlier peek() lines up
    // with what THIS query returns as long as nothing else drained the
    // queue in between (peek()/remove_at()'s own long-standing "stale
    // index is an ordinary race" contract).
    [[nodiscard]] std::expected<std::vector<MailboxEntry>, Error> mailbox_list_entries(
        Storage::Database& db, std::string_view queue)
    {
        auto stmt =
            Storage::Statement::create(db, "SELECT id, body, received FROM mailbox WHERE queue = ?1 ORDER BY priority DESC, created");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, queue); !r)
        {
            return std::unexpected(r.error());
        }
        std::vector<MailboxEntry> out;
        while (true)
        {
            auto has_row = stmt->step();
            if (!has_row)
            {
                return std::unexpected(has_row.error());
            }
            if (!*has_row)
            {
                break;
            }
            out.push_back(MailboxEntry{
                .id = stmt->column_text(0),
                .body = stmt->column_text(1),
                .received = stmt->column_int64(2),
            });
        }
        return out;
    }

    // enqueue()'s never-overtake check: does
    // `queue` hold any row at all (ready, delayed or claimed -- every
    // one of them is older than a message arriving now). Read-only,
    // served by mailbox_queue_priority_created_idx.
    [[nodiscard]] std::expected<bool, Error> mailbox_has_rows(Storage::Database& db, std::string_view queue)
    {
        auto stmt = Storage::Statement::create(db, "SELECT 1 FROM mailbox WHERE queue = ?1 LIMIT 1");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto bound = stmt->bind(1, queue); !bound)
        {
            return std::unexpected(bound.error());
        }
        auto has_row = stmt->step();
        if (!has_row)
        {
            return std::unexpected(has_row.error());
        }
        return *has_row;
    }
} // namespace kaarne::Storage
