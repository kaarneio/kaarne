// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/EventStreamStore.hpp"

#include "kaarne/Storage/Statement.hpp"

#include <initializer_list>
#include <string_view>
#include <functional>
#include <utility>

namespace kaarne::Storage
{
    namespace
    {
        // SQL for "the viewer takes part in the thread named by <thread_column>": a principal_id is an integer, so
        // it is inlined (no bind slot to thread through the generic readers). Answers 1/0.
        [[nodiscard]] std::string event_stream_participant_sql(const EventStreamViewer& viewer, std::string_view thread_column)
        {
            return "EXISTS(SELECT 1 FROM message_thread_participant ep WHERE ep.thread_id = " + std::string(thread_column) +
                " AND ep.principal_id = " + std::to_string(viewer.principal_id) + ")";
        }

        // Runs `sql` with integer binds and hands each row's Statement to `on_row`.
        template <typename OnRow>
        [[nodiscard]] std::expected<void, Error> event_stream_rows(
            Database& db, const std::string& sql, std::initializer_list<std::int64_t> binds, OnRow&& on_row)
        {
            auto statement = Statement::create(db, sql);
            if (!statement)
            {
                return std::unexpected(statement.error());
            }
            int index = 1;
            for (const std::int64_t value : binds)
            {
                if (auto bound = statement->bind(index++, value); !bound)
                {
                    return std::unexpected(bound.error());
                }
            }
            while (true)
            {
                auto stepped = statement->step();
                if (!stepped)
                {
                    return std::unexpected(stepped.error());
                }
                if (!*stepped)
                {
                    return {};
                }
                on_row(*statement);
            }
        }

        [[nodiscard]] std::expected<std::int64_t, Error> event_stream_scalar(Database& db, const std::string& sql)
        {
            std::int64_t value = 0;
            if (auto read = event_stream_rows(db, sql, {}, [&value](Statement& row) { value = row.column_int64(0); }); !read)
            {
                return std::unexpected(read.error());
            }
            return value;
        }

        constexpr std::string_view kDismissedSecSql = "CAST({EPOCH(dismissed_at)} AS INTEGER)";
        constexpr std::string_view kQuestionSecSql = "CAST({EPOCH(updated_at)} AS INTEGER)";

        [[nodiscard]] std::string event_stream_page(int page_rows)
        {
            return " ORDER BY 1 LIMIT " + std::to_string(page_rows);
        }
    } // namespace

    std::expected<std::int64_t, Error> event_stream_head_rowid(Database& db, EventStreamTable table)
    {
        switch (table)
        {
        case EventStreamTable::message_thread:
            return event_stream_scalar(db, "SELECT COALESCE(MAX({SEQ}), 0) FROM message_thread");
        case EventStreamTable::thread_messages:
            return event_stream_scalar(db, "SELECT COALESCE(MAX({SEQ}), 0) FROM mailbox WHERE thread_id IS NOT NULL");
        case EventStreamTable::agent_notification:
            return event_stream_scalar(db, "SELECT COALESCE(MAX({SEQ}), 0) FROM agent_notification");
        case EventStreamTable::question:
            return event_stream_scalar(db, "SELECT COALESCE(MAX({SEQ}), 0) FROM question");
        case EventStreamTable::channel_post:
            return event_stream_scalar(db, "SELECT COALESCE(MAX({SEQ}), 0) FROM channel_post");
        case EventStreamTable::message_thread_participant:
            return event_stream_scalar(db, "SELECT COALESCE(MAX({SEQ}), 0) FROM message_thread_participant");
        }
        return std::unexpected(Error{.code = 0, .message = "event_stream_head_rowid: unknown table"});
    }

    std::expected<std::int64_t, Error> event_stream_now_seconds_minus(Database& db, int lag_seconds)
    {
        return event_stream_scalar(db, "SELECT CAST({EPOCH('now')} AS INTEGER) - " + std::to_string(lag_seconds));
    }

    std::expected<void, Error> event_stream_thread_state_rows(
        Database& db, const EventStreamViewer& viewer,
        const std::function<void(const EventStreamThreadStateRow&)>& on_row)
    {
        const std::string visible = viewer.sees_every_thread ? std::string("1") : event_stream_participant_sql(viewer, "t.thread_id");
        if (auto read = event_stream_rows(
                db, "SELECT t.thread_id, t.workspace_id, t.state, " + visible + " FROM message_thread t", {},
                [&](Statement& row) {
                    on_row(EventStreamThreadStateRow{
                        .thread_id = row.column_text(0),
                        .workspace_id = row.column_int64(1),
                        .state = row.column_text(2),
                        .visible = row.column_int64(3),
                    });
                });
            !read)
        {
            return std::unexpected(read.error());
        }
        return {};
    }

    std::expected<void, Error> event_stream_update_rows(
        Database& db, EventStreamUpdateFamily family, std::int64_t from, std::int64_t horizon, int page_rows,
        const std::function<void(const EventStreamUpdateRow&)>& on_row)
    {
        const std::string limit = " ORDER BY 3 LIMIT " + std::to_string(page_rows);
        std::string sql;
        if (family == EventStreamUpdateFamily::notification_dismissed)
        {
            sql = "SELECT notification_id, workspace_id, " + std::string(kDismissedSecSql) +
                ", 'dismissed' FROM agent_notification WHERE status = 'dismissed' AND dismissed_at IS NOT NULL AND " +
                std::string(kDismissedSecSql) + " > ?1 AND " + std::string(kDismissedSecSql) + " <= ?2" + limit;
        }
        else
        {
            // A question row that was never touched after birth (updated_at == created_at, still open) is its
            // `created` event's business, not an update.
            sql = "SELECT question_id, workspace_id, " + std::string(kQuestionSecSql) +
                ", status || '|' || length(COALESCE(answer, '')) || '|' || length(title) || '|' || length(COALESCE(body, '')) "
                "FROM question WHERE updated_at IS NOT NULL AND (updated_at IS NOT created_at OR status <> 'open') AND " +
                std::string(kQuestionSecSql) + " > ?1 AND " + std::string(kQuestionSecSql) + " <= ?2" + limit;
        }
        auto read = event_stream_rows(db, sql, {from, horizon}, [&](Statement& row) {
            on_row(EventStreamUpdateRow{
                .id = row.column_text(0),
                .workspace_id = row.column_int64(1),
                .at_second = row.column_int64(2),
                .fingerprint = row.column_text(3),
            });
        });
        if (!read)
        {
            return std::unexpected(read.error());
        }
        return {};
    }

    std::expected<void, Error> event_stream_created_rows(
        Database& db, EventStreamCreatedFamily family, const EventStreamViewer& viewer, std::int64_t after, std::int64_t through,
        int page_rows,
        const std::function<void(const EventStreamCreatedRow&)>& on_row)
    {
        // The created family's table and its columns after rowid: id, workspace_id, <extra>. A thread's <extra> is
        // 'p' when the viewer may see it -- a participant at read time, or sees_every_thread.
        std::string_view table;
        std::string columns;
        switch (family)
        {
        case EventStreamCreatedFamily::message_thread:
            table = "message_thread";
            columns = "thread_id, workspace_id, " +
                (viewer.sees_every_thread
                        ? std::string("'p'")
                        : "CASE WHEN " + event_stream_participant_sql(viewer, "message_thread.thread_id") + " THEN 'p' ELSE '' END");
            break;
        case EventStreamCreatedFamily::agent_notification:
            table = "agent_notification";
            columns = "notification_id, workspace_id, kind";
            break;
        case EventStreamCreatedFamily::question:
            table = "question";
            columns = "question_id, workspace_id, status";
            break;
        }
        auto read = event_stream_rows(
            db,
            "SELECT {SEQ}, " + std::string(columns) + " FROM " + std::string(table) + " WHERE {SEQ} > ?1 AND {SEQ} <= ?2" +
                event_stream_page(page_rows),
            {after, through}, [&](Statement& row) {
                on_row(EventStreamCreatedRow{
                    .rowid = row.column_int64(0),
                    .id = row.column_text(1),
                    .workspace_id = row.column_int64(2),
                    .extra = row.column_text(3),
                });
            });
        if (!read)
        {
            return std::unexpected(read.error());
        }
        return {};
    }

    std::expected<void, Error> event_stream_thread_message_rows(
        Database& db, const EventStreamViewer& viewer, std::int64_t after, int page_rows,
        const std::function<void(const EventStreamThreadMessageRow&)>& on_row)
    {
        auto read = event_stream_rows(
            db,
            "SELECT m.{SEQ}, m.thread_id, t.workspace_id, t.{SEQ}, "
            "m.{SEQ} = (SELECT MIN(fm.{SEQ}) FROM mailbox fm WHERE fm.thread_id = m.thread_id), " +
                (viewer.sees_every_thread ? std::string("1") : event_stream_participant_sql(viewer, "m.thread_id")) +
                " FROM mailbox m LEFT JOIN message_thread t ON t.thread_id = m.thread_id "
                "WHERE m.thread_id IS NOT NULL AND m.{SEQ} > ?1" +
                event_stream_page(page_rows),
            {after}, [&](Statement& row) {
                EventStreamThreadMessageRow message;
                message.rowid = row.column_int64(0);
                message.thread_id = row.column_text(1);
                message.thread_gone = row.column_is_null(2);
                message.workspace_id = row.column_int64(2);
                message.thread_rowid = row.column_int64(3);
                message.is_first = row.column_int64(4);
                message.visible = row.column_int64(5);
                on_row(message);
            });
        if (!read)
        {
            return std::unexpected(read.error());
        }
        return {};
    }

    std::expected<void, Error> event_stream_participant_rows(
        Database& db, std::int64_t after, std::int64_t through, std::int64_t principal_id, int page_rows,
        const std::function<void(const EventStreamParticipantRow&)>& on_row)
    {
        auto read = event_stream_rows(
            db,
            "SELECT p.{SEQ}, p.thread_id, t.workspace_id, t.{SEQ}, p.added_by FROM message_thread_participant p "
            "JOIN message_thread t ON t.thread_id = p.thread_id "
            "WHERE p.{SEQ} > ?1 AND p.{SEQ} <= ?2 AND p.principal_id = ?3" +
                event_stream_page(page_rows),
            {after, through, principal_id}, [&](Statement& row) {
                on_row(EventStreamParticipantRow{
                    .rowid = row.column_int64(0),
                    .thread_id = row.column_text(1),
                    .workspace_id = row.column_int64(2),
                    .thread_rowid = row.column_int64(3),
                    .added_by = row.column_text(4),
                });
            });
        if (!read)
        {
            return std::unexpected(read.error());
        }
        return {};
    }

    std::expected<void, Error> event_stream_channel_post_rows(
        Database& db, std::int64_t after, std::int64_t through, std::int64_t principal_id, int page_rows,
        const std::function<void(const EventStreamChannelPostRow&)>& on_row)
    {
        auto read = event_stream_rows(
            db,
            "SELECT cp.post_id, cp.channel_id, c.workspace_id, "
            "EXISTS(SELECT 1 FROM channel_mention cm WHERE cm.post_id = cp.post_id AND cm.target_kind = 'principal' "
            "AND cm.target_principal_id = ?3) AND cp.author_principal_id IS NOT ?3 "
            "FROM channel_post cp JOIN channel c ON c.channel_id = cp.channel_id "
            "WHERE cp.post_id > ?1 AND cp.post_id <= ?2" +
                event_stream_page(page_rows),
            {after, through, principal_id}, [&](Statement& row) {
                on_row(EventStreamChannelPostRow{
                    .post_id = row.column_int64(0),
                    .channel_id = row.column_text(1),
                    .workspace_id = row.column_int64(2),
                    .mentions_viewer = row.column_int64(3),
                });
            });
        if (!read)
        {
            return std::unexpected(read.error());
        }
        return {};
    }
} // namespace kaarne::Storage
