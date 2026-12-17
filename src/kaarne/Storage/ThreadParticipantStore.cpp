// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/ThreadParticipantStore.hpp"

#include "kaarne/Storage/Statement.hpp"
#include "kaarne/Storage/ThreadAttachmentStore.hpp"
#include "kaarne/Storage/WorkspaceStore.hpp" // workspace_visible_to (thread_gate_passes)


#include <algorithm>
#include <unordered_set>

namespace kaarne::Storage
{
    namespace
    {
        [[nodiscard]] ThreadParticipantAddedBy added_by_from_text(std::string_view text)
        {
            if (text == "origin")
            {
                return ThreadParticipantAddedBy::Origin;
            }
            if (text == "reply")
            {
                return ThreadParticipantAddedBy::Reply;
            }
            if (text == "mention")
            {
                return ThreadParticipantAddedBy::Mention;
            }
            return ThreadParticipantAddedBy::Backfill; // the CHECK admits nothing else
        }
    } // namespace

    std::string_view thread_participant_added_by_text(ThreadParticipantAddedBy added_by)
    {
        switch (added_by)
        {
            case ThreadParticipantAddedBy::Origin:
                return "origin";
            case ThreadParticipantAddedBy::Reply:
                return "reply";
            case ThreadParticipantAddedBy::Mention:
                return "mention";
            case ThreadParticipantAddedBy::Backfill:
                return "backfill";
        }
        return "backfill";
    }

    std::expected<bool, Error> add_thread_participant(
        Database& db, std::string_view thread_id, std::int64_t principal_id, ThreadParticipantAddedBy added_by,
        std::optional<std::int64_t> added_by_principal_id)
    {
        // ON CONFLICT names the primary key only (not INSERT OR IGNORE, which
        // would also swallow a CHECK failure); FK failures stay Errors.
        auto insert = Statement::create(
            db,
            "INSERT INTO message_thread_participant (thread_id, principal_id, added_by, added_by_principal_id, added_at) "
            "VALUES (?, ?, ?, ?, {NOW_ISO}) ON CONFLICT(thread_id, principal_id) DO NOTHING");
        if (!insert)
        {
            return std::unexpected(insert.error());
        }
        if (auto r = insert->bind(1, thread_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(2, principal_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(3, thread_participant_added_by_text(added_by)); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = added_by_principal_id ? insert->bind(4, *added_by_principal_id) : insert->bind_null(4); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return db.changes() > 0;
    }

    std::expected<std::vector<ThreadParticipantRecord>, Error> list_thread_participants(Database& db, std::string_view thread_id)
    {
        auto select = Statement::create(
            db,
            "SELECT tp.principal_id, p.slug, tp.added_by, tp.added_by_principal_id, tp.added_at FROM message_thread_participant tp "
            "JOIN principal p ON p.principal_id = tp.principal_id WHERE tp.thread_id = ? ORDER BY tp.added_at, tp.principal_id");
        if (!select)
        {
            return std::unexpected(select.error());
        }
        if (auto r = select->bind(1, thread_id); !r)
        {
            return std::unexpected(r.error());
        }
        std::vector<ThreadParticipantRecord> participants;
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
            ThreadParticipantRecord record{
                .principal_id = select->column_int64(0),
                .slug = select->column_text(1),
                .added_by = added_by_from_text(select->column_text(2)),
                .added_by_principal_id = std::nullopt,
                .added_at = select->column_text(4),
            };
            if (!select->column_is_null(3))
            {
                record.added_by_principal_id = select->column_int64(3);
            }
            participants.push_back(std::move(record));
        }
        return participants;
    }

    std::expected<bool, Error> is_thread_participant(Database& db, std::string_view thread_id, std::int64_t principal_id)
    {
        auto select = Statement::create(db, "SELECT 1 FROM message_thread_participant WHERE thread_id = ? AND principal_id = ?");
        if (!select)
        {
            return std::unexpected(select.error());
        }
        if (auto r = select->bind(1, thread_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = select->bind(2, principal_id); !r)
        {
            return std::unexpected(r.error());
        }
        auto row = select->step();
        if (!row)
        {
            return std::unexpected(row.error());
        }
        return *row;
    }

    std::expected<std::vector<std::string>, Error> list_thread_ids_for_participant(
        Database& db, std::int64_t principal_id, const std::optional<std::vector<std::int64_t>>& workspace_ids)
    {
        std::vector<std::string> thread_ids;
        if (workspace_ids && workspace_ids->empty())
        {
            return thread_ids;
        }
        std::string sql = "SELECT t.thread_id FROM message_thread_participant tp JOIN message_thread t ON t.thread_id = tp.thread_id "
                          "WHERE tp.principal_id = ?";
        if (workspace_ids)
        {
            sql += " AND t.workspace_id IN (";
            for (std::size_t i = 0; i < workspace_ids->size(); ++i)
            {
                sql += i == 0 ? "?" : ", ?";
            }
            sql += ")";
        }
        sql += " ORDER BY t.last_activity_at DESC, t.thread_id";
        auto select = Statement::create(db, sql);
        if (!select)
        {
            return std::unexpected(select.error());
        }
        if (auto r = select->bind(1, principal_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (workspace_ids)
        {
            for (std::size_t i = 0; i < workspace_ids->size(); ++i)
            {
                if (auto r = select->bind(static_cast<int>(i) + 2, (*workspace_ids)[i]); !r)
                {
                    return std::unexpected(r.error());
                }
            }
        }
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
            thread_ids.push_back(select->column_text(0));
        }
        return thread_ids;
    }

    std::expected<std::optional<InboxViewerScope>, Error> inbox_viewer_scope(Database& db, std::int64_t principal_id)
    {
        auto select = Statement::create(db, "SELECT is_admin FROM principal WHERE principal_id = ? AND revoked_at IS NULL");
        if (!select)
        {
            return std::unexpected(select.error());
        }
        if (auto r = select->bind(1, principal_id); !r)
        {
            return std::unexpected(r.error());
        }
        auto row = select->step();
        if (!row)
        {
            return std::unexpected(row.error());
        }
        if (!*row)
        {
            return std::optional<InboxViewerScope>{};
        }
        InboxViewerScope scope{.principal_id = principal_id, .is_admin = select->column_int64(0) != 0};
        scope.sees_every_thread = thread_scope_bypassed(scope.is_admin);
        if (!scope.is_admin)
        {
            auto members = Statement::create(db, "SELECT workspace_id FROM workspace_member WHERE principal_id = ? ORDER BY workspace_id");
            if (!members)
            {
                return std::unexpected(members.error());
            }
            if (auto r = members->bind(1, principal_id); !r)
            {
                return std::unexpected(r.error());
            }
            std::vector<std::int64_t> ids;
            for (;;)
            {
                auto member = members->step();
                if (!member)
                {
                    return std::unexpected(member.error());
                }
                if (!*member)
                {
                    break;
                }
                ids.push_back(members->column_int64(0));
            }
            scope.workspace_ids = std::move(ids);
        }
        return std::optional<InboxViewerScope>{std::move(scope)};
    }

    std::expected<std::vector<MessageThreadSummary>, Error> list_visible_thread_summaries(
        Database& db, const InboxViewerScope& viewer, int limit)
    {
        if (limit <= 0)
        {
            return std::vector<MessageThreadSummary>{};
        }
        if (viewer.sees_every_thread)
        {
            return list_threads_for_workspaces(db, viewer.workspace_ids, limit, viewer.principal_id);
        }

        auto mine = list_thread_ids_for_participant(db, viewer.principal_id, viewer.workspace_ids);
        if (!mine)
        {
            return std::unexpected(mine.error());
        }
        if (mine->empty())
        {
            return std::vector<MessageThreadSummary>{};
        }
        const std::unordered_set<std::string> participant_of(mine->begin(), mine->end());
        const std::size_t wanted = std::min(participant_of.size(), static_cast<std::size_t>(limit));

        int scan = std::min(limit, kVisibleThreadScanMax);
        for (;;)
        {
            auto summaries = list_threads_for_workspaces(db, viewer.workspace_ids, scan, viewer.principal_id);
            if (!summaries)
            {
                return std::unexpected(summaries.error());
            }
            const bool exhausted = summaries->size() < static_cast<std::size_t>(scan);
            std::vector<MessageThreadSummary> visible;
            for (auto& summary : *summaries)
            {
                if (visible.size() == static_cast<std::size_t>(limit))
                {
                    break;
                }
                if (participant_of.contains(summary.thread.thread_id))
                {
                    visible.push_back(std::move(summary));
                }
            }
            if (visible.size() >= wanted || exhausted || scan >= kVisibleThreadScanMax)
            {
                return visible;
            }
            scan = scan > kVisibleThreadScanMax / 4 ? kVisibleThreadScanMax : scan * 4;
        }
    }

    std::expected<bool, Error> thread_visible_to(Database& db, std::string_view thread_id, std::int64_t principal_id)
    {
        auto viewer = inbox_viewer_scope(db, principal_id);
        if (!viewer)
        {
            return std::unexpected(viewer.error());
        }
        if (!*viewer)
        {
            return false;
        }
        // One row per existing thread: whether the principal is a
        // participant who is still a member of the thread's workspace.
        auto select = Statement::create(
            db,
            "SELECT EXISTS(SELECT 1 FROM message_thread_participant tp JOIN workspace_member m "
            "ON m.workspace_id = t.workspace_id AND m.principal_id = tp.principal_id "
            "WHERE tp.thread_id = t.thread_id AND tp.principal_id = ?2) FROM message_thread t WHERE t.thread_id = ?1");
        if (!select)
        {
            return std::unexpected(select.error());
        }
        if (auto r = select->bind(1, thread_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = select->bind(2, principal_id); !r)
        {
            return std::unexpected(r.error());
        }
        auto row = select->step();
        if (!row)
        {
            return std::unexpected(row.error());
        }
        if (!*row)
        {
            return false; // unknown thread
        }
        return (*viewer)->sees_every_thread || select->column_int64(0) != 0;
    }

    std::expected<bool, Error> thread_gate_passes(
        Database& db, const MessageThreadRow& thread, std::int64_t principal_id, bool principal_is_admin)
    {
        if (thread_scope_bypassed(principal_is_admin))
        {
            return true;
        }
        auto visible = workspace_visible_to(db, thread.workspace_id, principal_id);
        if (!visible)
        {
            return std::unexpected(visible.error());
        }
        if (!*visible)
        {
            return false;
        }
        return thread_visible_to(db, thread.thread_id, principal_id);
    }

    namespace
    {
        // Joins the caller's open transaction, else opens (and later commits)
        // its own -- the sqlite3_get_autocommit probe update_agent_session and
        // mark_thread_messages_read use.
        [[nodiscard]] std::expected<std::optional<Transaction>, Error> begin_or_join(Database& db)
        {
            if (db.in_transaction())
            {
                return std::optional<Transaction>{};
            }
            auto begun = Transaction::begin(db);
            if (!begun)
            {
                return std::unexpected(begun.error());
            }
            return std::optional<Transaction>{std::move(*begun)};
        }

        // 'origin' / 'backfill' -> 'reply' for a participant who now actively
        // takes part; any other row is left alone.
        [[nodiscard]] std::expected<void, Error> upgrade_to_reply(Database& db, std::string_view thread_id, std::int64_t principal_id)
        {
            auto update = Statement::create(
                db,
                "UPDATE message_thread_participant SET added_by = 'reply' WHERE thread_id = ? AND principal_id = ? "
                "AND added_by IN ('origin', 'backfill')");
            if (!update)
            {
                return std::unexpected(update.error());
            }
            if (auto r = update->bind(1, thread_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = update->bind(2, principal_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = update->step(); !r)
            {
                return std::unexpected(r.error());
            }
            return {};
        }
    } // namespace

    std::expected<std::size_t, Error> seed_thread_participants(Database& db, std::string_view thread_id, const ThreadSeedOrigin& origin)
    {
        auto transaction = begin_or_join(db);
        if (!transaction)
        {
            return std::unexpected(transaction.error());
        }

        // Every non-revoked admin (the v102 backfill's own set), then the
        // launching device's owner. add_thread_participant does the
        // idempotent insert and surfaces an FK failure for an unknown thread.
        std::vector<std::int64_t> principal_ids;
        {
            auto admins = Statement::create(
                db, "SELECT principal_id FROM principal WHERE is_admin = 1 AND revoked_at IS NULL ORDER BY principal_id");
            if (!admins)
            {
                return std::unexpected(admins.error());
            }
            for (;;)
            {
                auto row = admins->step();
                if (!row)
                {
                    return std::unexpected(row.error());
                }
                if (!*row)
                {
                    break;
                }
                principal_ids.push_back(admins->column_int64(0));
            }
        }
        if (!origin.origin_session_id.empty())
        {
            auto owner = Statement::create(
                db,
                "SELECT d.principal_id FROM agent_session s JOIN device_token d ON d.device_id = s.launched_device_id "
                "JOIN principal p ON p.principal_id = d.principal_id "
                "WHERE s.session_id = ? AND d.revoked_at IS NULL AND p.revoked_at IS NULL");
            if (!owner)
            {
                return std::unexpected(owner.error());
            }
            if (auto r = owner->bind(1, std::string_view(origin.origin_session_id)); !r)
            {
                return std::unexpected(r.error());
            }
            auto row = owner->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (*row)
            {
                principal_ids.push_back(owner->column_int64(0));
            }
        }
        std::size_t added = 0;
        for (const auto principal_id : principal_ids)
        {
            auto inserted = add_thread_participant(db, thread_id, principal_id, ThreadParticipantAddedBy::Origin);
            if (!inserted)
            {
                return std::unexpected(inserted.error());
            }
            if (*inserted)
            {
                ++added;
            }
        }

        if (*transaction)
        {
            if (auto committed = (*transaction)->commit(); !committed)
            {
                return std::unexpected(committed.error());
            }
        }
        return added;
    }

    std::expected<std::optional<std::string>, Error> post_thread_reply_with_participants(
        Database& db, std::string_view thread_id, std::string_view text, const std::optional<MessageAuthor>& author,
        std::int64_t replier_principal_id, const std::vector<std::int64_t>& mentioned_principal_ids,
        const std::vector<ChannelAttachmentInput>& attachments)
    {
        // The principals whose rows this call may change, replier first (so a
        // self-mention keeps 'reply'), each once.
        std::vector<std::int64_t> touched{replier_principal_id};
        for (const auto id : mentioned_principal_ids)
        {
            if (std::find(touched.begin(), touched.end(), id) == touched.end())
            {
                touched.push_back(id);
            }
        }

        // ONE BEGIN IMMEDIATE ... COMMIT around the reply row and every
        // participant row. post_thread_message joins it (it sees an open
        // transaction), and any early return below drops `transaction`, whose
        // destructor ROLLS BACK: a failed reply write leaves no participant, a
        // failed participant write leaves no reply, a crash leaves neither.
        auto transaction = Transaction::begin(db);
        if (!transaction)
        {
            return std::unexpected(transaction.error());
        }
        {
            auto exists = Statement::create(db, "SELECT 1 FROM message_thread WHERE thread_id = ?");
            if (!exists)
            {
                return std::unexpected(exists.error());
            }
            if (auto r = exists->bind(1, thread_id); !r)
            {
                return std::unexpected(r.error());
            }
            auto row = exists->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                return std::optional<std::string>{}; // no such thread -- nothing written
            }
        }
        if (auto added = add_thread_participant(db, thread_id, replier_principal_id, ThreadParticipantAddedBy::Reply); !added)
        {
            return std::unexpected(added.error());
        }
        if (auto upgraded = upgrade_to_reply(db, thread_id, replier_principal_id); !upgraded)
        {
            return std::unexpected(upgraded.error());
        }
        auto posted = post_thread_message(db, thread_id, kMessageDirectionUserToAgent, text, 0, author);
        if (!posted)
        {
            return std::unexpected(posted.error());
        }
        if (!posted->has_value())
        {
            return posted; // no such thread -- the rollback leaves nothing behind
        }
        // The reply's files, in the SAME
        // transaction -- a failure rolls the reply row back with them.
        if (auto stored = insert_thread_attachments(db, **posted, attachments); !stored)
        {
            return std::unexpected(stored.error());
        }
        for (const auto id : touched)
        {
            if (id == replier_principal_id)
            {
                continue;
            }
            if (auto added = add_thread_participant(db, thread_id, id, ThreadParticipantAddedBy::Mention, replier_principal_id); !added)
            {
                return std::unexpected(added.error());
            }
        }
        if (auto committed = transaction->commit(); !committed)
        {
            return std::unexpected(committed.error());
        }
        return posted;
    }

    std::expected<CreatedThread, Error> create_user_thread(
        Database& db, std::int64_t workspace_id, std::string_view target_session_id, std::string_view text, const MessageAuthor& author,
        const std::vector<std::int64_t>& mentioned_principal_ids, const std::vector<ChannelAttachmentInput>& attachments)
    {
        // ONE BEGIN IMMEDIATE ... COMMIT: every call below joins it, and any
        // early return drops `transaction`, whose destructor rolls back.
        auto transaction = Transaction::begin(db);
        if (!transaction)
        {
            return std::unexpected(transaction.error());
        }
        auto created = create_message_thread_from_user(db, workspace_id, target_session_id, text, author);
        if (!created)
        {
            return std::unexpected(created.error());
        }
        // The first row's files, same transaction.
        if (auto stored = insert_thread_attachments(db, created->message_id, attachments); !stored)
        {
            return std::unexpected(stored.error());
        }
        if (auto added = add_thread_participant(db, created->thread_id, author.principal_id, ThreadParticipantAddedBy::Reply); !added)
        {
            return std::unexpected(added.error());
        }
        for (const auto id : mentioned_principal_ids)
        {
            if (id == author.principal_id)
            {
                continue; // a self-mention keeps 'reply'
            }
            if (auto added = add_thread_participant(db, created->thread_id, id, ThreadParticipantAddedBy::Mention, author.principal_id); !added)
            {
                return std::unexpected(added.error());
            }
        }
        // After the sender and the invites on purpose: the seed keeps an
        // existing row, so the sender stays 'reply' and an invited admin stays
        // 'mention' (the same order the session tool uses).
        if (auto seeded = seed_thread_participants(db, created->thread_id, ThreadSeedOrigin{.origin_session_id = std::string(target_session_id)});
            !seeded)
        {
            return std::unexpected(seeded.error());
        }
        if (auto committed = transaction->commit(); !committed)
        {
            return std::unexpected(committed.error());
        }
        return created;
    }
} // namespace kaarne::Storage
