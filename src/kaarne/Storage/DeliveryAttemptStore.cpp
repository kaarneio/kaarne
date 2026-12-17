// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/DeliveryAttemptStore.hpp"

#include "kaarne/Storage/Statement.hpp"

// Works on the mailbox (v81/v86 thread columns, "inbound:" rows).

namespace kaarne::Storage
{
    namespace
    {
        constexpr std::string_view kAttemptColumns =
            "id,queue,generation,request_id,thread_id,turn_id,state,body,detail,priority";

        // The connection's own counter (sqlite3_changes) instead of
        // the SQLite-only `SELECT changes()` -- the same number; the
        // expected<> shape is kept so the callers stay as they are.
        [[nodiscard]] std::expected<std::int64_t, Error> changes(Database& db)
        {
            return static_cast<std::int64_t>(db.changes());
        }

        [[nodiscard]] DeliveryAttempt read_attempt(const Statement& stmt)
        {
            DeliveryAttempt attempt;
            attempt.id = stmt.column_text(0);
            attempt.queue = stmt.column_text(1);
            attempt.generation = stmt.column_text(2);
            attempt.request_id = stmt.column_text(3);
            attempt.thread_id = stmt.column_text(4);
            attempt.turn_id = stmt.column_text(5);
            attempt.state = stmt.column_text(6);
            attempt.body = stmt.column_text(7);
            attempt.detail = stmt.column_text(8);
            attempt.priority = stmt.column_int64(9);
            return attempt;
        }

        // A default string_view has a null data pointer. Statement::bind
        // preserves SQLite's NULL semantics for that pointer; these optional
        // text fields are NOT NULL columns that use empty strings instead.
        [[nodiscard]] std::string_view text_or_empty(std::string_view value)
        {
            return value.empty() ? std::string_view("") : value;
        }

        [[nodiscard]] std::string_view outcome_name(DeliveryOutcome outcome)
        {
            switch (outcome)
            {
            case DeliveryOutcome::Accepted:
                return "accepted";
            case DeliveryOutcome::Rejected:
                return "rejected";
            case DeliveryOutcome::Uncertain:
                return "uncertain";
            }
            return {};
        }
    } // namespace

    std::expected<bool, Error> begin_delivery_attempt(Database& db, std::string_view queue, std::string_view message_id,
                                                      std::int64_t received, std::string_view generation,
                                                      std::string_view request_id, std::string_view thread_id,
                                                      std::string_view turn_id, std::string_view detail)
    {
        if (queue.empty() || message_id.empty() || received <= 0 || generation.empty() || request_id.empty())
            return std::unexpected(Error{0, "Delivery attempt requires a claim, queue, generation and request ID"});
        auto transaction = Transaction::begin(db);
        if (!transaction)
            return std::unexpected(transaction.error());
        {
            // Plain work-queue rows only: a message-thread row (thread_id) or
            // a WaitInbound row (direction/read_at) is never a delivery input.
            auto insert = Statement::create(db, R"sql(
                INSERT INTO delivery_attempt (id, queue, generation, request_id, thread_id, turn_id, detail, state, body, priority)
                SELECT id, queue, ?4, ?5, ?6, ?7, ?8, 'dispatch_begun', body, priority FROM mailbox
                WHERE queue = ?1 AND id = ?2 AND received = ?3
                    AND thread_id IS NULL AND direction IS NULL AND read_at IS NULL
            )sql");
            if (!insert)
                return std::unexpected(insert.error());
            if (auto r = insert->bind(1, queue); !r)
                return std::unexpected(r.error());
            if (auto r = insert->bind(2, message_id); !r)
                return std::unexpected(r.error());
            if (auto r = insert->bind(3, received); !r)
                return std::unexpected(r.error());
            if (auto r = insert->bind(4, generation); !r)
                return std::unexpected(r.error());
            if (auto r = insert->bind(5, request_id); !r)
                return std::unexpected(r.error());
            if (auto r = insert->bind(6, text_or_empty(thread_id)); !r)
                return std::unexpected(r.error());
            if (auto r = insert->bind(7, text_or_empty(turn_id)); !r)
                return std::unexpected(r.error());
            if (auto r = insert->bind(8, text_or_empty(detail)); !r)
                return std::unexpected(r.error());
            if (auto r = insert->step(); !r)
                return std::unexpected(r.error());
        }
        auto inserted = changes(db);
        if (!inserted)
            return std::unexpected(inserted.error());
        if (*inserted == 0)
            return false; // stale/missing claim; Transaction's destructor rolls back (nothing written)
        auto removed = mailbox_delete(db, queue, message_id, received);
        if (!removed)
            return std::unexpected(removed.error());
        if (!*removed)
            return std::unexpected(Error{0, "Delivery claim changed during transfer"});
        if (auto r = transaction->commit(); !r)
            return std::unexpected(r.error());
        return true;
    }

    std::expected<bool, Error> finish_delivery_attempt(Database& db, std::string_view queue, std::string_view id,
                                                       std::string_view generation, DeliveryOutcome outcome,
                                                       std::string_view turn_id, std::string_view detail)
    {
        const auto state = outcome_name(outcome);
        if (state.empty())
            return std::unexpected(Error{0, "Invalid delivery outcome"});
        {
            auto stmt = Statement::create(db, R"sql(
                UPDATE delivery_attempt SET state=?4, turn_id=?5, detail=?6,
                    updated={NOW_ISO}
                WHERE queue=?1 AND id=?2 AND generation=?3 AND state='dispatch_begun'
            )sql");
            if (!stmt)
                return std::unexpected(stmt.error());
            if (auto r = stmt->bind(1, queue); !r)
                return std::unexpected(r.error());
            if (auto r = stmt->bind(2, id); !r)
                return std::unexpected(r.error());
            if (auto r = stmt->bind(3, generation); !r)
                return std::unexpected(r.error());
            if (auto r = stmt->bind(4, state); !r)
                return std::unexpected(r.error());
            if (auto r = stmt->bind(5, text_or_empty(turn_id)); !r)
                return std::unexpected(r.error());
            if (auto r = stmt->bind(6, text_or_empty(detail)); !r)
                return std::unexpected(r.error());
            if (auto r = stmt->step(); !r)
                return std::unexpected(r.error());
        }
        auto count = changes(db);
        if (!count)
            return std::unexpected(count.error());
        return *count != 0;
    }

    std::expected<std::int64_t, Error> recover_delivery_attempts(Database& db, std::string_view queue,
                                                                 std::string_view abandoned_generation)
    {
        if (queue.empty() || abandoned_generation.empty())
            return std::unexpected(Error{0, "Recovery requires a queue and abandoned generation"});
        {
            auto stmt = Statement::create(db, R"sql(
                UPDATE delivery_attempt SET state='uncertain', detail='Dispatcher ended before outcome was persisted',
                    updated={NOW_ISO}
                WHERE queue=?1 AND generation=?2 AND state='dispatch_begun'
            )sql");
            if (!stmt)
                return std::unexpected(stmt.error());
            if (auto r = stmt->bind(1, queue); !r)
                return std::unexpected(r.error());
            if (auto r = stmt->bind(2, abandoned_generation); !r)
                return std::unexpected(r.error());
            if (auto r = stmt->step(); !r)
                return std::unexpected(r.error());
        }
        return changes(db);
    }

    std::expected<std::optional<DeliveryAttempt>, Error> get_delivery_attempt(Database& db, std::string_view queue,
                                                                              std::string_view id)
    {
        auto stmt = Statement::create(db, "SELECT " + std::string(kAttemptColumns) +
                                                       " FROM delivery_attempt WHERE queue=?1 AND id=?2");
        if (!stmt)
            return std::unexpected(stmt.error());
        if (auto r = stmt->bind(1, queue); !r)
            return std::unexpected(r.error());
        if (auto r = stmt->bind(2, id); !r)
            return std::unexpected(r.error());
        auto row = stmt->step();
        if (!row)
            return std::unexpected(row.error());
        if (!*row)
            return std::optional<DeliveryAttempt>{};
        return std::optional<DeliveryAttempt>{read_attempt(*stmt)};
    }

    std::expected<std::vector<DeliveryAttempt>, Error> list_delivery_attempts(Database& db, std::string_view queue,
                                                                              int limit)
    {
        if (queue.empty() || limit < 1 || limit > 1000)
            return std::unexpected(Error{0, "Delivery attempt listing requires a queue and limit 1..1000"});
        // Oldest first, ties on the millisecond `created` broken by insertion
        // order ({SEQ}: rowid / Postgres seq), never by the random mailbox id
        // (Mailbox.cpp's own `created, {SEQ}` precedent).
        auto stmt = Statement::create(db, "SELECT " + std::string(kAttemptColumns) +
                                                       " FROM delivery_attempt WHERE queue=?1 ORDER BY created,{SEQ} LIMIT ?2");
        if (!stmt)
            return std::unexpected(stmt.error());
        if (auto r = stmt->bind(1, queue); !r)
            return std::unexpected(r.error());
        if (auto r = stmt->bind(2, std::int64_t(limit)); !r)
            return std::unexpected(r.error());
        std::vector<DeliveryAttempt> result;
        while (true)
        {
            auto row = stmt->step();
            if (!row)
                return std::unexpected(row.error());
            if (!*row)
                return result;
            result.push_back(read_attempt(*stmt));
        }
    }

    std::expected<bool, Error> has_unresolved_delivery_attempts(Database& db, std::string_view queue)
    {
        auto stmt = Statement::create(db, "SELECT 1 FROM delivery_attempt WHERE queue=?1 AND state IN "
                                                   "('dispatch_begun','rejected','uncertain') LIMIT 1");
        if (!stmt)
            return std::unexpected(stmt.error());
        if (auto r = stmt->bind(1, queue); !r)
            return std::unexpected(r.error());
        return stmt->step();
    }

    std::expected<std::optional<std::string>, Error> resolve_delivery_attempt(Database& db, std::string_view queue,
                                                                              std::string_view id,
                                                                              DeliveryResolution resolution)
    {
        if (resolution != DeliveryResolution::Retry && resolution != DeliveryResolution::Discard)
            return std::unexpected(Error{0, "Invalid delivery resolution"});
        auto transaction = Transaction::begin(db);
        if (!transaction)
            return std::unexpected(transaction.error());
        auto current = get_delivery_attempt(db, queue, id);
        if (!current)
            return std::unexpected(current.error());
        if (!*current || ((**current).state != "rejected" && (**current).state != "uncertain"))
            return std::optional<std::string>{}; // repeated/stale/unknown: nothing changes
        std::string replacement;
        if (resolution == DeliveryResolution::Retry)
        {
            auto sent = mailbox_send(db, queue, (**current).body, {}, static_cast<int>((**current).priority));
            if (!sent)
                return std::unexpected(sent.error()); // Transaction's destructor rolls back
            replacement = std::move(*sent);
        }
        {
            // Fenced on the state just read, inside the same IMMEDIATE
            // transaction: a concurrent resolver cannot double-retry.
            auto stmt = Statement::create(db, R"sql(
                UPDATE delivery_attempt SET state=?3, body='', detail='',
                    updated={NOW_ISO}
                WHERE queue=?1 AND id=?2 AND state IN ('rejected','uncertain')
            )sql");
            if (!stmt)
                return std::unexpected(stmt.error());
            if (auto r = stmt->bind(1, queue); !r)
                return std::unexpected(r.error());
            if (auto r = stmt->bind(2, id); !r)
                return std::unexpected(r.error());
            if (auto r = stmt->bind(3, std::string_view(resolution == DeliveryResolution::Retry ? "retried" : "discarded"));
                !r)
                return std::unexpected(r.error());
            if (auto r = stmt->step(); !r)
                return std::unexpected(r.error());
        }
        auto count = changes(db);
        if (!count)
            return std::unexpected(count.error());
        if (*count != 1)
            return std::unexpected(Error{0, "Delivery attempt changed during resolution"});
        if (auto r = transaction->commit(); !r)
            return std::unexpected(r.error());
        return std::optional<std::string>{std::move(replacement)};
    }

    std::expected<std::vector<DeliveryAttempt>, Error> discard_tool_result_attempts(
        Database& db, std::string_view queue, const DiscardedAttemptHook& in_transaction)
    {
        if (queue.empty())
            return std::unexpected(Error{0, "Discarding tool-result attempts requires a queue"});
        // substr, not LIKE: '_' is a LIKE wildcard. The literal is
        // kToolResultRequestIdPrefix.
        static constexpr std::string_view kMatch =
            "queue=?1 AND state IN ('rejected','uncertain') AND substr(request_id,1,3)='tr_'";
        static_assert(kToolResultRequestIdPrefix == "tr_");
        auto transaction = Transaction::begin(db);
        if (!transaction)
            return std::unexpected(transaction.error());
        std::vector<DeliveryAttempt> discarded;
        {
            auto select = Statement::create(db, "SELECT " + std::string(kAttemptColumns) + " FROM delivery_attempt WHERE " +
                                                    std::string(kMatch) + " ORDER BY created,{SEQ}");
            if (!select)
                return std::unexpected(select.error());
            if (auto r = select->bind(1, queue); !r)
                return std::unexpected(r.error());
            while (true)
            {
                auto row = select->step();
                if (!row)
                    return std::unexpected(row.error());
                if (!*row)
                    break;
                discarded.push_back(read_attempt(*select));
            }
        }
        if (discarded.empty())
            return discarded; // Transaction's destructor rolls back (nothing written)
        if (in_transaction)
        {
            for (const auto& attempt : discarded)
            {
                if (auto r = in_transaction(db, attempt); !r)
                    return std::unexpected(r.error());
            }
        }
        {
            auto update = Statement::create(db, "UPDATE delivery_attempt SET state='discarded', body='', detail='', updated={NOW_ISO} WHERE " +
                                                    std::string(kMatch));
            if (!update)
                return std::unexpected(update.error());
            if (auto r = update->bind(1, queue); !r)
                return std::unexpected(r.error());
            if (auto r = update->step(); !r)
                return std::unexpected(r.error());
        }
        if (auto r = transaction->commit(); !r)
            return std::unexpected(r.error());
        return discarded;
    }

    std::expected<std::int64_t, Error> reap_delivery_attempts(Database& db, int limit)
    {
        if (limit < 1 || limit > 1000)
            return std::unexpected(Error{0, "Delivery reap limit must be 1..1000"});
        {
            // Read-only probe (served by delivery_attempt_reap_idx): an idle
            // pass with nothing settled never opens a write transaction.
            auto probe = Statement::create(db, "SELECT 1 FROM delivery_attempt WHERE state IN "
                                                        "('accepted','retried','discarded') LIMIT 1");
            if (!probe)
                return std::unexpected(probe.error());
            auto any = probe->step();
            if (!any)
                return std::unexpected(any.error());
            if (!*any)
                return std::int64_t{0};
        }
        {
            auto stmt = Statement::create(db, R"sql(
                DELETE FROM delivery_attempt WHERE id IN (
                    SELECT id FROM delivery_attempt WHERE state IN ('accepted','retried','discarded')
                    ORDER BY updated,id LIMIT ?1)
            )sql");
            if (!stmt)
                return std::unexpected(stmt.error());
            if (auto r = stmt->bind(1, std::int64_t(limit)); !r)
                return std::unexpected(r.error());
            if (auto r = stmt->step(); !r)
                return std::unexpected(r.error());
        }
        return changes(db);
    }

    std::expected<std::vector<std::pair<std::string, std::int64_t>>, Error> count_unresolved_delivery_attempts_by_queue(
        Database& db, const std::vector<std::string>& queues)
    {
        std::string placeholders;
        for (std::size_t i = 0; i < queues.size(); ++i)
        {
            placeholders += (i == 0) ? "?" : ", ?";
        }
        auto stmt = Statement::create(
            db, "SELECT queue, COUNT(*) FROM delivery_attempt WHERE queue IN (" + placeholders +
                             ") AND state IN ('dispatch_begun','rejected','uncertain') GROUP BY queue");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        int index = 1;
        for (const auto& queue : queues)
        {
            if (auto r = stmt->bind(index++, std::string_view(queue)); !r)
            {
                return std::unexpected(r.error());
            }
        }
        std::vector<std::pair<std::string, std::int64_t>> out;
        while (true)
        {
            auto step = stmt->step();
            if (!step)
            {
                return std::unexpected(step.error());
            }
            if (!*step)
            {
                break;
            }
            out.emplace_back(stmt->column_text(0), stmt->column_int64(1));
        }
        return out;
    }
} // namespace kaarne::Storage
