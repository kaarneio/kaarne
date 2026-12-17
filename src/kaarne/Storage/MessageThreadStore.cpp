// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/MessageThreadStore.hpp"

#include "kaarne/Hash.hpp"

#include "kaarne/Storage/Statement.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <functional>
#include <unordered_map>
#include <unordered_set>

namespace kaarne::Storage
{
    namespace
    {
        [[nodiscard]] std::expected<bool, Error> row_exists(Database& db, const char* sql, std::string_view id)
        {
            auto stmt = Statement::create(db, sql);
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, id); !r)
            {
                return std::unexpected(r.error());
            }
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            return *row;
        }

        // Same 'm_'-prefixed shape as Mailbox.cpp's own generate_mailbox_id
        // (mailbox rows this file writes are, physically, mailbox rows) --
        // 'th_' for message_thread's own id, distinct so a stray id string
        // logged somewhere is self-describing about which table it names.
        [[nodiscard]] std::expected<std::string, Error> generate_id(Database& db, std::string_view prefix)
        {
            auto stmt = Statement::create(db, "SELECT {NEWID(?1)}");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, prefix); !r)
            {
                return std::unexpected(r.error());
            }
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            return stmt->column_text(0);
        }

        [[nodiscard]] MessageThreadRow thread_row_from_statement(Statement& stmt)
        {
            MessageThreadRow row;
            row.thread_id = stmt.column_text(0);
            row.workspace_id = stmt.column_int64(1);
            row.origin_session_id = stmt.column_text(2);
            if (!stmt.column_is_null(3))
            {
                row.origin_task_id = stmt.column_text(3);
            }
            row.state = stmt.column_text(4);
            row.created_at = stmt.column_text(5);
            row.last_activity_at = stmt.column_text(6);
            row.sender_role = stmt.column_text(7);
            row.sender_title = stmt.column_text(8);
            return row;
        }

        [[nodiscard]] std::expected<std::int64_t, Error> changes_count(Database& db)
        {
            return static_cast<std::int64_t>(db.changes());
        }

        // The exception, as one SQL predicate over
        // an UPDATE of message_thread: "this thread has no unread
        // user-facing (agent_to_user) message". Shared by both auto-close
        // statements so the two can never disagree on what "unread" means.
        constexpr std::string_view kNoUnreadUserFacingClause =
            "NOT EXISTS (SELECT 1 FROM mailbox m WHERE m.thread_id = message_thread.thread_id "
            "AND m.direction = 'agent_to_user' AND m.read_at IS NULL)";

        constexpr std::string_view kMessageThreadSelect =
            "SELECT thread_id, workspace_id, origin_session_id, origin_task_id, state, created_at, last_activity_at, "
            "sender_role, sender_title FROM message_thread ";
    } // namespace

        // The first mailbox row of a new thread; the caller holds the transaction.
        [[nodiscard]] std::expected<std::string, Error> insert_first_row(Database& db, std::string_view thread_id, std::string_view text, int priority,
            std::string_view direction, const std::optional<MessageAuthor>& author, std::string_view label)
        {
            // Scoped to a nested block so insert_message's own underlying
            // prepared sqlite3_stmt is finalized (Statement's destructor)
            // BEFORE transaction->commit() runs below -- an INSERT ... RETURNING
            // statement's cursor is left positioned ON THE RETURNED ROW after a
            // step() that returns true (unlike a plain INSERT, which reaches
            // SQLITE_DONE on its own first step()), and SQLite refuses to
            // COMMIT while any prepared statement on the same connection is
            // still mid-step / unfinalized -- ensure_schema's own
            // journal_mode_stmt comment (Schema.cpp) documents the exact same
            // failure mode ("cannot commit transaction - SQL statements in
            // progress") this scope avoids.
            std::string message_id;
            {
                auto insert_message = Statement::create(
                    db,
                    "INSERT INTO mailbox (queue, body, priority, received, thread_id, direction, author_principal_id, author_device_id) "
                    "VALUES (?1, ?2, ?3, 0, ?4, ?5, ?6, ?7) RETURNING id");
                if (!insert_message)
                {
                    return std::unexpected(insert_message.error());
                }
                if (auto r = author ? insert_message->bind(6, author->principal_id) : insert_message->bind_null(6); !r)
                {
                    return std::unexpected(r.error());
                }
                if (auto r = (author && author->device_id) ? insert_message->bind(7, std::string_view(*author->device_id))
                                                           : insert_message->bind_null(7);
                    !r)
                {
                    return std::unexpected(r.error());
                }
                if (auto r = insert_message->bind(1, "thread:" + std::string(thread_id)); !r)
                {
                    return std::unexpected(r.error());
                }
                if (auto r = insert_message->bind(2, text); !r)
                {
                    return std::unexpected(r.error());
                }
                if (auto r = insert_message->bind(3, static_cast<std::int64_t>(priority)); !r)
                {
                    return std::unexpected(r.error());
                }
                if (auto r = insert_message->bind(4, thread_id); !r)
                {
                    return std::unexpected(r.error());
                }
                if (auto r = insert_message->bind(5, direction); !r)
                {
                    return std::unexpected(r.error());
                }
                auto message_row = insert_message->step();
                if (!message_row)
                {
                    return std::unexpected(message_row.error());
                }
                if (!*message_row)
                {
                    return std::unexpected(Error{.code = 0, .message = std::string(label) + ": INSERT ... RETURNING produced no row"});
                }
                message_id = insert_message->column_text(0);
            }
            return message_id;
        }

    namespace
    {
        // The one thread-birth write: the message_thread row plus its FIRST
        // mailbox row, atomically. `direction` is agent_to_user for an agent's
        // message(to="user") (create_message_thread) and user_to_agent for a
        // thread a human starts (create_message_thread_from_user);
        // `author` fills mailbox.author_principal_id/author_device_id (NULL when
        // nullopt, exactly what the agent-side insert always wrote). Joins the
        // caller's open transaction when there is one (Transaction does not
        // nest) -- create_user_thread writes the thread, its first row and its
        // participants as ONE unit -- else opens and commits its own.
        [[nodiscard]] std::expected<CreatedThread, Error> create_thread_with_first_row(
            Database& db, std::int64_t workspace_id, std::string_view origin_session_id, std::string_view origin_task_id,
            std::string_view text, int priority, std::string_view direction, const std::optional<MessageAuthor>& author,
            std::string_view label)
        {
            if (text.empty())
            {
                return std::unexpected(Error{.code = 0, .message = std::string(label) + ": `text` is required and cannot be empty"});
            }
            auto session_exists = row_exists(db, "SELECT 1 FROM agent_session WHERE session_id = ?", origin_session_id);
            if (!session_exists)
            {
                return std::unexpected(session_exists.error());
            }
            if (!*session_exists)
            {
                return std::unexpected(
                    Error{.code = 0, .message = std::string(label) + ": no session \"" + std::string(origin_session_id) + "\""});
            }

            std::optional<Transaction> transaction;
            if (!db.in_transaction())
            {
                auto begun = Transaction::begin(db);
                if (!begun)
                {
                    return std::unexpected(begun.error());
                }
                transaction.emplace(std::move(*begun));
            }

            auto thread_id = generate_id(db, "th_");
            if (!thread_id)
            {
                return std::unexpected(thread_id.error());
            }

            auto insert_thread = Statement::create(
                db,
                "INSERT INTO message_thread (thread_id, workspace_id, origin_session_id, origin_task_id, state, created_at, "
                "last_activity_at, sender_role, sender_title) VALUES (?1, ?2, ?3, ?4, 'open', {NOW}, {NOW}, "
                "(SELECT role FROM agent_session WHERE session_id = ?3), (SELECT title FROM agent_session WHERE session_id = ?3))");
            if (!insert_thread)
            {
                return std::unexpected(insert_thread.error());
            }
            if (auto r = insert_thread->bind(1, *thread_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = insert_thread->bind(2, workspace_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = insert_thread->bind(3, origin_session_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (origin_task_id.empty())
            {
                if (auto r = insert_thread->bind_null(4); !r)
                {
                    return std::unexpected(r.error());
                }
            }
            else if (auto r = insert_thread->bind(4, origin_task_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = insert_thread->step(); !r)
            {
                return std::unexpected(r.error());
            }

            auto message_id = insert_first_row(db, *thread_id, text, priority, direction, author, label);
            if (!message_id)
            {
                return std::unexpected(message_id.error());
            }

            if (transaction)
            {
                if (auto committed = transaction->commit(); !committed)
                {
                    return std::unexpected(committed.error());
                }
            }

            return CreatedThread{.thread_id = *thread_id, .message_id = *message_id};
        }
    } // namespace

    std::expected<CreatedThread, Error> create_message_thread(
        Database& db, std::int64_t workspace_id, std::string_view origin_session_id, std::string_view origin_task_id,
        std::string_view text, int priority)
    {
        return create_thread_with_first_row(
            db, workspace_id, origin_session_id, origin_task_id, text, priority, kMessageDirectionAgentToUser, std::nullopt,
            "create_message_thread");
    }

    std::expected<std::optional<CreatedThread>, Error> create_daemon_thread_once(
        Database& db, std::int64_t workspace_id, std::string_view once_key, std::string_view sender_title, std::string_view text)
    {
        if (text.empty())
        {
            return std::unexpected(Error{.code = 0, .message = "create_daemon_thread_once: `text` is required and cannot be empty"});
        }
        std::optional<Transaction> transaction;
        if (!db.in_transaction())
        {
            auto begun = Transaction::begin(db);
            if (!begun)
            {
                return std::unexpected(begun.error());
            }
            transaction.emplace(std::move(*begun));
        }
        const std::string thread_id = "th_" + sha256_hex("daemon|" + std::string(once_key)).substr(0, 32);
        auto insert_thread = Statement::create(
            db,
            "INSERT INTO message_thread (thread_id, workspace_id, origin_session_id, origin_task_id, state, created_at, "
            "last_activity_at, sender_role, sender_title) VALUES (?1, ?2, NULL, NULL, 'open', {NOW}, {NOW}, ?3, ?4) "
            "ON CONFLICT(thread_id) DO NOTHING");
        if (!insert_thread)
        {
            return std::unexpected(insert_thread.error());
        }
        if (auto r = insert_thread->bind(1, std::string_view(thread_id)); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert_thread->bind(2, workspace_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert_thread->bind(3, kThreadSenderDaemon); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert_thread->bind(4, sender_title); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert_thread->step(); !r)
        {
            return std::unexpected(r.error());
        }
        if (db.changes() == 0)
        {
            return std::optional<CreatedThread>{};
        }
        auto message_id = insert_first_row(db, thread_id, text, 0, kMessageDirectionAgentToUser, std::nullopt, "create_daemon_thread_once");
        if (!message_id)
        {
            return std::unexpected(message_id.error());
        }
        if (transaction)
        {
            if (auto committed = transaction->commit(); !committed)
            {
                return std::unexpected(committed.error());
            }
        }
        return std::optional<CreatedThread>(CreatedThread{.thread_id = thread_id, .message_id = *message_id});
    }

    std::expected<CreatedThread, Error> create_message_thread_from_user(
        Database& db, std::int64_t workspace_id, std::string_view origin_session_id, std::string_view text, const MessageAuthor& author)
    {
        return create_thread_with_first_row(
            db, workspace_id, origin_session_id, "", text, 0, kMessageDirectionUserToAgent, author, "create_message_thread_from_user");
    }

    std::expected<bool, Error> discard_message_thread(Database& db, std::string_view thread_id)
    {
        auto transaction = Transaction::begin(db);
        if (!transaction)
        {
            return std::unexpected(transaction.error());
        }
        // mailbox.thread_id carries no FK (v81 ALTER-added), so its rows go
        // explicitly; the participant / read rows would cascade, deleted here
        // too so the result never depends on PRAGMA foreign_keys.
        // The rows' thread_attachment entries first (they would cascade
        // with their mailbox row; explicit for the same reason).
        for (const char* sql : {"DELETE FROM thread_attachment WHERE mailbox_id IN (SELECT id FROM mailbox WHERE thread_id = ?)",
                                "DELETE FROM mailbox WHERE thread_id = ?", "DELETE FROM message_thread_participant WHERE thread_id = ?",
                                "DELETE FROM message_thread_read WHERE thread_id = ?"})
        {
            auto rows = Statement::create(db, sql);
            if (!rows)
            {
                return std::unexpected(rows.error());
            }
            if (auto r = rows->bind(1, thread_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = rows->step(); !r)
            {
                return std::unexpected(r.error());
            }
        }
        std::int64_t deleted = 0;
        {
            auto thread = Statement::create(db, "DELETE FROM message_thread WHERE thread_id = ?");
            if (!thread)
            {
                return std::unexpected(thread.error());
            }
            if (auto r = thread->bind(1, thread_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = thread->step(); !r)
            {
                return std::unexpected(r.error());
            }
            deleted = db.changes();
        }
        if (auto committed = transaction->commit(); !committed)
        {
            return std::unexpected(committed.error());
        }
        return deleted > 0;
    }

    std::expected<bool, Error> thread_started_by_user(Database& db, std::string_view thread_id)
    {
        auto stmt = Statement::create(db, "SELECT direction FROM mailbox WHERE thread_id = ? ORDER BY {SEQ} LIMIT 1");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, thread_id); !r)
        {
            return std::unexpected(r.error());
        }
        auto row = stmt->step();
        if (!row)
        {
            return std::unexpected(row.error());
        }
        return *row && stmt->column_text(0) == kMessageDirectionUserToAgent;
    }

    std::expected<std::optional<std::string>, Error> post_thread_message(
        Database& db, std::string_view thread_id, std::string_view direction, std::string_view text, int priority,
        const std::optional<MessageAuthor>& author)
    {
        if (direction != kMessageDirectionAgentToUser && direction != kMessageDirectionUserToAgent)
        {
            return std::unexpected(Error{.code = 0, .message = "post_thread_message: unknown `direction` \"" + std::string(direction) + "\""});
        }
        if (text.empty())
        {
            return std::unexpected(Error{.code = 0, .message = "post_thread_message: `text` is required and cannot be empty"});
        }

        // Join the caller's open transaction when there is one (Transaction
        // does not nest): post_thread_reply_with_participants writes the reply
        // row and the participant rows as ONE BEGIN IMMEDIATE ... COMMIT. With
        // no transaction open (every other caller) this opens, and commits,
        // its own exactly as before. Same sqlite3_get_autocommit probe as
        // mark_thread_messages_read_for_reader below.
        std::optional<Transaction> own_transaction;
        if (!db.in_transaction())
        {
            auto begun = Transaction::begin(db);
            if (!begun)
            {
                return std::unexpected(begun.error());
            }
            own_transaction.emplace(std::move(*begun));
        }

        auto thread_exists = row_exists(db, "SELECT 1 FROM message_thread WHERE thread_id = ?", thread_id);
        if (!thread_exists)
        {
            return std::unexpected(thread_exists.error());
        }
        if (!*thread_exists)
        {
            return std::optional<std::string>{}; // no such thread -- the route decides the HTTP status
        }

        // Same nested-scope reasoning as create_message_thread's own
        // identical block above: insert_message's prepared statement must
        // be finalized before transaction->commit() runs, or SQLite refuses
        // the commit ("SQL statements in progress") since an INSERT ...
        // RETURNING leaves its cursor positioned on the returned row rather
        // than reaching SQLITE_DONE.
        std::string message_id;
        {
            auto insert_message = Statement::create(
                db,
                "INSERT INTO mailbox (queue, body, priority, received, thread_id, direction, author_principal_id, author_device_id) "
                "VALUES (?1, ?2, ?3, 0, ?4, ?5, ?6, ?7) RETURNING id");
            if (!insert_message)
            {
                return std::unexpected(insert_message.error());
            }
            // The reply's author (schema v95 columns), NULL when
            // the caller named none -- see MessageAuthor's header comment.
            if (auto r = author ? insert_message->bind(6, author->principal_id) : insert_message->bind_null(6); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = (author && author->device_id) ? insert_message->bind(7, std::string_view(*author->device_id))
                                                       : insert_message->bind_null(7);
                !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = insert_message->bind(1, "thread:" + std::string(thread_id)); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = insert_message->bind(2, text); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = insert_message->bind(3, static_cast<std::int64_t>(priority)); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = insert_message->bind(4, thread_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = insert_message->bind(5, direction); !r)
            {
                return std::unexpected(r.error());
            }
            auto message_row = insert_message->step();
            if (!message_row)
            {
                return std::unexpected(message_row.error());
            }
            if (!*message_row)
            {
                return std::unexpected(Error{.code = 0, .message = "post_thread_message: INSERT ... RETURNING produced no row"});
            }
            message_id = insert_message->column_text(0);
        }

        auto touch = Statement::create(db, "UPDATE message_thread SET last_activity_at = {NOW} WHERE thread_id = ?1");
        if (!touch)
        {
            return std::unexpected(touch.error());
        }
        if (auto r = touch->bind(1, thread_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = touch->step(); !r)
        {
            return std::unexpected(r.error());
        }

        // An agent_to_user post re-records the sender
        // snapshot -- the posting (origin) session's role and title at this
        // moment -- while its row exists; once it is gone the last recorded
        // values stay. A user_to_agent reply never touches it.
        if (direction == kMessageDirectionAgentToUser)
        {
            auto snapshot = Statement::create(
                db,
                "UPDATE message_thread SET "
                "sender_role = (SELECT s.role FROM agent_session s WHERE s.session_id = message_thread.origin_session_id), "
                "sender_title = (SELECT s.title FROM agent_session s WHERE s.session_id = message_thread.origin_session_id) "
                "WHERE thread_id = ?1 AND EXISTS (SELECT 1 FROM agent_session s WHERE s.session_id = message_thread.origin_session_id)");
            if (!snapshot)
            {
                return std::unexpected(snapshot.error());
            }
            if (auto r = snapshot->bind(1, thread_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = snapshot->step(); !r)
            {
                return std::unexpected(r.error());
            }
        }

        if (own_transaction)
        {
            if (auto committed = own_transaction->commit(); !committed)
            {
                return std::unexpected(committed.error());
            }
        }

        return std::optional<std::string>{message_id};
    }

    namespace
    {
        // mark_thread_messages_read with a
        // reader -- the reader's watermark, then the legacy mark + resolve
        // (the reader-less call), as one unit.
        [[nodiscard]] std::expected<std::int64_t, Error> mark_thread_messages_read_for_reader(
            Database& db, std::string_view thread_id, std::string_view direction, std::int64_t reader_principal_id)
        {
            if (direction != kMessageDirectionAgentToUser)
            {
                return std::unexpected(Error{.code = 0,
                                             .message = "mark_thread_messages_read: a reader's watermark only covers agent_to_user "
                                                        "messages, not direction `" + std::string(direction) + "`"});
            }

            // Join the caller's transaction when one is open (Transaction
            // does not nest); otherwise open our own, so a WriteQueue BUSY
            // retry of the whole job never finds "watermark moved, read_at
            // not set". Same sqlite3_get_autocommit probe as
            // update_agent_session (AgentSessionStore.cpp).
            std::optional<Transaction> own_transaction;
            if (!db.in_transaction())
            {
                auto begun = Transaction::begin(db);
                if (!begun)
                {
                    return std::unexpected(begun.error());
                }
                own_transaction.emplace(std::move(*begun));
            }

            // Rows newly read FOR THIS READER: every agent_to_user row past
            // its previous watermark (no row = nothing read yet). Counted
            // before the upsert below moves the watermark to the newest.
            std::int64_t newly_read = 0;
            {
                auto count = Statement::create(
                    db,
                    "SELECT COUNT(*) FROM mailbox WHERE thread_id = ?1 AND direction = 'agent_to_user' AND created > "
                    "COALESCE((SELECT read_through FROM message_thread_read WHERE thread_id = ?1 AND principal_id = ?2), '')");
                if (!count)
                {
                    return std::unexpected(count.error());
                }
                if (auto r = count->bind(1, thread_id); !r)
                {
                    return std::unexpected(r.error());
                }
                if (auto r = count->bind(2, reader_principal_id); !r)
                {
                    return std::unexpected(r.error());
                }
                auto row = count->step();
                if (!row)
                {
                    return std::unexpected(row.error());
                }
                newly_read = count->column_int64(0);
            }

            // The watermark only ever moves forward (MAX on conflict), and a
            // thread with no agent_to_user row (or no such thread) writes
            // nothing -- read_through is NOT NULL. The outer WHERE also keeps
            // SQLite's INSERT ... SELECT ... ON CONFLICT parse unambiguous.
            {
                auto upsert = Statement::create(
                    db,
                    "INSERT INTO message_thread_read (thread_id, principal_id, read_through) "
                    "SELECT ?1, ?2, newest FROM (SELECT MAX(created) AS newest FROM mailbox "
                    "WHERE thread_id = ?1 AND direction = 'agent_to_user') WHERE newest IS NOT NULL "
                    "ON CONFLICT (thread_id, principal_id) DO UPDATE SET read_through = MAX(message_thread_read.read_through, excluded.read_through)");
                if (!upsert)
                {
                    return std::unexpected(upsert.error());
                }
                if (auto r = upsert->bind(1, thread_id); !r)
                {
                    return std::unexpected(r.error());
                }
                if (auto r = upsert->bind(2, reader_principal_id); !r)
                {
                    return std::unexpected(r.error());
                }
                if (auto r = upsert->step(); !r)
                {
                    return std::unexpected(r.error());
                }
            }

            // The legacy "first read by anyone" mark and the unchanged
            // resolve step (read by anyone AND the lineage ended).
            if (auto legacy = mark_thread_messages_read(db, thread_id, direction); !legacy)
            {
                return std::unexpected(legacy.error());
            }

            if (own_transaction)
            {
                if (auto committed = own_transaction->commit(); !committed)
                {
                    return std::unexpected(committed.error());
                }
            }
            return newly_read;
        }
    } // namespace

    std::expected<std::int64_t, Error> mark_thread_messages_read(
        Database& db, std::string_view thread_id, std::string_view direction, std::optional<std::int64_t> reader_principal_id)
    {
        if (reader_principal_id)
        {
            return mark_thread_messages_read_for_reader(db, thread_id, direction, *reader_principal_id);
        }

        auto update = Statement::create(
            db,
            "UPDATE mailbox SET read_at = {NOW} WHERE thread_id = ?1 AND direction = ?2 AND read_at IS NULL");
        if (!update)
        {
            return std::unexpected(update.error());
        }
        if (auto r = update->bind(1, thread_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = update->bind(2, direction); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = update->step(); !r)
        {
            return std::unexpected(r.error());
        }

        auto marked = changes_count(db);
        if (!marked)
        {
            return std::unexpected(marked.error());
        }

        // The "persist until read" half: a thread
        // auto_close_threads_for_ended_session() skipped (its origin
        // session ended while it still had unread agent_to_user rows)
        // closes once the human has read it. Runs even when this call
        // marked nothing (a retry after this very UPDATE failed last time
        // must still get the close); conditional, so harmless otherwise.
        if (direction == kMessageDirectionAgentToUser)
        {
            auto resolve = Statement::create(
                db,
                // "ended" means the whole LINEAGE ended -- an exited
                // predecessor whose successor still runs keeps the thread open.
                std::string("UPDATE message_thread SET state = 'resolved' WHERE thread_id = ?1 AND state = 'open' "
                            "AND (message_thread.origin_session_id IS NULL OR (EXISTS (SELECT 1 FROM agent_session o "
                            "WHERE o.session_id = message_thread.origin_session_id) AND NOT EXISTS (SELECT 1 FROM agent_session o "
                            "JOIN agent_session s ON s.session_id = o.session_id OR (o.lineage_id IS NOT NULL AND s.lineage_id = o.lineage_id) "
                            "WHERE o.session_id = message_thread.origin_session_id AND s.status IN ('running', 'sleeping')))) AND ") +
                    std::string(kNoUnreadUserFacingClause));
            if (!resolve)
            {
                return std::unexpected(resolve.error());
            }
            if (auto r = resolve->bind(1, thread_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = resolve->step(); !r)
            {
                return std::unexpected(r.error());
            }
        }
        return *marked;
    }

    std::expected<std::optional<std::string>, Error> thread_read_through(Database& db, std::string_view thread_id, std::int64_t principal_id)
    {
        auto stmt = Statement::create(db, "SELECT read_through FROM message_thread_read WHERE thread_id = ?1 AND principal_id = ?2");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, thread_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(2, principal_id); !r)
        {
            return std::unexpected(r.error());
        }
        auto row = stmt->step();
        if (!row)
        {
            return std::unexpected(row.error());
        }
        if (!*row)
        {
            return std::optional<std::string>{};
        }
        return std::optional<std::string>{stmt->column_text(0)};
    }

    std::expected<std::int64_t, Error> auto_close_threads_for_ended_session(Database& db, std::string_view session_id)
    {
        // No successor -> this session is its lineage's head (or never
        // rotated): close every open thread owned by any iteration of the
        // lineage. A rotated predecessor (a successor names it) closes none.
        auto resolve = Statement::create(
            db,
            std::string("UPDATE message_thread SET state = 'resolved' WHERE state = 'open' "
                        "AND NOT EXISTS (SELECT 1 FROM agent_session n WHERE n.rotated_from_session_id = ?1) "
                        "AND (origin_session_id = ?1 OR origin_session_id IN (SELECT m.session_id FROM agent_session m "
                        "WHERE m.lineage_id IS NOT NULL AND m.lineage_id = (SELECT l.lineage_id FROM agent_session l "
                        "WHERE l.session_id = ?1))) AND ") +
                std::string(kNoUnreadUserFacingClause));
        if (!resolve)
        {
            return std::unexpected(resolve.error());
        }
        if (auto r = resolve->bind(1, session_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = resolve->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return changes_count(db);
    }

    std::expected<std::unordered_map<std::string, std::int64_t>, Error> unread_message_counts_for_sessions(
        Database& db, const std::vector<std::string>& session_ids)
    {
        std::unordered_map<std::string, std::int64_t> out;
        if (session_ids.empty())
        {
            return out; // "IN ()" is invalid SQLite -- same short-circuit list_threads_for_workspaces uses
        }
        std::string sql =
            "SELECT t.origin_session_id, COUNT(*) FROM mailbox m JOIN message_thread t ON t.thread_id = m.thread_id "
            "WHERE m.direction = ?1 AND m.read_at IS NULL AND t.origin_session_id IN (";
        for (std::size_t i = 0; i < session_ids.size(); ++i)
        {
            sql += (i == 0) ? "?" : ", ?";
        }
        sql += ") GROUP BY t.origin_session_id";

        auto stmt = Statement::create(db, sql);
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, kMessageDirectionAgentToUser); !r)
        {
            return std::unexpected(r.error());
        }
        int index = 2;
        for (const auto& id : session_ids)
        {
            if (auto r = stmt->bind(index++, id); !r)
            {
                return std::unexpected(r.error());
            }
        }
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
            out[stmt->column_text(0)] = stmt->column_int64(1);
        }
        return out;
    }

    std::expected<std::optional<MessageThreadRow>, Error> find_message_thread(Database& db, std::string_view thread_id)
    {
        auto stmt = Statement::create(db, std::string(kMessageThreadSelect) + "WHERE thread_id = ?1");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, thread_id); !r)
        {
            return std::unexpected(r.error());
        }
        auto row = stmt->step();
        if (!row)
        {
            return std::unexpected(row.error());
        }
        if (!*row)
        {
            return std::optional<MessageThreadRow>{};
        }
        return std::optional<MessageThreadRow>{thread_row_from_statement(*stmt)};
    }

    std::expected<std::unordered_map<std::string, ThreadSenderIdentity>, Error> resolve_thread_senders(
        Database& db, const std::vector<MessageThreadRow>& threads)
    {
        std::unordered_map<std::string, ThreadSenderIdentity> out;
        if (threads.empty())
        {
            return out;
        }

        // Runs `head` + "(?, ?, ...)" + `tail` over `ids`, calling on_row
        // for every result row. Every query below is an IN (...) batch over
        // the whole thread list (GET /api/inbox caps it at 50), never one
        // query per thread.
        auto query_in = [&db](std::string_view head, std::string_view tail, const std::vector<std::string>& ids,
                              const auto& on_row) -> std::expected<void, Error> {
            if (ids.empty())
            {
                return {}; // "IN ()" is invalid SQLite
            }
            std::string sql(head);
            sql += "(";
            for (std::size_t i = 0; i < ids.size(); ++i)
            {
                sql += (i == 0) ? "?" : ", ?";
            }
            sql += ")";
            sql += tail;
            auto stmt = Statement::create(db, sql);
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            int index = 1;
            for (const auto& id : ids)
            {
                if (auto r = stmt->bind(index++, id); !r)
                {
                    return std::unexpected(r.error());
                }
            }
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
                on_row(*stmt);
            }
            return {};
        };

        std::vector<std::string> session_ids;
        {
            std::unordered_set<std::string> seen;
            for (const auto& thread : threads)
            {
                // Empty = NULL origin (v86: the sender session was deleted)
                // -- nothing to join, the snapshot below answers for it.
                if (!thread.origin_session_id.empty() && seen.insert(thread.origin_session_id).second)
                {
                    session_ids.push_back(thread.origin_session_id);
                }
            }
        }

        // 1. The sender's own row. Absent = the session row is gone.
        std::unordered_map<std::string, ThreadSenderIdentity> by_session;
        if (auto r = query_in(
                "SELECT session_id, COALESCE(role, ''), COALESCE(title, ''), status, COALESCE(lineage_id, '') FROM agent_session "
                "WHERE session_id IN ",
                "", session_ids,
                [&by_session](Statement& stmt) {
                    auto& identity = by_session[stmt.column_text(0)];
                    identity.session_found = true;
                    identity.role = stmt.column_text(1);
                    identity.title = stmt.column_text(2);
                    identity.status = stmt.column_text(3);
                    identity.lineage_id = stmt.column_text(4);
                });
            !r)
        {
            return std::unexpected(r.error());
        }

        // 1b. One correspondent per
        // lineage -- a sender that belongs to a rotation lineage is shown as
        // the lineage HEAD (the live iteration), whichever iteration wrote
        // the thread.
        {
            std::vector<std::string> lineage_ids;
            {
                std::unordered_set<std::string> seen;
                for (const auto& [session_id, identity] : by_session)
                {
                    if (!identity.lineage_id.empty() && seen.insert(identity.lineage_id).second)
                    {
                        lineage_ids.push_back(identity.lineage_id);
                    }
                }
            }
            struct HeadIdentity
            {
                std::string session_id;
                std::string role;
                std::string title;
                std::string status;
                std::int64_t iteration = 0;
            };
            std::unordered_map<std::string, HeadIdentity> heads; // lineage_id -> head
            if (auto r = query_in(
                    "SELECT s.lineage_id, s.session_id, COALESCE(s.role, ''), COALESCE(s.title, ''), s.status, "
                    "COALESCE(s.rotation_iteration, 1) FROM agent_session s WHERE s.lineage_id IN ",
                    " AND NOT EXISTS (SELECT 1 FROM agent_session n WHERE n.rotated_from_session_id = s.session_id)", lineage_ids,
                    [&heads](Statement& stmt) {
                        HeadIdentity head{
                            .session_id = stmt.column_text(1),
                            .role = stmt.column_text(2),
                            .title = stmt.column_text(3),
                            .status = stmt.column_text(4),
                            .iteration = stmt.column_int64(5),
                        };
                        auto [it, inserted] = heads.try_emplace(stmt.column_text(0), head);
                        if (!inserted && (head.iteration > it->second.iteration ||
                                          (head.iteration == it->second.iteration && head.session_id < it->second.session_id)))
                        {
                            it->second = head; // a corrupt multi-head lineage: keep the highest iteration
                        }
                    });
                !r)
            {
                return std::unexpected(r.error());
            }
            for (auto& [session_id, identity] : by_session)
            {
                if (auto head = heads.find(identity.lineage_id); head != heads.end())
                {
                    identity.head_session_id = head->second.session_id;
                    identity.iteration = head->second.iteration;
                    identity.role = head->second.role;
                    identity.title = head->second.title;
                    identity.status = head->second.status;
                }
            }
        }

        // 2. The delegation chain: walk spawned_by upward (owner = parent,
        // target = child -- ToolsOrchestrator's launch writes it that way,
        // same walk as WorkStore's compute_session_ancestry), with the same
        // in-path cycle guard plus a hard depth bound. LEFT JOIN so a hop
        // whose own row is gone still shows its id. Skipped when every
        // thread's origin is NULL (v86): "VALUES" with no rows is invalid SQL.
        if (!session_ids.empty())
        {
            std::string head =
                "WITH RECURSIVE chain(orig_id, cur_id, depth, path) AS ("
                "  SELECT v.column1, v.column1, 0, ',' || v.column1 || ',' FROM (VALUES ";
            for (std::size_t i = 0; i < session_ids.size(); ++i)
            {
                head += (i == 0) ? "(?)" : ", (?)";
            }
            head +=
                ") AS v"
                "  UNION ALL"
                "  SELECT c.orig_id, wl.owner_id, c.depth + 1, c.path || wl.owner_id || ','"
                "  FROM chain c"
                "  JOIN work_link wl ON wl.owner_kind = 'session' AND wl.target_kind = 'session' "
                "AND wl.relation = 'spawned_by' AND wl.target_id = c.cur_id"
                "  WHERE {POSITION(c.path, ',' || wl.owner_id || ',')} = 0 AND c.depth < 32"
                ") "
                "SELECT c.orig_id, c.cur_id, c.depth, COALESCE(s.role, ''), COALESCE(s.title, '') "
                "FROM chain c LEFT JOIN agent_session s ON s.session_id = c.cur_id "
                "WHERE c.depth > 0 ORDER BY c.orig_id, c.depth, c.cur_id";
            auto stmt = Statement::create(db, head);
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            int index = 1;
            for (const auto& id : session_ids)
            {
                if (auto r = stmt->bind(index++, id); !r)
                {
                    return std::unexpected(r.error());
                }
            }
            std::unordered_map<std::string, std::int64_t> last_depth;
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
                const std::string orig = stmt->column_text(0);
                const std::int64_t depth = stmt->column_int64(2);
                // A corrupt multi-parent link can produce two hops at one
                // depth: keep the first (ordered by id), so the chain stays
                // a chain.
                auto [it, inserted] = last_depth.try_emplace(orig, 0);
                if (!inserted && depth <= it->second)
                {
                    continue;
                }
                it->second = depth;
                by_session[orig].parent_chain.push_back(ThreadSenderHop{
                    .session_id = stmt->column_text(1), .role = stmt->column_text(3), .title = stmt->column_text(4)});
            }
        }

        // 3. The session's own spawn origin (a fallback for a thread with no
        // origin_task_id). Deterministic first pick if there are several.
        std::unordered_map<std::string, std::pair<std::string, std::string>> spawn_origin;
        if (auto r = query_in(
                "SELECT target_id, owner_kind, owner_id FROM work_link WHERE target_kind = 'session' AND relation = 'spawned' "
                "AND owner_kind IN ('plan', 'task', 'question') AND target_id IN ",
                " ORDER BY target_id, owner_kind, owner_id", session_ids,
                [&spawn_origin](Statement& stmt) {
                    spawn_origin.try_emplace(stmt.column_text(0), stmt.column_text(1), stmt.column_text(2));
                });
            !r)
        {
            return std::unexpected(r.error());
        }

        // Assemble per thread, collecting the work ids whose titles we need.
        std::vector<std::string> task_ids;
        std::vector<std::string> plan_ids;
        std::vector<std::string> question_ids;
        for (const auto& thread : threads)
        {
            ThreadSenderIdentity identity;
            // An empty (NULL) origin is never in by_session: no live row, no chain.
            if (auto found = by_session.find(thread.origin_session_id); found != by_session.end())
            {
                identity = found->second;
            }
            // The live join wins; only a sender whose
            // row is gone falls back to the role/title the thread recorded
            // when that session posted.
            if (!identity.session_found)
            {
                identity.role = thread.sender_role;
                identity.title = thread.sender_title;
                identity.session_found = thread.sender_role == kThreadSenderDaemon; // nothing was deleted
            }
            if (!thread.origin_task_id.empty())
            {
                identity.origin_kind = "task";
                identity.origin_id = thread.origin_task_id;
            }
            else if (auto origin = spawn_origin.find(thread.origin_session_id); origin != spawn_origin.end())
            {
                identity.origin_kind = origin->second.first;
                identity.origin_id = origin->second.second;
            }
            if (identity.origin_kind == "task")
            {
                task_ids.push_back(identity.origin_id);
            }
            else if (identity.origin_kind == "plan")
            {
                plan_ids.push_back(identity.origin_id);
            }
            else if (identity.origin_kind == "question")
            {
                question_ids.push_back(identity.origin_id);
            }
            out[thread.thread_id] = std::move(identity);
        }

        // 4. Work-item titles, one batch per kind.
        // "<kind>:<id>" -> {title, plan_id}
        std::unordered_map<std::string, std::pair<std::string, std::string>> titles;
        const auto collect = [&titles](std::string_view kind) {
            return [&titles, kind](Statement& stmt) {
                titles[std::string(kind) + ":" + stmt.column_text(0)] = {stmt.column_text(1), stmt.column_text(2)};
            };
        };
        if (auto r = query_in(
                "SELECT task_id, title, COALESCE(plan_id, '') FROM task WHERE task_id IN ", "", task_ids, collect("task"));
            !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = query_in("SELECT plan_id, title, '' FROM plan WHERE plan_id IN ", "", plan_ids, collect("plan")); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = query_in("SELECT question_id, title, COALESCE(plan_id, '') FROM question WHERE question_id IN ", "",
                              question_ids, collect("question"));
            !r)
        {
            return std::unexpected(r.error());
        }
        for (auto& [thread_id, identity] : out)
        {
            if (identity.origin_kind.empty())
            {
                continue;
            }
            if (auto title = titles.find(identity.origin_kind + ":" + identity.origin_id); title != titles.end())
            {
                identity.origin_title = title->second.first;
                identity.origin_plan_id = title->second.second;
            }
        }
        return out;
    }

    std::expected<bool, Error> session_continues_thread(Database& db, const MessageThreadRow& thread, std::string_view session_id)
    {
        if (thread.origin_session_id.empty())
        {
            return false;
        }
        if (thread.origin_session_id == session_id)
        {
            return true;
        }
        auto stmt = Statement::create(
            db,
            "SELECT 1 FROM agent_session o JOIN agent_session s ON s.lineage_id = o.lineage_id "
            "WHERE o.session_id = ?1 AND s.session_id = ?2 AND o.lineage_id IS NOT NULL");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, thread.origin_session_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(2, session_id); !r)
        {
            return std::unexpected(r.error());
        }
        return stmt->step();
    }

    std::expected<std::optional<std::string>, Error> find_lineage_head_session(Database& db, std::string_view session_id)
    {
        auto stmt = Statement::create(
            db,
            "SELECT COALESCE((SELECT h.session_id FROM agent_session h WHERE h.lineage_id = s.lineage_id "
            "AND NOT EXISTS (SELECT 1 FROM agent_session n WHERE n.rotated_from_session_id = h.session_id) "
            "ORDER BY h.rotation_iteration DESC, h.session_id LIMIT 1), s.session_id) "
            "FROM agent_session s WHERE s.session_id = ?1");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, session_id); !r)
        {
            return std::unexpected(r.error());
        }
        auto row = stmt->step();
        if (!row)
        {
            return std::unexpected(row.error());
        }
        if (!*row)
        {
            return std::optional<std::string>{};
        }
        return std::optional<std::string>{stmt->column_text(0)};
    }

    std::expected<std::vector<std::string>, Error> list_open_thread_ids_for_lineage(
        Database& db, std::string_view session_id, int limit)
    {
        auto stmt = Statement::create(
            db,
            "SELECT t.thread_id FROM message_thread t WHERE t.state = 'open' AND (t.origin_session_id = ?1 "
            "OR t.origin_session_id IN (SELECT m.session_id FROM agent_session m WHERE m.lineage_id IS NOT NULL "
            "AND m.lineage_id = (SELECT l.lineage_id FROM agent_session l WHERE l.session_id = ?1))) "
            "ORDER BY t.last_activity_at DESC, t.thread_id LIMIT ?2");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, session_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(2, static_cast<std::int64_t>(limit)); !r)
        {
            return std::unexpected(r.error());
        }
        std::vector<std::string> out;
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
            out.push_back(stmt->column_text(0));
        }
        return out;
    }

    std::expected<std::vector<MessageThreadSummary>, Error> list_threads_for_workspaces(
        Database& db, const std::optional<std::vector<std::int64_t>>& workspace_ids, int limit,
        std::optional<std::int64_t> viewer_principal_id)
    {
        // Same empty-membership-set short-circuit as
        // list_active_notifications_for_workspaces -- "IN ()" is invalid
        // SQLite syntax, and a principal with zero memberships is a real,
        // valid caller, not an error.
        if (workspace_ids && workspace_ids->empty())
        {
            return std::vector<MessageThreadSummary>{};
        }

        std::string sql = std::string(kMessageThreadSelect);
        if (workspace_ids)
        {
            sql += "WHERE workspace_id IN (";
            for (std::size_t i = 0; i < workspace_ids->size(); ++i)
            {
                sql += (i == 0) ? "?" : ", ?";
            }
            sql += ") ";
        }
        // Open before resolved, then newest activity first within each
        // group.
        sql += "ORDER BY (CASE WHEN state = 'open' THEN 0 ELSE 1 END), last_activity_at DESC LIMIT ?";

        auto stmt = Statement::create(db, sql);
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        int index = 1;
        if (workspace_ids)
        {
            for (const auto workspace_id : *workspace_ids)
            {
                if (auto r = stmt->bind(index++, workspace_id); !r)
                {
                    return std::unexpected(r.error());
                }
            }
        }
        if (auto r = stmt->bind(index++, static_cast<std::int64_t>(limit)); !r)
        {
            return std::unexpected(r.error());
        }

        std::vector<MessageThreadSummary> out;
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
            MessageThreadSummary summary;
            summary.thread = thread_row_from_statement(*stmt);
            out.push_back(std::move(summary));
        }
        if (out.empty())
        {
            return out;
        }

        std::vector<std::string> thread_ids;
        thread_ids.reserve(out.size());
        for (const auto& summary : out)
        {
            thread_ids.push_back(summary.thread.thread_id);
        }
        std::string placeholders;
        placeholders.reserve(thread_ids.size() * 2);
        for (std::size_t i = 0; i < thread_ids.size(); ++i)
        {
            placeholders += (i == 0) ? "?" : ", ?";
        }

        // Batch unread counts -- one query for the whole listed set, same
        // "IN (...) over the whole set, not a per-row query" discipline
        // AgentSessionJson.cpp's batch_session_backlinks/
        // list_active_notifications_for_sessions already establish.
        //
        // With a viewer, "unread" is per principal -- rows
        // past that principal's own message_thread_read watermark (no row =
        // all unread), the same single batched query with one LEFT JOIN.
        {
            auto unread_stmt = Statement::create(
                db, viewer_principal_id
                                 ? "SELECT m.thread_id, COUNT(*) FROM mailbox m LEFT JOIN message_thread_read r "
                                   "ON r.thread_id = m.thread_id AND r.principal_id = ? WHERE m.thread_id IN (" +
                                       placeholders + ") AND m.direction = ? AND m.created > COALESCE(r.read_through, '') "
                                                      "GROUP BY m.thread_id"
                                 : "SELECT thread_id, COUNT(*) FROM mailbox WHERE thread_id IN (" + placeholders +
                                       ") AND direction = ? AND read_at IS NULL GROUP BY thread_id");
            if (!unread_stmt)
            {
                return std::unexpected(unread_stmt.error());
            }
            int idx = 1;
            if (viewer_principal_id)
            {
                if (auto r = unread_stmt->bind(idx++, *viewer_principal_id); !r)
                {
                    return std::unexpected(r.error());
                }
            }
            for (const auto& id : thread_ids)
            {
                if (auto r = unread_stmt->bind(idx++, id); !r)
                {
                    return std::unexpected(r.error());
                }
            }
            if (auto r = unread_stmt->bind(idx++, kMessageDirectionAgentToUser); !r)
            {
                return std::unexpected(r.error());
            }
            std::unordered_map<std::string, std::int64_t> unread_by_thread;
            for (;;)
            {
                auto row = unread_stmt->step();
                if (!row)
                {
                    return std::unexpected(row.error());
                }
                if (!*row)
                {
                    break;
                }
                unread_by_thread[unread_stmt->column_text(0)] = unread_stmt->column_int64(1);
            }
            for (auto& summary : out)
            {
                if (auto found = unread_by_thread.find(summary.thread.thread_id); found != unread_by_thread.end())
                {
                    summary.unread_count = found->second;
                }
            }
        }

        // Batch "most recent message per thread" -- one query, ordered
        // (thread_id, created DESC, rowid DESC), keeping only the FIRST row
        // seen per thread_id in the loop below.
        //
        // The
        // tiebreak used to be `id DESC`, but mailbox.id is
        // 'm_' || hex(randomblob(16)), i.e. RANDOM, and `created` only has
        // millisecond resolution: two messages in the same millisecond
        // (the agent's message() followed at once by a continuation) came
        // back in coin-flip order, so the Inbox's lastMessageText showed
        // the OLDER message about half the time
        // (session_notify_test.cpp's thread-continuation case, red ~1 run
        // in 5 alone). rowid is insertion order: mailbox is a rowid table,
        // and a later row always gets a larger rowid than any row still
        // present when it was inserted, deletions of other queues' rows
        // notwithstanding. Same idiom
        // list_active_notifications_for_sessions' own header comment
        // documents ("a caller that only wants ONE per session can just
        // keep the first match per session_id"), applied here per-thread
        // instead of per-session.
        {
            auto last_stmt = Statement::create(
                db, "SELECT thread_id, body, direction, created FROM mailbox WHERE thread_id IN (" + placeholders +
                                 ") ORDER BY thread_id, created DESC, {SEQ} DESC");
            if (!last_stmt)
            {
                return std::unexpected(last_stmt.error());
            }
            int idx = 1;
            for (const auto& id : thread_ids)
            {
                if (auto r = last_stmt->bind(idx++, id); !r)
                {
                    return std::unexpected(r.error());
                }
            }
            std::unordered_set<std::string> seen;
            struct LastMessage
            {
                std::string text;
                std::string direction;
                std::string created_at;
            };
            std::unordered_map<std::string, LastMessage> last_by_thread;
            for (;;)
            {
                auto row = last_stmt->step();
                if (!row)
                {
                    return std::unexpected(row.error());
                }
                if (!*row)
                {
                    break;
                }
                const std::string thread_id = last_stmt->column_text(0);
                if (!seen.insert(thread_id).second)
                {
                    continue; // already have this thread's newest row
                }
                last_by_thread[thread_id] = LastMessage{
                    .text = last_stmt->column_text(1),
                    .direction = last_stmt->column_text(2),
                    .created_at = last_stmt->column_text(3),
                };
            }
            for (auto& summary : out)
            {
                if (auto found = last_by_thread.find(summary.thread.thread_id); found != last_by_thread.end())
                {
                    summary.last_message_text = found->second.text;
                    summary.last_message_direction = found->second.direction;
                    summary.last_message_created_at = found->second.created_at;
                }
            }
        }

        return out;
    }

    std::expected<bool, Error> set_thread_state(
        Database& db, std::string_view thread_id, std::int64_t workspace_id, std::string_view state)
    {
        if (state != "open" && state != "resolved")
        {
            return std::unexpected(Error{.code = 0, .message = "set_thread_state: `state` must be \"open\" or \"resolved\""});
        }

        auto stmt = Statement::create(db, "SELECT 1 FROM message_thread WHERE thread_id = ?1 AND workspace_id = ?2");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, thread_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(2, workspace_id); !r)
        {
            return std::unexpected(r.error());
        }
        auto found = stmt->step();
        if (!found)
        {
            return std::unexpected(found.error());
        }
        if (!*found)
        {
            return false;
        }

        auto update = Statement::create(db, "UPDATE message_thread SET state = ?1 WHERE thread_id = ?2 AND workspace_id = ?3");
        if (!update)
        {
            return std::unexpected(update.error());
        }
        if (auto r = update->bind(1, state); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = update->bind(2, thread_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = update->bind(3, workspace_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = update->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return true;
    }

    // ------------------------------------------------------------------
    // "inbound:" rows (see the
    // header's own section comment for the full model).
    // ------------------------------------------------------------------
    namespace
    {
        [[nodiscard]] std::string inbound_queue(std::string_view session_id)
        {
            return "inbound:" + std::string(session_id);
        }

        [[nodiscard]] std::string inbound_body(const InboundMessage& message)
        {
            nlohmann::json attachments = nlohmann::json::array();
            for (const auto& attachment : message.attachments)
            {
                nlohmann::json item{{"name", attachment.name}, {"bytes", attachment.bytes}, {"kind", attachment.kind}};
                if (!attachment.path.empty())
                {
                    item["path"] = attachment.path;
                }
                attachments.push_back(std::move(item));
            }
            nlohmann::json body{{"text", message.text}, {"from", message.from}, {"attachments", std::move(attachments)}};
            if (!message.thread_id.empty())
            {
                body["threadId"] = message.thread_id;
            }
            if (!message.question_id.empty())
            {
                body["questionId"] = message.question_id; // A ruling keeps its id across re-delivery
            }
            if (!message.channel_id.empty())
            {
                body["channelId"] = message.channel_id; // A channel mention keeps its channel/post
                body["postId"] = message.post_id;
            }
            return body.dump();
        }

        // Columns: id, body, received, created. A body that is not the JSON
        // this file wrote (never expected) degrades to "text = raw body".
        [[nodiscard]] InboundMessage inbound_from_statement(const Statement& stmt)
        {
            InboundMessage message;
            message.id = stmt.column_text(0);
            const std::string raw = stmt.column_text(1);
            message.redeliveries = stmt.column_int64(2);
            message.created_at = stmt.column_text(3);
            const auto body = nlohmann::json::parse(raw, nullptr, false);
            if (body.is_discarded() || !body.is_object())
            {
                message.text = raw;
                return message;
            }
            message.text = body.value("text", std::string{});
            message.from = body.value("from", std::string{});
            message.thread_id = body.value("threadId", std::string{});
            message.question_id = body.value("questionId", std::string{});
            message.channel_id = body.value("channelId", std::string{});
            if (const auto post = body.find("postId"); post != body.end() && post->is_number_integer())
            {
                message.post_id = post->get<std::int64_t>();
            }
            if (body.contains("attachments") && body.at("attachments").is_array())
            {
                for (const auto& attachment : body.at("attachments"))
                {
                    if (attachment.is_object())
                    {
                        message.attachments.push_back(InboundAttachment{
                            .name = attachment.value("name", std::string{}),
                            .bytes = attachment.value("bytes", static_cast<std::int64_t>(0)),
                            .kind = attachment.value("kind", std::string{}),
                            .path = attachment.value("path", std::string{}),
                        });
                    }
                }
            }
            return message;
        }

        [[nodiscard]] std::expected<std::vector<InboundMessage>, Error> collect_inbound(Statement& stmt)
        {
            std::vector<InboundMessage> out;
            for (;;)
            {
                auto row = stmt.step();
                if (!row)
                {
                    return std::unexpected(row.error());
                }
                if (!*row)
                {
                    return out;
                }
                out.push_back(inbound_from_statement(stmt));
            }
        }
    } // namespace

    std::expected<std::int64_t, Error> record_inbound_messages(
        Database& db, std::string_view session_id, const std::vector<InboundMessage>& messages)
    {
        std::int64_t written = 0;
        for (const auto& message : messages)
        {
            if (message.from.empty())
            {
                continue;
            }
            auto insert = Statement::create(
                db,
                "INSERT INTO mailbox (queue, body, priority, received, thread_id, direction) VALUES (?1, ?2, 0, 0, NULL, ?3)");
            if (!insert)
            {
                return std::unexpected(insert.error());
            }
            if (auto r = insert->bind(1, inbound_queue(session_id)); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = insert->bind(2, inbound_body(message)); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = insert->bind(3, kMessageDirectionUserToAgent); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = insert->step(); !r)
            {
                return std::unexpected(r.error());
            }
            ++written;
        }
        return written;
    }

    std::expected<std::int64_t, Error> move_unacked_inbound(Database& db, std::string_view from_session, std::string_view to_session)
    {
        auto stmt = Statement::create(db, "UPDATE mailbox SET queue = ?1 WHERE queue = ?2 AND read_at IS NULL RETURNING id");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, inbound_queue(to_session)); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(2, inbound_queue(from_session)); !r)
        {
            return std::unexpected(r.error());
        }
        std::int64_t moved = 0;
        while (true)
        {
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                return moved;
            }
            ++moved;
        }
    }

    // Oldest first: `created` (millisecond resolution), ties -- rows of one
    // record_inbound_messages batch -- by rowid, i.e. insertion order.
    std::expected<std::vector<InboundMessage>, Error> list_unacked_inbound(Database& db, std::string_view session_id)
    {
        auto stmt = Statement::create(
            db, "SELECT id, body, received, created FROM mailbox WHERE queue = ?1 AND read_at IS NULL ORDER BY created, {SEQ}");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, inbound_queue(session_id)); !r)
        {
            return std::unexpected(r.error());
        }
        return collect_inbound(*stmt);
    }

    std::expected<std::vector<InboundMessage>, Error> redeliver_unacked_inbound(
        Database& db, std::string_view session_id, std::int64_t max_redeliveries)
    {
        // The bump is ONE statement (atomic across every process sharing
        // this database -- two nested kaarne.exe of the same session can't
        // double-count). RETURNING promises no order, so the rows it
        // touched are re-read in list_unacked_inbound's own order.
        auto stmt = Statement::create(
            db, "UPDATE mailbox SET received = received + 1 WHERE queue = ?1 AND read_at IS NULL AND received < ?2 RETURNING id");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, inbound_queue(session_id)); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(2, max_redeliveries); !r)
        {
            return std::unexpected(r.error());
        }
        std::unordered_set<std::string> bumped;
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
            bumped.insert(stmt->column_text(0));
        }
        std::vector<InboundMessage> out;
        if (bumped.empty())
        {
            return out;
        }
        auto unacked = list_unacked_inbound(db, session_id);
        if (!unacked)
        {
            return std::unexpected(unacked.error());
        }
        for (auto& message : *unacked)
        {
            if (bumped.contains(message.id))
            {
                out.push_back(std::move(message));
            }
        }
        return out;
    }

    namespace
    {
        // Acknowledges every unacked row of `session_id` that `matches`
        // selects: the filter fields live in the JSON body (no JSON1 SQL is
        // used anywhere in this codebase), so select, filter here, update by
        // id -- a handful of rows at most.
        [[nodiscard]] std::expected<std::int64_t, Error> ack_inbound_where(
            Database& db, std::string_view session_id, const std::function<bool(const InboundMessage&)>& matches)
        {
            auto unacked = list_unacked_inbound(db, session_id);
            if (!unacked)
            {
                return std::unexpected(unacked.error());
            }
            std::int64_t acked = 0;
            for (const auto& message : *unacked)
            {
                if (!matches(message))
                {
                    continue;
                }
                auto update = Statement::create(
                    db, "UPDATE mailbox SET read_at = {NOW} WHERE queue = ?1 AND id = ?2 AND read_at IS NULL");
                if (!update)
                {
                    return std::unexpected(update.error());
                }
                if (auto r = update->bind(1, inbound_queue(session_id)); !r)
                {
                    return std::unexpected(r.error());
                }
                if (auto r = update->bind(2, message.id); !r)
                {
                    return std::unexpected(r.error());
                }
                if (auto r = update->step(); !r)
                {
                    return std::unexpected(r.error());
                }
                auto changed = changes_count(db);
                if (!changed)
                {
                    return std::unexpected(changed.error());
                }
                acked += *changed;
            }
            return acked;
        }
    } // namespace

    std::expected<std::int64_t, Error> ack_inbound_messages(
        Database& db, std::string_view session_id, std::optional<std::string_view> from_filter)
    {
        if (!from_filter)
        {
            auto update = Statement::create(db, "UPDATE mailbox SET read_at = {NOW} WHERE queue = ?1 AND read_at IS NULL");
            if (!update)
            {
                return std::unexpected(update.error());
            }
            if (auto r = update->bind(1, inbound_queue(session_id)); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = update->step(); !r)
            {
                return std::unexpected(r.error());
            }
            return changes_count(db);
        }
        // Per-author ack.
        return ack_inbound_where(
            db, session_id, [author = *from_filter](const InboundMessage& message) { return message.from == author; });
    }

    std::expected<std::int64_t, Error> ack_inbound_messages_from_any(
        Database& db, std::string_view session_id, const std::vector<std::string_view>& authors)
    {
        return ack_inbound_where(db, session_id, [&authors](const InboundMessage& message) {
            return std::find(authors.begin(), authors.end(), std::string_view(message.from)) != authors.end();
        });
    }

    std::expected<std::int64_t, Error> ack_inbound_matching(
        Database& db, std::string_view session_id, std::string_view text, std::string_view from, std::string_view thread_id)
    {
        return ack_inbound_where(db, session_id, [text, from, thread_id](const InboundMessage& message) {
            return message.text == text && message.from == from && message.thread_id == thread_id;
        });
    }

    std::expected<std::int64_t, Error> ack_inbound_channel_messages(
        Database& db, std::string_view session_id, std::string_view channel_id, std::optional<std::int64_t> through_post_id)
    {
        if (channel_id.empty())
        {
            return std::int64_t{0};
        }
        return ack_inbound_where(db, session_id, [channel_id, through_post_id](const InboundMessage& message) {
            return message.channel_id == channel_id && (!through_post_id || message.post_id <= *through_post_id);
        });
    }

    std::expected<std::unordered_map<std::string, UnackedInboundSummary>, Error> unacked_inbound_summaries_for_sessions(
        Database& db, const std::vector<std::string>& session_ids)
    {
        std::unordered_map<std::string, UnackedInboundSummary> out;
        if (session_ids.empty())
        {
            return out; // "IN ()" is invalid SQLite
        }
        // Served by mailbox_queue_priority_created_idx (queue leads it).
        std::string sql = "SELECT queue, COUNT(*), MAX(received) FROM mailbox WHERE read_at IS NULL AND queue IN (";
        for (std::size_t i = 0; i < session_ids.size(); ++i)
        {
            sql += (i == 0) ? "?" : ", ?";
        }
        sql += ") GROUP BY queue";
        auto stmt = Statement::create(db, sql);
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        int index = 1;
        for (const auto& id : session_ids)
        {
            if (auto r = stmt->bind(index++, inbound_queue(id)); !r)
            {
                return std::unexpected(r.error());
            }
        }
        constexpr std::string_view kPrefix = "inbound:";
        for (;;)
        {
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                return out;
            }
            const std::string queue = stmt->column_text(0);
            UnackedInboundSummary summary;
            summary.count = stmt->column_int64(1);
            summary.max_redeliveries = stmt->column_int64(2);
            summary.flagged = summary.max_redeliveries >= kInboundMaxRedeliveries;
            out.emplace(queue.substr(kPrefix.size()), summary);
        }
    }

    std::expected<Statement, Error> prepare_thread_messages_query(Database& db, std::string_view thread_id)
    {
        auto stmt = Statement::create(
            db,
            "SELECT id, body, direction, priority, created, read_at, author_principal_id, author_device_id FROM mailbox "
            "WHERE thread_id = ?1 ORDER BY created ASC, {SEQ} ASC");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, thread_id); !r)
        {
            return std::unexpected(r.error());
        }
        return std::move(*stmt);
    }
} // namespace kaarne::Storage
