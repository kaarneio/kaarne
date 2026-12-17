// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/ChannelStore.hpp"

#include "kaarne/Hash.hpp"
#include "kaarne/Storage/BlobStore.hpp"
#include "kaarne/Storage/MessageThreadStore.hpp"
#include "kaarne/Storage/Statement.hpp"
#include "kaarne/Storage/ThreadParticipantStore.hpp"
#include "kaarne/Storage/WorkspaceStore.hpp"


#include <algorithm>
#include <charconv>
#include <unordered_map>
#include <unordered_set>
#include <variant>

namespace kaarne::Storage
{
    namespace
    {
        constexpr std::string_view kChannelColumns =
            "channel_id, workspace_id, name, COALESCE(topic, ''), created_by_principal_id, created_at, COALESCE(archived_at, '')";

        [[nodiscard]] ChannelRecord read_channel(const Statement& stmt)
        {
            ChannelRecord record{
                .channel_id = stmt.column_text(0),
                .workspace_id = stmt.column_int64(1),
                .name = stmt.column_text(2),
                .topic = stmt.column_text(3),
                .created_by_principal_id = std::nullopt,
                .created_at = stmt.column_text(5),
                .archived_at = stmt.column_text(6),
            };
            if (!stmt.column_is_null(4))
            {
                record.created_by_principal_id = stmt.column_int64(4);
            }
            return record;
        }

        [[nodiscard]] std::string_view kind_text(ChannelMemberKind kind)
        {
            return kind == ChannelMemberKind::Principal ? "principal" : "session";
        }

        [[nodiscard]] std::string_view notify_text(ChannelNotify notify)
        {
            return notify == ChannelNotify::All ? "all" : "mentions";
        }

        // "mention row m (joined to its post p) is an
        // UNDELIVERED mention of the session lineage `lineage` in channel
        // `channel`" (both SQL parameter names, e.g. "?1"/"?3") -- recorded
        // with delivery 'none' (the lineage was not a member), on a live post
        // that no iteration of the lineage wrote itself (a self-mention is
        // 'none' on purpose, never an invitation). NULL-free: a session post
        // always has author_session_id (the schema's CHECK).
        [[nodiscard]] std::string undelivered_session_mention(std::string_view channel, std::string_view lineage)
        {
            const std::string c(channel);
            const std::string l(lineage);
            return "p.channel_id = " + c + " AND m.target_kind = 'session' AND m.target_ref = " + l +
                " AND m.delivery = 'none' AND p.deleted_at IS NULL AND NOT (p.author_kind = 'session' AND (p.author_session_id = " + l +
                " OR p.author_session_id IN (SELECT s.session_id FROM agent_session s WHERE s.lineage_id = " + l + ")))";
        }

        [[nodiscard]] std::expected<std::optional<ChannelRecord>, Error> select_one_channel(Statement& stmt)
        {
            auto row = stmt.step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                return std::optional<ChannelRecord>{};
            }
            return std::optional<ChannelRecord>{read_channel(stmt)};
        }

        // The principal_id a principal member ref names: the canonical
        // decimal text of a positive id, nothing else (so the schema's
        // member_ref = CAST(principal_id AS TEXT) CHECK always holds).
        [[nodiscard]] std::optional<std::int64_t> parse_principal_ref(std::string_view ref)
        {
            std::int64_t value = 0;
            const auto parsed = std::from_chars(ref.data(), ref.data() + ref.size(), value);
            if (parsed.ec != std::errc{} || parsed.ptr != ref.data() + ref.size() || value <= 0 || std::to_string(value) != ref)
            {
                return std::nullopt;
            }
            return value;
        }

        [[nodiscard]] std::expected<bool, Error> exists(Database& db, std::string_view sql, std::int64_t id)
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
    } // namespace

    bool is_valid_channel_name(std::string_view name)
    {
        return name.size() <= kChannelNameMaxLength && is_valid_slug(name);
    }

    std::expected<CreateChannelResult, Error> create_channel(
        Database& db, std::int64_t workspace_id, std::string_view name, std::string_view topic,
        std::optional<std::int64_t> created_by_principal_id)
    {
        if (!is_valid_channel_name(name))
        {
            return CreateChannelResult{.status = CreateChannelStatus::InvalidName, .channel = std::nullopt};
        }
        // ON CONFLICT names only UNIQUE(workspace_id, name): a duplicate name
        // returns no row; every other failure (FK, CHECK) stays an Error.
        auto insert = Statement::create(
            db,
            std::string("INSERT INTO channel (workspace_id, name, topic, created_by_principal_id) VALUES (?, ?, ?, ?) "
                        "ON CONFLICT(workspace_id, name) DO NOTHING RETURNING ") +
                std::string(kChannelColumns));
        if (!insert)
        {
            return std::unexpected(insert.error());
        }
        if (auto r = insert->bind(1, workspace_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(2, name); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = topic.empty() ? insert->bind_null(3) : insert->bind(3, topic); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = created_by_principal_id ? insert->bind(4, *created_by_principal_id) : insert->bind_null(4); !r)
        {
            return std::unexpected(r.error());
        }
        auto created = select_one_channel(*insert);
        if (!created)
        {
            return std::unexpected(created.error());
        }
        if (!*created)
        {
            return CreateChannelResult{.status = CreateChannelStatus::NameTaken, .channel = std::nullopt};
        }
        // Step to SQLITE_DONE so the INSERT is complete before the statement
        // is finalized.
        if (auto done = insert->step(); !done)
        {
            return std::unexpected(done.error());
        }
        return CreateChannelResult{.status = CreateChannelStatus::Created, .channel = std::move(*created)};
    }

    std::expected<std::optional<ChannelRecord>, Error> find_channel(Database& db, std::string_view channel_id)
    {
        auto select = Statement::create(db, std::string("SELECT ") + std::string(kChannelColumns) + " FROM channel WHERE channel_id = ?");
        if (!select)
        {
            return std::unexpected(select.error());
        }
        if (auto r = select->bind(1, channel_id); !r)
        {
            return std::unexpected(r.error());
        }
        return select_one_channel(*select);
    }

    std::expected<std::optional<ChannelRecord>, Error> find_channel_by_name(Database& db, std::int64_t workspace_id, std::string_view name)
    {
        auto select = Statement::create(
            db, std::string("SELECT ") + std::string(kChannelColumns) + " FROM channel WHERE workspace_id = ? AND name = ?");
        if (!select)
        {
            return std::unexpected(select.error());
        }
        if (auto r = select->bind(1, workspace_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = select->bind(2, name); !r)
        {
            return std::unexpected(r.error());
        }
        return select_one_channel(*select);
    }

    std::expected<std::vector<ChannelRecord>, Error> list_channels(
        Database& db, const std::optional<std::vector<std::int64_t>>& workspace_ids, bool include_archived)
    {
        std::vector<ChannelRecord> channels;
        if (workspace_ids && workspace_ids->empty())
        {
            return channels;
        }
        std::string sql = std::string("SELECT ") + std::string(kChannelColumns) + " FROM channel WHERE 1 = 1";
        if (workspace_ids)
        {
            sql += " AND workspace_id IN (";
            for (std::size_t i = 0; i < workspace_ids->size(); ++i)
            {
                sql += i == 0 ? "?" : ", ?";
            }
            sql += ")";
        }
        if (!include_archived)
        {
            sql += " AND archived_at IS NULL";
        }
        sql += " ORDER BY workspace_id, name";
        auto select = Statement::create(db, sql);
        if (!select)
        {
            return std::unexpected(select.error());
        }
        if (workspace_ids)
        {
            for (std::size_t i = 0; i < workspace_ids->size(); ++i)
            {
                if (auto r = select->bind(static_cast<int>(i) + 1, (*workspace_ids)[i]); !r)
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
            channels.push_back(read_channel(*select));
        }
        return channels;
    }

    std::expected<bool, Error> archive_channel(Database& db, std::string_view channel_id)
    {
        auto update = Statement::create(
            db, "UPDATE channel SET archived_at = {NOW_ISO} WHERE channel_id = ? AND archived_at IS NULL");
        if (!update)
        {
            return std::unexpected(update.error());
        }
        if (auto r = update->bind(1, channel_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = update->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return db.changes() > 0;
    }

    std::expected<bool, Error> set_channel_topic(Database& db, std::string_view channel_id, std::string_view topic)
    {
        auto update = Statement::create(db, "UPDATE channel SET topic = ? WHERE channel_id = ?");
        if (!update)
        {
            return std::unexpected(update.error());
        }
        if (auto r = topic.empty() ? update->bind_null(1) : update->bind(1, topic); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = update->bind(2, channel_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = update->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return db.changes() > 0;
    }

    std::string_view channel_member_added_by_text(ChannelMemberAddedBy added_by)
    {
        switch (added_by)
        {
            case ChannelMemberAddedBy::Join:
                return "join";
            case ChannelMemberAddedBy::Added:
                return "added";
            case ChannelMemberAddedBy::Mention:
                return "mention";
        }
        return "join";
    }

    ChannelMemberKey principal_member_key(std::int64_t principal_id)
    {
        return ChannelMemberKey{.kind = ChannelMemberKind::Principal, .ref = std::to_string(principal_id)};
    }

    std::expected<std::optional<ChannelMemberKey>, Error> session_member_key(Database& db, std::string_view session_id)
    {
        auto select = Statement::create(db, "SELECT COALESCE(lineage_id, session_id) FROM agent_session WHERE session_id = ?");
        if (!select)
        {
            return std::unexpected(select.error());
        }
        if (auto r = select->bind(1, session_id); !r)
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
            return std::optional<ChannelMemberKey>{};
        }
        return std::optional<ChannelMemberKey>{ChannelMemberKey{.kind = ChannelMemberKind::Session, .ref = select->column_text(0)}};
    }

    std::expected<bool, Error> join_channel(
        Database& db, std::string_view channel_id, const ChannelMemberKey& member, ChannelNotify notify, ChannelMemberAddedBy added_by)
    {
        auto channel = find_channel(db, channel_id);
        if (!channel)
        {
            return std::unexpected(channel.error());
        }
        if (!*channel)
        {
            return std::unexpected(Error{.code = 0, .message = "join_channel: unknown channel " + std::string(channel_id)});
        }
        if (!(*channel)->archived_at.empty())
        {
            return std::unexpected(Error{.code = 0, .message = "join_channel: channel #" + (*channel)->name + " is archived"});
        }

        std::optional<std::int64_t> principal_id;
        if (member.kind == ChannelMemberKind::Principal)
        {
            principal_id = parse_principal_ref(member.ref);
            if (!principal_id)
            {
                return std::unexpected(Error{.code = 0, .message = "join_channel: malformed principal member ref \"" + member.ref + "\""});
            }
            auto known = exists(db, "SELECT 1 FROM principal WHERE principal_id = ?", *principal_id);
            if (!known)
            {
                return std::unexpected(known.error());
            }
            if (!*known)
            {
                return std::unexpected(Error{.code = 0, .message = "join_channel: unknown principal " + member.ref});
            }
        }
        else if (member.ref.empty())
        {
            return std::unexpected(Error{.code = 0, .message = "join_channel: empty session member ref"});
        }

        // The cursor and the 'none' -> 'no_live_session' flip
        // below land together or not at all.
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

        // A new member's cursor starts at the channel's
        // newest post (?1 is the channel), so the history is not unread for
        // it. A SESSION member (?2) with undelivered mentions
        // in the channel (undelivered_session_mention, ?3 = its lineage) starts
        // just before the earliest of them instead, so the mention that
        // invited it stays unread.
        auto insert = Statement::create(
            db,
            "INSERT INTO channel_member (channel_id, member_kind, member_ref, principal_id, notify, last_read_post_id, added_by) "
            "VALUES (?1, ?2, ?3, ?4, ?5, MIN((SELECT COALESCE(MAX(post_id), 0) FROM channel_post WHERE channel_id = ?1), "
            "COALESCE((SELECT MIN(m.post_id) - 1 FROM channel_mention m JOIN channel_post p ON p.post_id = m.post_id "
            "WHERE ?2 = 'session' AND " + undelivered_session_mention("?1", "?3") + "), "
            "(SELECT COALESCE(MAX(post_id), 0) FROM channel_post WHERE channel_id = ?1))), ?6) "
            "ON CONFLICT(channel_id, member_kind, member_ref) DO NOTHING");
        if (!insert)
        {
            return std::unexpected(insert.error());
        }
        if (auto r = insert->bind(1, channel_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(2, kind_text(member.kind)); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(3, member.ref); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = principal_id ? insert->bind(4, *principal_id) : insert->bind_null(4); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(5, notify_text(notify)); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(6, channel_member_added_by_text(added_by)); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->step(); !r)
        {
            return std::unexpected(r.error());
        }
        const bool joined = db.changes() > 0;
        if (joined && member.kind == ChannelMemberKind::Session)
        {
            // The undelivered rows are member targets now, not yet handed to
            // a live session -- what append_channel_post writes for a member.
            auto flip = Statement::create(
                db,
                "UPDATE channel_mention SET delivery = 'no_live_session' WHERE post_id IN (SELECT m.post_id FROM channel_mention m "
                "JOIN channel_post p ON p.post_id = m.post_id WHERE " + undelivered_session_mention("?1", "?2") +
                    ") AND target_kind = 'session' AND target_ref = ?2");
            if (!flip)
            {
                return std::unexpected(flip.error());
            }
            if (auto r = flip->bind(1, channel_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = flip->bind(2, member.ref); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = flip->step(); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (own_transaction)
        {
            if (auto r = own_transaction->commit(); !r)
            {
                return std::unexpected(r.error());
            }
        }
        return joined;
    }

    std::expected<bool, Error> leave_channel(Database& db, std::string_view channel_id, const ChannelMemberKey& member)
    {
        auto remove = Statement::create(db, "DELETE FROM channel_member WHERE channel_id = ? AND member_kind = ? AND member_ref = ?");
        if (!remove)
        {
            return std::unexpected(remove.error());
        }
        if (auto r = remove->bind(1, channel_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = remove->bind(2, kind_text(member.kind)); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = remove->bind(3, member.ref); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = remove->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return db.changes() > 0;
    }

    std::expected<std::vector<ChannelMemberRecord>, Error> list_channel_members(Database& db, std::string_view channel_id)
    {
        auto select = Statement::create(
            db,
            "SELECT member_kind, member_ref, notify, last_read_post_id, joined_at, COALESCE(added_by, '') FROM channel_member "
            "WHERE channel_id = ? "
            "ORDER BY joined_at, member_kind, member_ref");
        if (!select)
        {
            return std::unexpected(select.error());
        }
        if (auto r = select->bind(1, channel_id); !r)
        {
            return std::unexpected(r.error());
        }
        std::vector<ChannelMemberRecord> members;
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
            members.push_back(ChannelMemberRecord{
                .member = ChannelMemberKey{
                    .kind = select->column_text(0) == "principal" ? ChannelMemberKind::Principal : ChannelMemberKind::Session,
                    .ref = select->column_text(1)},
                .notify = select->column_text(2) == "all" ? ChannelNotify::All : ChannelNotify::Mentions,
                .last_read_post_id = select->column_int64(3),
                .joined_at = select->column_text(4),
                .added_by = select->column_text(5),
            });
        }
        return members;
    }


    namespace
    {
        using SqlArg = std::variant<std::monostate, std::int64_t, std::string>;

        // Prepares `sql` and binds `args` positionally (?1, ?2, ...; a
        // monostate binds NULL).
        [[nodiscard]] std::expected<Statement, Error> prepared(Database& db, std::string_view sql, const std::vector<SqlArg>& args)
        {
            auto stmt = Statement::create(db, sql);
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            for (std::size_t i = 0; i < args.size(); ++i)
            {
                const int index = static_cast<int>(i) + 1;
                std::expected<void, Error> bound;
                if (const auto* number = std::get_if<std::int64_t>(&args[i]))
                {
                    bound = stmt->bind(index, *number);
                }
                else if (const auto* text = std::get_if<std::string>(&args[i]))
                {
                    bound = stmt->bind(index, std::string_view(*text));
                }
                else
                {
                    bound = stmt->bind_null(index);
                }
                if (!bound)
                {
                    return std::unexpected(bound.error());
                }
            }
            return std::move(*stmt);
        }

        // Steps `stmt` to the end, calling on_row for every row.
        template <typename OnRow>
        [[nodiscard]] std::expected<void, Error> each_row(Statement& stmt, const OnRow& on_row)
        {
            for (;;)
            {
                auto row = stmt.step();
                if (!row)
                {
                    return std::unexpected(row.error());
                }
                if (!*row)
                {
                    return {};
                }
                on_row(stmt);
            }
        }

        // Runs a statement that returns at most one row of interest; true =
        // a row came back.
        [[nodiscard]] std::expected<bool, Error> has_row(Database& db, std::string_view sql, const std::vector<SqlArg>& args)
        {
            auto stmt = prepared(db, sql, args);
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            return stmt->step();
        }

        [[nodiscard]] std::expected<void, Error> run(Database& db, std::string_view sql, const std::vector<SqlArg>& args)
        {
            auto stmt = prepared(db, sql, args);
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            return each_row(*stmt, [](const Statement&) {});
        }

        // "?N, ?N+1, ..." for `count` placeholders starting at `first`.
        [[nodiscard]] std::string placeholders(std::size_t first, std::size_t count)
        {
            std::string out;
            for (std::size_t i = 0; i < count; ++i)
            {
                out += (i == 0 ? "?" : ", ?") + std::to_string(first + i);
            }
            return out;
        }

        [[nodiscard]] ChannelMemberKind member_kind_from_text(std::string_view text)
        {
            return text == "principal" ? ChannelMemberKind::Principal : ChannelMemberKind::Session;
        }

        [[nodiscard]] ChannelMentionDelivery delivery_from_text(std::string_view text)
        {
            if (text == "queued")
            {
                return ChannelMentionDelivery::Queued;
            }
            if (text == "no_live_session")
            {
                return ChannelMentionDelivery::NoLiveSession;
            }
            return ChannelMentionDelivery::None; // the CHECK admits nothing else
        }

        // The member arguments every count query binds as ?1 kind, ?2 ref,
        // ?3 the principal_id of a principal member (NULL for a session).
        [[nodiscard]] std::vector<SqlArg> member_args(const ChannelMemberKey& member)
        {
            SqlArg principal_id;
            if (member.kind == ChannelMemberKind::Principal)
            {
                if (auto id = parse_principal_ref(member.ref))
                {
                    principal_id = *id;
                }
            }
            return {std::string(kind_text(member.kind)), member.ref, principal_id};
        }

        // "Post p was written by the member bound as ?1/?2/?3": a principal
        // member's own posts, or any iteration of a session member's lineage
        // (?2 is the lineage id; the root of a never-rotated lineage has
        // lineage_id NULL, hence the direct comparison too). Every term is
        // NULL-free so NOT (...) never drops a row by accident.
        constexpr std::string_view kOwnPost =
            "((p.author_kind = 'principal' AND ?3 IS NOT NULL AND p.author_principal_id IS ?3) "
            "OR (?1 = 'session' AND p.author_kind = 'session' AND (p.author_session_id = ?2 "
            "OR p.author_session_id IN (SELECT s.session_id FROM agent_session s WHERE s.lineage_id = ?2))))";

        constexpr std::string_view kPostColumns =
            "p.post_id, p.channel_id, p.author_kind, p.author_principal_id, COALESCE(p.author_session_id, ''), "
            "COALESCE(p.author_role, ''), COALESCE(p.author_title, ''), COALESCE(p.author_device_id, ''), p.body, "
            "p.reply_to_post_id, p.created_at, COALESCE(p.deleted_at, '')";

        [[nodiscard]] ChannelPostRecord read_post(const Statement& stmt)
        {
            ChannelPostRecord post{
                .post_id = stmt.column_int64(0),
                .channel_id = stmt.column_text(1),
                .author_kind = member_kind_from_text(stmt.column_text(2)),
                .author_principal_id = std::nullopt,
                .author_session_id = stmt.column_text(4),
                .author_role = stmt.column_text(5),
                .author_title = stmt.column_text(6),
                .author_device_id = stmt.column_text(7),
                .body = stmt.column_text(8),
                .reply_to_post_id = std::nullopt,
                .created_at = stmt.column_text(10),
                .deleted_at = stmt.column_text(11),
                .mentions = {},
            };
            if (!stmt.column_is_null(3))
            {
                post.author_principal_id = stmt.column_int64(3);
            }
            if (!stmt.column_is_null(9))
            {
                post.reply_to_post_id = stmt.column_int64(9);
            }
            return post;
        }

        // Fills every post's `mentions` with one IN (...) query.
        [[nodiscard]] std::expected<void, Error> attach_mentions(Database& db, std::vector<ChannelPostRecord>& posts)
        {
            if (posts.empty())
            {
                return {};
            }
            std::vector<SqlArg> args;
            std::unordered_map<std::int64_t, std::size_t> index_of;
            for (std::size_t i = 0; i < posts.size(); ++i)
            {
                args.emplace_back(posts[i].post_id);
                index_of[posts[i].post_id] = i;
            }
            auto select = prepared(
                db,
                "SELECT post_id, target_kind, target_ref, delivery FROM channel_mention WHERE post_id IN (" + placeholders(1, posts.size()) +
                    ") ORDER BY post_id, target_kind, target_ref",
                args);
            if (!select)
            {
                return std::unexpected(select.error());
            }
            return each_row(*select, [&](const Statement& row) {
                posts[index_of.at(row.column_int64(0))].mentions.push_back(ChannelMentionRecord{
                    .target = ChannelMemberKey{.kind = member_kind_from_text(row.column_text(1)), .ref = row.column_text(2)},
                    .delivery = delivery_from_text(row.column_text(3)),
                });
            });
        }

        // Fills every LIVE post's `attachments` (a tombstone carries none)
        // with one IN (...) query; `index` is the position in attachment_id
        // order, the `:n` of the download route.
        [[nodiscard]] std::expected<void, Error> attach_attachments(Database& db, std::vector<ChannelPostRecord>& posts)
        {
            std::vector<SqlArg> args;
            std::unordered_map<std::int64_t, std::size_t> index_of;
            for (std::size_t i = 0; i < posts.size(); ++i)
            {
                if (!posts[i].deleted_at.empty())
                {
                    continue;
                }
                args.emplace_back(posts[i].post_id);
                index_of[posts[i].post_id] = i;
            }
            if (args.empty())
            {
                return {};
            }
            auto select = prepared(
                db,
                "SELECT attachment_id, post_id, blob_id, name, media_type, bytes FROM channel_attachment WHERE post_id IN (" +
                    placeholders(1, args.size()) + ") ORDER BY post_id, attachment_id",
                args);
            if (!select)
            {
                return std::unexpected(select.error());
            }
            return each_row(*select, [&](const Statement& row) {
                auto& list = posts[index_of.at(row.column_int64(1))].attachments;
                list.push_back(ChannelAttachmentRecord{
                    .attachment_id = row.column_int64(0),
                    .post_id = row.column_int64(1),
                    .index = static_cast<int>(list.size()),
                    .blob_id = row.column_text(2),
                    .name = row.column_text(3),
                    .media_type = row.column_text(4),
                    .bytes = row.column_int64(5),
                });
            });
        }

        // Display name as stored: control characters and path separators
        // dropped, 255 bytes at most (not splitting a UTF-8 sequence); empty
        // after that = "attachment-<n>".
        [[nodiscard]] std::string sanitize_attachment_name(std::string_view name, int ordinal)
        {
            std::string clean;
            for (const char c : name)
            {
                const auto u = static_cast<unsigned char>(c);
                if (u < 0x20 || u == 0x7F || c == '/' || c == '\\')
                {
                    continue;
                }
                clean += c;
            }
            if (clean.size() > 255)
            {
                std::size_t cut = 255;
                while (cut > 0 && (static_cast<unsigned char>(clean[cut]) & 0xC0) == 0x80)
                {
                    --cut;
                }
                clean.resize(cut);
            }
            if (clean.find_first_not_of(' ') == std::string::npos)
            {
                return "attachment-" + std::to_string(ordinal);
            }
            return clean;
        }

        // unread / mention_unread for `member` over `channel_ids`, two
        // grouped queries (channel_post_channel_idx and
        // channel_mention_target_idx), never one query per channel. A
        // channel the member did not join gets no entry.
        [[nodiscard]] std::expected<std::unordered_map<std::string, ChannelUnreadCounts>, Error> counts_for_channels(
            Database& db, const ChannelMemberKey& member, const std::vector<std::string>& channel_ids)
        {
            std::unordered_map<std::string, ChannelUnreadCounts> counts;
            if (channel_ids.empty())
            {
                return counts;
            }
            auto args = member_args(member);
            for (const auto& id : channel_ids)
            {
                args.emplace_back(id);
            }
            const std::string in_list = placeholders(4, channel_ids.size());

            auto unread = prepared(
                db,
                "SELECT p.channel_id, COUNT(*) FROM channel_member cm JOIN channel_post p "
                "ON p.channel_id = cm.channel_id AND p.post_id > cm.last_read_post_id "
                "WHERE cm.member_kind = ?1 AND cm.member_ref = ?2 AND cm.channel_id IN (" + in_list + ") "
                "AND p.deleted_at IS NULL AND NOT " + std::string(kOwnPost) + " GROUP BY p.channel_id",
                args);
            if (!unread)
            {
                return std::unexpected(unread.error());
            }
            if (auto r = each_row(*unread, [&](const Statement& row) { counts[row.column_text(0)].unread = row.column_int64(1); }); !r)
            {
                return std::unexpected(r.error());
            }

            auto mentions = prepared(
                db,
                "SELECT p.channel_id, COUNT(*) FROM channel_mention m JOIN channel_post p ON p.post_id = m.post_id "
                "JOIN channel_member cm ON cm.channel_id = p.channel_id AND cm.member_kind = m.target_kind AND cm.member_ref = m.target_ref "
                "WHERE m.target_kind = ?1 AND m.target_ref = ?2 AND p.channel_id IN (" + in_list + ") "
                "AND m.post_id > cm.last_read_post_id AND p.deleted_at IS NULL AND NOT " + std::string(kOwnPost) +
                    " GROUP BY p.channel_id",
                args);
            if (!mentions)
            {
                return std::unexpected(mentions.error());
            }
            if (auto r = each_row(*mentions, [&](const Statement& row) { counts[row.column_text(0)].mention_unread = row.column_int64(1); });
                !r)
            {
                return std::unexpected(r.error());
            }
            return counts;
        }

        [[nodiscard]] bool is_blank(std::string_view text)
        {
            return std::all_of(text.begin(), text.end(), [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; });
        }

        // Whitespace runs folded to one space, trimmed, cut to
        // kInboxPreviewMaxBytes without splitting a UTF-8 sequence.
        [[nodiscard]] std::string preview_of(std::string_view text)
        {
            std::string folded;
            bool pending_space = false;
            for (const char c : text)
            {
                if (c == ' ' || c == '\t' || c == '\r' || c == '\n')
                {
                    pending_space = !folded.empty();
                    continue;
                }
                if (pending_space)
                {
                    folded += ' ';
                    pending_space = false;
                }
                folded += c;
            }
            if (folded.size() <= kInboxPreviewMaxBytes)
            {
                return folded;
            }
            std::size_t cut = kInboxPreviewMaxBytes;
            while (cut > 0 && (static_cast<unsigned char>(folded[cut]) & 0xC0) == 0x80)
            {
                --cut;
            }
            folded.resize(cut);
            while (!folded.empty() && folded.back() == ' ')
            {
                folded.pop_back();
            }
            return folded;
        }

        // message_thread.*_at is written by datetime('now') ('YYYY-MM-DD
        // HH:MM:SS', MessageThreadStore.cpp), channel times are
        // '%Y-%m-%dT%H:%M:%fZ': compared as text the two shapes misorder (' '
        // sorts before 'T', so any thread looked older than any channel post
        // of the same day). An item's last_activity_at is always the ISO
        // shape; anything else passes through unchanged. Projection only.
        [[nodiscard]] std::string iso_timestamp(std::string_view time)
        {
            if (time.size() == 19 && time[10] == ' ')
            {
                return std::string(time.substr(0, 10)) + "T" + std::string(time.substr(11)) + ".000Z";
            }
            return std::string(time);
        }
    } // namespace

    std::string_view channel_mention_delivery_text(ChannelMentionDelivery delivery)
    {
        switch (delivery)
        {
            case ChannelMentionDelivery::Queued:
                return "queued";
            case ChannelMentionDelivery::NoLiveSession:
                return "no_live_session";
            case ChannelMentionDelivery::None:
                return "none";
        }
        return "none";
    }

    std::expected<std::optional<ChannelPostRecord>, Error> find_channel_post(Database& db, std::int64_t post_id)
    {
        auto select = prepared(db, std::string("SELECT ") + std::string(kPostColumns) + " FROM channel_post p WHERE p.post_id = ?1", {post_id});
        if (!select)
        {
            return std::unexpected(select.error());
        }
        std::vector<ChannelPostRecord> posts;
        if (auto r = each_row(*select, [&](const Statement& row) { posts.push_back(read_post(row)); }); !r)
        {
            return std::unexpected(r.error());
        }
        if (posts.empty())
        {
            return std::optional<ChannelPostRecord>{};
        }
        if (auto r = attach_mentions(db, posts); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = attach_attachments(db, posts); !r)
        {
            return std::unexpected(r.error());
        }
        return std::optional<ChannelPostRecord>{std::move(posts.front())};
    }

    bool valid_channel_client_post_id(std::string_view id)
    {
        if (id.empty() || id.size() > kChannelClientPostIdMaxBytes)
        {
            return false;
        }
        for (const char c : id)
        {
            const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_';
            if (!ok)
            {
                return false;
            }
        }
        return true;
    }

    std::expected<AppendChannelPostResult, Error> append_channel_post(
        Database& db, std::string_view channel_id, const ChannelPostAuthor& author, std::string_view body,
        std::optional<std::int64_t> reply_to_post_id, const std::vector<std::string>& mentions,
        const std::vector<ChannelAttachmentInput>& attachments, std::string_view client_post_id)
    {
        const auto refused = [](AppendChannelPostStatus status) { return AppendChannelPostResult{.status = status}; };
        if (is_blank(body) && attachments.empty())
        {
            return refused(AppendChannelPostStatus::EmptyBody);
        }
        if ((author.kind == ChannelMemberKind::Principal && !author.principal_id) ||
            (author.kind == ChannelMemberKind::Session && author.session_id.empty()))
        {
            return refused(AppendChannelPostStatus::UnknownAuthor);
        }

        // Join the caller's transaction when one is open (Transaction does
        // not nest), else open our own: the post and its mention rows land
        // together or not at all. Same probe as mark_thread_messages_read.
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

        auto channel = find_channel(db, channel_id);
        if (!channel)
        {
            return std::unexpected(channel.error());
        }
        if (!*channel)
        {
            return refused(AppendChannelPostStatus::UnknownChannel);
        }
        if (!(*channel)->archived_at.empty())
        {
            return refused(AppendChannelPostStatus::Archived);
        }

        auto author_known = author.kind == ChannelMemberKind::Principal
                                ? has_row(db, "SELECT 1 FROM principal WHERE principal_id = ?1", {*author.principal_id})
                                : has_row(db, "SELECT 1 FROM agent_session WHERE session_id = ?1", {author.session_id});
        if (!author_known)
        {
            return std::unexpected(author_known.error());
        }
        if (!*author_known)
        {
            return refused(AppendChannelPostStatus::UnknownAuthor);
        }

        // The same key from the same author in
        // this channel is the same post -- return it, write nothing.
        const bool keyed = valid_channel_client_post_id(client_post_id);
        if (keyed)
        {
            auto existing = prepared(
                db,
                "SELECT post_id FROM channel_post WHERE channel_id = ?1 AND author_kind = ?2 "
                "AND COALESCE(author_session_id, CAST(author_principal_id AS TEXT)) = ?3 AND client_post_id = ?4",
                {std::string(channel_id), std::string(kind_text(author.kind)),
                 author.kind == ChannelMemberKind::Principal ? std::to_string(*author.principal_id) : author.session_id,
                 std::string(client_post_id)});
            if (!existing)
            {
                return std::unexpected(existing.error());
            }
            std::optional<std::int64_t> existing_id;
            if (auto r = each_row(*existing, [&](const Statement& row) { existing_id = row.column_int64(0); }); !r)
            {
                return std::unexpected(r.error());
            }
            if (existing_id)
            {
                auto post = find_channel_post(db, *existing_id);
                if (!post)
                {
                    return std::unexpected(post.error());
                }
                if (*post)
                {
                    AppendChannelPostResult result{.status = AppendChannelPostStatus::Posted};
                    result.post = std::move(**post);
                    result.duplicate = true;
                    if (own_transaction)
                    {
                        if (auto r = own_transaction->commit(); !r)
                        {
                            return std::unexpected(r.error());
                        }
                    }
                    return result;
                }
            }
        }

        if (reply_to_post_id)
        {
            auto parent = has_row(db, "SELECT 1 FROM channel_post WHERE post_id = ?1 AND channel_id = ?2", {*reply_to_post_id, std::string(channel_id)});
            if (!parent)
            {
                return std::unexpected(parent.error());
            }
            if (!*parent)
            {
                return refused(AppendChannelPostStatus::BadReplyTo);
            }
        }

        auto resolved = resolve_mentions(db, (*channel)->workspace_id, body, mentions);
        if (!resolved)
        {
            return std::unexpected(resolved.error());
        }

        const auto text_or_null = [](const std::string& text) -> SqlArg {
            return text.empty() ? SqlArg{} : SqlArg{text};
        };
        auto insert = prepared(
            db,
            "INSERT INTO channel_post (channel_id, author_kind, author_principal_id, author_session_id, author_role, author_title, "
            "author_device_id, body, reply_to_post_id, client_post_id) VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10) RETURNING post_id",
            {std::string(channel_id), std::string(kind_text(author.kind)),
             author.kind == ChannelMemberKind::Principal ? SqlArg{*author.principal_id} : SqlArg{},
             author.kind == ChannelMemberKind::Session ? SqlArg{author.session_id} : SqlArg{}, text_or_null(author.role),
             text_or_null(author.title), text_or_null(author.device_id), std::string(body),
             reply_to_post_id ? SqlArg{*reply_to_post_id} : SqlArg{}, keyed ? SqlArg{std::string(client_post_id)} : SqlArg{}});
        if (!insert)
        {
            return std::unexpected(insert.error());
        }
        std::int64_t post_id = 0;
        if (auto r = each_row(*insert, [&](const Statement& row) { post_id = row.column_int64(0); }); !r)
        {
            return std::unexpected(r.error());
        }

        AppendChannelPostResult result{.status = AppendChannelPostStatus::Posted};
        result.unresolved = std::move(resolved->unresolved);
        result.ambiguous = std::move(resolved->ambiguous);
        constexpr std::string_view kInsertMention =
            "INSERT INTO channel_mention (post_id, target_kind, target_ref, target_principal_id, delivery) VALUES (?1, ?2, ?3, ?4, ?5)";
        for (auto& principal : resolved->principals)
        {
            if (auto r = run(db, kInsertMention,
                             {post_id, std::string("principal"), std::to_string(principal.principal_id), principal.principal_id,
                              std::string(channel_mention_delivery_text(ChannelMentionDelivery::None))});
                !r)
            {
                return std::unexpected(r.error());
            }
            result.principal_targets.push_back(std::move(principal));
        }
        for (auto& session : resolved->sessions)
        {
            auto member = has_row(db, "SELECT 1 FROM channel_member WHERE channel_id = ?1 AND member_kind = 'session' AND member_ref = ?2",
                                  {std::string(channel_id), session.lineage_id});
            if (!member)
            {
                return std::unexpected(member.error());
            }
            const auto delivery = *member ? ChannelMentionDelivery::NoLiveSession : ChannelMentionDelivery::None;
            if (auto r = run(db, kInsertMention,
                             {post_id, std::string("session"), session.lineage_id, SqlArg{},
                              std::string(channel_mention_delivery_text(delivery))});
                !r)
            {
                return std::unexpected(r.error());
            }
            if (*member)
            {
                result.session_targets.push_back(std::move(session));
                continue;
            }
            if (author.kind != ChannelMemberKind::Principal)
            {
                // An agent's mention never adds anyone (a session joins
                // itself only with the messaging capability; channel content from
                // one agent must not pull another agent in).
                result.non_member_sessions.push_back(std::move(session));
                continue;
            }
            // A human's
            // mention invites the session. join_channel places the cursor
            // before this post (its mention row is the undelivered 'none' just
            // written) and flips that row to 'no_live_session', so the wake
            // treats it like any member target.
            const ChannelMemberKey key{.kind = ChannelMemberKind::Session, .ref = session.lineage_id};
            if (auto joined = join_channel(db, channel_id, key, ChannelNotify::Mentions, ChannelMemberAddedBy::Mention); !joined)
            {
                return std::unexpected(joined.error());
            }
            result.joined_sessions.push_back(session);
            result.session_targets.push_back(std::move(session));
        }

        // Bytes into the content-addressed blob table (idempotent, a
        // repeat of the same file is a no-op), then the row that names it.
        int ordinal = 0;
        for (const auto& attachment : attachments)
        {
            ++ordinal;
            const std::string blob_id = sha256_hex(attachment.content);
            if (auto r = store_blob(db, blob_id, attachment.content); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = run(db,
                             "INSERT INTO channel_attachment (post_id, blob_id, name, media_type, bytes) VALUES (?1, ?2, ?3, ?4, ?5)",
                             {post_id, blob_id, sanitize_attachment_name(attachment.name, ordinal), attachment.media_type,
                              static_cast<std::int64_t>(attachment.content.size())});
                !r)
            {
                return std::unexpected(r.error());
            }
        }

        auto post = find_channel_post(db, post_id);
        if (!post)
        {
            return std::unexpected(post.error());
        }
        if (!*post)
        {
            return std::unexpected(Error{.code = 0, .message = "append_channel_post: post " + std::to_string(post_id) + " vanished"});
        }
        result.post = std::move(**post);

        if (own_transaction)
        {
            if (auto r = own_transaction->commit(); !r)
            {
                return std::unexpected(r.error());
            }
        }
        return result;
    }

    std::expected<ChannelPostPage, Error> list_channel_posts(Database& db, std::string_view channel_id, const ChannelPostQuery& query)
    {
        const int limit = std::clamp(query.limit, 1, kChannelPostPageMax);
        const bool forward = query.after.has_value();
        std::vector<SqlArg> args{std::string(channel_id), static_cast<std::int64_t>(limit) + 1};
        std::string sql = std::string("SELECT ") + std::string(kPostColumns) + " FROM channel_post p WHERE p.channel_id = ?1";
        if (query.after)
        {
            args.emplace_back(*query.after);
            sql += " AND p.post_id > ?" + std::to_string(args.size());
        }
        if (query.before)
        {
            args.emplace_back(*query.before);
            sql += " AND p.post_id < ?" + std::to_string(args.size());
        }
        sql += forward ? " ORDER BY p.post_id ASC LIMIT ?2" : " ORDER BY p.post_id DESC LIMIT ?2";

        auto select = prepared(db, sql, args);
        if (!select)
        {
            return std::unexpected(select.error());
        }
        ChannelPostPage page;
        if (auto r = each_row(*select, [&](const Statement& row) { page.posts.push_back(read_post(row)); }); !r)
        {
            return std::unexpected(r.error());
        }
        if (page.posts.size() > static_cast<std::size_t>(limit))
        {
            page.more = true;
            page.posts.resize(static_cast<std::size_t>(limit));
        }
        if (!forward)
        {
            std::reverse(page.posts.begin(), page.posts.end());
        }
        if (auto r = attach_mentions(db, page.posts); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = attach_attachments(db, page.posts); !r)
        {
            return std::unexpected(r.error());
        }
        return page;
    }

    std::expected<std::optional<ChannelAttachmentContent>, Error> read_channel_attachment(
        Database& db, std::string_view channel_id, std::int64_t post_id, int index)
    {
        if (index < 0)
        {
            return std::optional<ChannelAttachmentContent>{};
        }
        auto select = prepared(
            db,
            "SELECT a.attachment_id, a.post_id, a.blob_id, a.name, a.media_type, a.bytes FROM channel_attachment a "
            "JOIN channel_post p ON p.post_id = a.post_id WHERE a.post_id = ?1 AND p.channel_id = ?2 AND p.deleted_at IS NULL "
            "ORDER BY a.attachment_id LIMIT 1 OFFSET ?3",
            {post_id, std::string(channel_id), static_cast<std::int64_t>(index)});
        if (!select)
        {
            return std::unexpected(select.error());
        }
        std::optional<ChannelAttachmentRecord> record;
        if (auto r = each_row(*select, [&](const Statement& row) {
                record = ChannelAttachmentRecord{
                    .attachment_id = row.column_int64(0),
                    .post_id = row.column_int64(1),
                    .index = index,
                    .blob_id = row.column_text(2),
                    .name = row.column_text(3),
                    .media_type = row.column_text(4),
                    .bytes = row.column_int64(5),
                };
            });
            !r)
        {
            return std::unexpected(r.error());
        }
        if (!record)
        {
            return std::optional<ChannelAttachmentContent>{};
        }
        auto content = read_blob(db, record->blob_id);
        if (!content)
        {
            return std::unexpected(content.error());
        }
        if (!*content)
        {
            return std::optional<ChannelAttachmentContent>{};
        }
        return std::optional<ChannelAttachmentContent>{
            ChannelAttachmentContent{.attachment = std::move(*record), .content = std::move(**content)}};
    }

    std::string attachment_display_name(std::string_view name, int ordinal)
    {
        return sanitize_attachment_name(name, ordinal);
    }

    std::optional<std::string> decode_attachment_base64(std::string_view base64)
    {
        if (base64.empty() || base64.size() % 4 != 0)
        {
            return std::nullopt;
        }
        const auto value_of = [](char c) -> int {
            if (c >= 'A' && c <= 'Z') return c - 'A';
            if (c >= 'a' && c <= 'z') return c - 'a' + 26;
            if (c >= '0' && c <= '9') return c - '0' + 52;
            if (c == '+') return 62;
            if (c == '/') return 63;
            return -1;
        };
        std::string out;
        out.reserve(base64.size() / 4 * 3);
        for (std::size_t i = 0; i < base64.size(); i += 4)
        {
            const bool last = i + 4 == base64.size();
            int v[4];
            int pad = 0;
            for (int k = 0; k < 4; ++k)
            {
                const char c = base64[i + static_cast<std::size_t>(k)];
                if (c == '=')
                {
                    if (!last || k < 2)
                    {
                        return std::nullopt; // '=' only in the final quantum's last one or two slots
                    }
                    ++pad;
                    v[k] = 0;
                    continue;
                }
                if (pad > 0)
                {
                    return std::nullopt; // data after padding
                }
                v[k] = value_of(c);
                if (v[k] < 0)
                {
                    return std::nullopt;
                }
            }
            const unsigned triple = (static_cast<unsigned>(v[0]) << 18) | (static_cast<unsigned>(v[1]) << 12) |
                                    (static_cast<unsigned>(v[2]) << 6) | static_cast<unsigned>(v[3]);
            out += static_cast<char>((triple >> 16) & 0xFF);
            if (pad < 2)
            {
                out += static_cast<char>((triple >> 8) & 0xFF);
            }
            if (pad < 1)
            {
                out += static_cast<char>(triple & 0xFF);
            }
        }
        return out;
    }

    std::expected<bool, Error> delete_channel_post(Database& db, std::int64_t post_id)
    {
        if (auto r = run(db,
                         "UPDATE channel_post SET deleted_at = {NOW_ISO}, body = '' "
                         "WHERE post_id = ?1 AND deleted_at IS NULL",
                         {post_id});
            !r)
        {
            return std::unexpected(r.error());
        }
        return db.changes() > 0;
    }

    std::expected<std::optional<std::int64_t>, Error> mark_channel_read(
        Database& db, std::string_view channel_id, const ChannelMemberKey& member, std::int64_t through_post_id)
    {
        auto update = prepared(
            db,
            "UPDATE channel_member SET last_read_post_id = MAX(last_read_post_id, "
            "MIN(?4, (SELECT COALESCE(MAX(post_id), 0) FROM channel_post WHERE channel_id = ?1))) "
            "WHERE channel_id = ?1 AND member_kind = ?2 AND member_ref = ?3 RETURNING last_read_post_id",
            {std::string(channel_id), std::string(kind_text(member.kind)), member.ref, through_post_id});
        if (!update)
        {
            return std::unexpected(update.error());
        }
        std::optional<std::int64_t> cursor;
        if (auto r = each_row(*update, [&](const Statement& row) { cursor = row.column_int64(0); }); !r)
        {
            return std::unexpected(r.error());
        }
        return cursor;
    }

    std::expected<std::optional<ChannelUnreadCounts>, Error> channel_unread_counts(
        Database& db, std::string_view channel_id, const ChannelMemberKey& member)
    {
        auto is_member = has_row(db, "SELECT 1 FROM channel_member WHERE channel_id = ?1 AND member_kind = ?2 AND member_ref = ?3",
                                 {std::string(channel_id), std::string(kind_text(member.kind)), member.ref});
        if (!is_member)
        {
            return std::unexpected(is_member.error());
        }
        if (!*is_member)
        {
            return std::optional<ChannelUnreadCounts>{};
        }
        auto counts = counts_for_channels(db, member, {std::string(channel_id)});
        if (!counts)
        {
            return std::unexpected(counts.error());
        }
        const auto found = counts->find(std::string(channel_id));
        return std::optional<ChannelUnreadCounts>{found == counts->end() ? ChannelUnreadCounts{} : found->second};
    }

    std::expected<std::vector<UnreadChannelMention>, Error> list_unread_channel_mentions(
        Database& db, const ChannelMemberKey& member, int limit)
    {
        std::vector<UnreadChannelMention> out;
        if (limit <= 0)
        {
            return out;
        }
        auto args = member_args(member);
        args.emplace_back(static_cast<std::int64_t>(std::min(limit, 200)));
        auto select = prepared(
            db,
            "SELECT p.channel_id, c.name, p.post_id, p.created_at FROM channel_mention m "
            "JOIN channel_post p ON p.post_id = m.post_id "
            "JOIN channel c ON c.channel_id = p.channel_id AND c.archived_at IS NULL "
            "JOIN channel_member cm ON cm.channel_id = p.channel_id AND cm.member_kind = m.target_kind AND cm.member_ref = m.target_ref "
            "WHERE m.target_kind = ?1 AND m.target_ref = ?2 AND m.post_id > cm.last_read_post_id AND p.deleted_at IS NULL AND NOT " +
                std::string(kOwnPost) +
                // A session's undelivered mentions in channels it
                // has not joined (delivery 'none'; own posts excluded by kOwnPost).
                " UNION ALL "
                "SELECT p.channel_id, c.name, p.post_id, p.created_at FROM channel_mention m "
                "JOIN channel_post p ON p.post_id = m.post_id "
                "JOIN channel c ON c.channel_id = p.channel_id AND c.archived_at IS NULL "
                "WHERE ?1 = 'session' AND m.target_kind = ?1 AND m.target_ref = ?2 AND m.delivery = 'none' AND p.deleted_at IS NULL "
                "AND NOT EXISTS (SELECT 1 FROM channel_member cm WHERE cm.channel_id = p.channel_id AND cm.member_kind = ?1 "
                "AND cm.member_ref = ?2) AND NOT " +
                std::string(kOwnPost) + " ORDER BY 3 LIMIT ?4",
            args);
        if (!select)
        {
            return std::unexpected(select.error());
        }
        if (auto r = each_row(*select,
                              [&](const Statement& row) {
                                  out.push_back(UnreadChannelMention{.channel_id = row.column_text(0),
                                                                     .channel_name = row.column_text(1),
                                                                     .post_id = row.column_int64(2),
                                                                     .created_at = row.column_text(3)});
                              });
            !r)
        {
            return std::unexpected(r.error());
        }
        return out;
    }

    std::expected<std::int64_t, Error> count_undelivered_channel_mentions(
        Database& db, std::string_view channel_id, const ChannelMemberKey& member)
    {
        if (member.kind != ChannelMemberKind::Session)
        {
            return std::int64_t{0};
        }
        auto select = prepared(
            db,
            "SELECT COUNT(*) FROM channel_mention m JOIN channel_post p ON p.post_id = m.post_id WHERE " +
                undelivered_session_mention("?1", "?2") +
                " AND NOT EXISTS (SELECT 1 FROM channel_member cm WHERE cm.channel_id = ?1 AND cm.member_kind = 'session' "
                "AND cm.member_ref = ?2)",
            {std::string(channel_id), member.ref});
        if (!select)
        {
            return std::unexpected(select.error());
        }
        std::int64_t count = 0;
        if (auto r = each_row(*select, [&](const Statement& row) { count = row.column_int64(0); }); !r)
        {
            return std::unexpected(r.error());
        }
        return count;
    }

    std::expected<bool, Error> set_channel_mention_delivery(
        Database& db, std::int64_t post_id, const ChannelMemberKey& target, ChannelMentionDelivery delivery)
    {
        if (auto r = run(db, "UPDATE channel_mention SET delivery = ?1 WHERE post_id = ?2 AND target_kind = ?3 AND target_ref = ?4",
                         {std::string(channel_mention_delivery_text(delivery)), post_id, std::string(kind_text(target.kind)), target.ref});
            !r)
        {
            return std::unexpected(r.error());
        }
        return db.changes() > 0;
    }

    std::expected<std::vector<InboxItem>, Error> list_inbox_items(Database& db, std::int64_t viewer_principal_id, int thread_limit)
    {
        std::vector<InboxItem> items;
        auto viewer = inbox_viewer_scope(db, viewer_principal_id);
        if (!viewer)
        {
            return std::unexpected(viewer.error());
        }
        if (!*viewer)
        {
            return items;
        }
        const InboxViewerScope& scope = **viewer;
        std::unordered_set<std::int64_t> workspace_ids_used;

        // Threads: projected from MessageThreadStore's list, participant-
        // scoped (or the admin bypass) by list_visible_thread_summaries.
        auto threads = list_visible_thread_summaries(db, scope, thread_limit);
        if (!threads)
        {
            return std::unexpected(threads.error());
        }
        std::unordered_set<std::string> participant_of;
        if (scope.sees_every_thread && !threads->empty())
        {
            auto mine = list_thread_ids_for_participant(db, scope.principal_id, scope.workspace_ids);
            if (!mine)
            {
                return std::unexpected(mine.error());
            }
            participant_of.insert(mine->begin(), mine->end());
        }
        std::vector<MessageThreadRow> thread_rows;
        for (const auto& summary : *threads)
        {
            thread_rows.push_back(summary.thread);
        }
        auto senders = resolve_thread_senders(db, thread_rows);
        if (!senders)
        {
            return std::unexpected(senders.error());
        }
        for (const auto& summary : *threads)
        {
            const auto& thread = summary.thread;
            std::string title;
            if (const auto sender = senders->find(thread.thread_id); sender != senders->end())
            {
                title = !sender->second.title.empty() ? sender->second.title : sender->second.role;
            }
            workspace_ids_used.insert(thread.workspace_id);
            items.push_back(InboxItem{
                .kind = InboxItemKind::Thread,
                .id = thread.thread_id,
                .title = std::move(title),
                .workspace_slug = std::to_string(thread.workspace_id), // replaced by the slug below
                .unread = summary.unread_count,
                .mention_unread = 0,
                .joined = !scope.sees_every_thread || participant_of.contains(thread.thread_id),
                .last_activity_at = iso_timestamp(thread.last_activity_at),
                .preview = preview_of(summary.last_message_text),
                .state = thread.state,
            });
        }

        // Channels: every non-archived channel of the viewer's workspaces
        // (public); counts only where the viewer is a member.
        auto channels = list_channels(db, scope.workspace_ids, false);
        if (!channels)
        {
            return std::unexpected(channels.error());
        }
        if (!channels->empty())
        {
            const auto me = principal_member_key(scope.principal_id);
            std::unordered_set<std::string> joined;
            {
                auto select = prepared(db, "SELECT channel_id FROM channel_member WHERE member_kind = 'principal' AND member_ref = ?1", {me.ref});
                if (!select)
                {
                    return std::unexpected(select.error());
                }
                if (auto r = each_row(*select, [&](const Statement& row) { joined.insert(row.column_text(0)); }); !r)
                {
                    return std::unexpected(r.error());
                }
            }
            std::vector<std::string> all_ids;
            std::vector<std::string> joined_ids;
            for (const auto& channel : *channels)
            {
                all_ids.push_back(channel.channel_id);
                if (joined.contains(channel.channel_id))
                {
                    joined_ids.push_back(channel.channel_id);
                }
            }
            auto counts = counts_for_channels(db, me, joined_ids);
            if (!counts)
            {
                return std::unexpected(counts.error());
            }

            // The newest live post per channel, one query.
            std::unordered_map<std::string, std::pair<std::string, std::string>> last_post; // channel -> (created_at, body)
            {
                std::vector<SqlArg> args(all_ids.begin(), all_ids.end());
                auto select = prepared(
                    db,
                    "SELECT channel_id, created_at, body FROM channel_post WHERE post_id IN (SELECT MAX(post_id) FROM channel_post "
                    "WHERE channel_id IN (" + placeholders(1, all_ids.size()) + ") AND deleted_at IS NULL GROUP BY channel_id)",
                    args);
                if (!select)
                {
                    return std::unexpected(select.error());
                }
                if (auto r = each_row(*select,
                                      [&](const Statement& row) {
                                          last_post[row.column_text(0)] = {row.column_text(1), row.column_text(2)};
                                      });
                    !r)
                {
                    return std::unexpected(r.error());
                }
            }

            for (const auto& channel : *channels)
            {
                const bool is_member = joined.contains(channel.channel_id);
                ChannelUnreadCounts channel_counts;
                if (is_member)
                {
                    if (const auto found = counts->find(channel.channel_id); found != counts->end())
                    {
                        channel_counts = found->second;
                    }
                }
                const auto post = last_post.find(channel.channel_id);
                workspace_ids_used.insert(channel.workspace_id);
                items.push_back(InboxItem{
                    .kind = InboxItemKind::Channel,
                    .id = channel.channel_id,
                    .title = channel.name,
                    .workspace_slug = std::to_string(channel.workspace_id), // replaced by the slug below
                    .unread = channel_counts.unread,
                    .mention_unread = channel_counts.mention_unread,
                    .joined = is_member,
                    .last_activity_at = post != last_post.end() ? post->second.first : channel.created_at,
                    .preview = post != last_post.end() ? preview_of(post->second.second) : std::string(),
                    .state = {},
                });
            }
        }

        // Workspace ids -> slugs, one query.
        if (!workspace_ids_used.empty())
        {
            std::vector<SqlArg> args(workspace_ids_used.begin(), workspace_ids_used.end());
            auto select = prepared(db, "SELECT workspace_id, slug FROM workspace WHERE workspace_id IN (" + placeholders(1, args.size()) + ")", args);
            if (!select)
            {
                return std::unexpected(select.error());
            }
            std::unordered_map<std::string, std::string> slug_of;
            if (auto r = each_row(*select, [&](const Statement& row) { slug_of[std::to_string(row.column_int64(0))] = row.column_text(1); }); !r)
            {
                return std::unexpected(r.error());
            }
            for (auto& item : items)
            {
                const auto found = slug_of.find(item.workspace_slug);
                item.workspace_slug = found != slug_of.end() ? found->second : std::string();
            }
        }

        std::sort(items.begin(), items.end(), [](const InboxItem& a, const InboxItem& b) {
            const auto rank = [](const InboxItem& item) { return item.mention_unread > 0 ? 0 : item.unread > 0 ? 1 : 2; };
            if (rank(a) != rank(b))
            {
                return rank(a) < rank(b);
            }
            if (a.last_activity_at != b.last_activity_at)
            {
                return a.last_activity_at > b.last_activity_at;
            }
            if (a.kind != b.kind)
            {
                return a.kind < b.kind;
            }
            return a.id < b.id;
        });
        return items;
    }

    namespace
    {
        [[nodiscard]] std::expected<std::int64_t, Error> count_rows(Database& db, std::string_view sql, std::string_view channel_id)
        {
            auto stmt = prepared(db, sql, {std::string(channel_id)});
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            return *row ? stmt->column_int64(0) : 0;
        }

        [[nodiscard]] std::expected<ChannelDeletionSummary, Error> summarize_channel(Database& db, std::string_view channel_id)
        {
            ChannelDeletionSummary summary;
            struct Query
            {
                std::int64_t ChannelDeletionSummary::* field;
                std::string_view sql;
            };
            const Query queries[] = {
                {&ChannelDeletionSummary::post_count, "SELECT COUNT(*) FROM channel_post WHERE channel_id = ?1 AND deleted_at IS NULL"},
                {&ChannelDeletionSummary::tombstone_count, "SELECT COUNT(*) FROM channel_post WHERE channel_id = ?1 AND deleted_at IS NOT NULL"},
                {&ChannelDeletionSummary::member_count, "SELECT COUNT(*) FROM channel_member WHERE channel_id = ?1"},
                {&ChannelDeletionSummary::mention_count,
                 "SELECT COUNT(*) FROM channel_mention WHERE post_id IN (SELECT post_id FROM channel_post WHERE channel_id = ?1)"},
                {&ChannelDeletionSummary::attachment_count,
                 "SELECT COUNT(*) FROM channel_attachment WHERE post_id IN (SELECT post_id FROM channel_post WHERE channel_id = ?1)"},
                {&ChannelDeletionSummary::blob_count,
                 "SELECT COUNT(DISTINCT blob_id) FROM channel_attachment WHERE post_id IN (SELECT post_id FROM channel_post WHERE channel_id = ?1)"},
            };
            for (const auto& query : queries)
            {
                auto value = count_rows(db, query.sql, channel_id);
                if (!value)
                {
                    return std::unexpected(value.error());
                }
                summary.*query.field = *value;
            }
            return summary;
        }
    } // namespace

    std::expected<std::optional<ChannelDeletionSummary>, Error> describe_channel_deletion(Database& db, std::string_view channel_id)
    {
        auto exists = has_row(db, "SELECT 1 FROM channel WHERE channel_id = ?1", {std::string(channel_id)});
        if (!exists)
        {
            return std::unexpected(exists.error());
        }
        if (!*exists)
        {
            return std::optional<ChannelDeletionSummary>{};
        }
        auto summary = summarize_channel(db, channel_id);
        if (!summary)
        {
            return std::unexpected(summary.error());
        }
        return std::optional<ChannelDeletionSummary>{*summary};
    }

    std::expected<std::optional<ChannelDeletionSummary>, Error> delete_channel(Database& db, std::string_view channel_id)
    {
        // Join the caller's transaction when one is open, else open our own
        // (same probe as append_channel_post).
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
        auto summary = describe_channel_deletion(db, channel_id);
        if (!summary)
        {
            return std::unexpected(summary.error());
        }
        if (!*summary)
        {
            return std::optional<ChannelDeletionSummary>{};
        }
        const std::vector<SqlArg> args{std::string(channel_id)};
        const std::string_view post_ids = "post_id IN (SELECT post_id FROM channel_post WHERE channel_id = ?1)";
        for (const std::string& sql : {
                 "DELETE FROM channel_mention WHERE " + std::string(post_ids),
                 "DELETE FROM channel_attachment WHERE " + std::string(post_ids),
                 std::string("DELETE FROM channel_post WHERE channel_id = ?1"),
                 std::string("DELETE FROM channel_member WHERE channel_id = ?1"),
                 std::string("DELETE FROM channel WHERE channel_id = ?1"),
             })
        {
            if (auto r = run(db, sql, args); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (own_transaction)
        {
            if (auto r = own_transaction->commit(); !r)
            {
                return std::unexpected(r.error());
            }
        }
        return summary;
    }
} // namespace kaarne::Storage
