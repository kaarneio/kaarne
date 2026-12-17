// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Mcp/Tools/SessionChannels.hpp"

#include "kaarne/Mcp/Error.hpp"
#include "kaarne/Mcp/Tools/ChannelAttachments.hpp"
#include "kaarne/Mcp/Tools/ChannelMentionDelivery.hpp"
#include "kaarne/Mcp/Tools/ToolHelpers.hpp"
#include "kaarne/Mcp/Tools/WaitInbound.hpp"
#include "kaarne/Storage/ChannelStore.hpp"
#include "kaarne/Storage/PrincipalStore.hpp"
#include "kaarne/Storage/ThreadParticipantStore.hpp"
#include "kaarne/TextUtils.hpp"

#include <algorithm>
#include <unordered_map>
#include <utility>

// See SessionChannels.hpp for the contract.
namespace kaarne::Mcp::Tools::session_channels
{
    namespace
    {
        constexpr std::string_view kChannelIdPrefix = "chn_";

        [[nodiscard]] Error internal(std::string_view label, const Error& error)
        {
            return make_internal_error(std::string(label) + ": " + error.message);
        }

        // Runs `job` as ONE write_queue job with dispatch_mutex_ released
        // around just the wait (the write_user_message shape).
        template <typename Result, typename Job>
        [[nodiscard]] std::expected<Result, Error> run_write_job(ToolDeps& deps, Job&& job)
        {
            UnlockForSlowIo unlocked(deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms, deps.dispatch_holder_for_caller);
            return deps.write_queue.submit(std::forward<Job>(job)).get();
        }

        [[nodiscard]] std::expected<std::string, Error> optional_string(const nlohmann::json& arguments, const char* key, std::string_view label)
        {
            if (!arguments.contains(key) || arguments.at(key).is_null())
            {
                return std::string{};
            }
            if (!arguments.at(key).is_string())
            {
                return std::unexpected(make_invalid_params(std::string(label) + ": `" + key + "` must be a string"));
            }
            return arguments.at(key).get<std::string>();
        }

        [[nodiscard]] std::expected<std::optional<std::int64_t>, Error> optional_integer(
            const nlohmann::json& arguments, const char* key, std::string_view label)
        {
            if (!arguments.contains(key) || arguments.at(key).is_null())
            {
                return std::optional<std::int64_t>{};
            }
            const auto& value = arguments.at(key);
            if (!value.is_number_integer())
            {
                return std::unexpected(make_invalid_params(std::string(label) + ": `" + key + "` must be an integer"));
            }
            return std::optional<std::int64_t>{value.get<std::int64_t>()};
        }

        [[nodiscard]] std::expected<bool, Error> optional_bool(const nlohmann::json& arguments, const char* key, std::string_view label)
        {
            if (!arguments.contains(key) || arguments.at(key).is_null())
            {
                return false;
            }
            if (!arguments.at(key).is_boolean())
            {
                return std::unexpected(make_invalid_params(std::string(label) + ": `" + key + "` must be a boolean"));
            }
            return arguments.at(key).get<bool>();
        }

        // "#name", "name", "#chn_<hex>" or "chn_<hex>" -> the channel, which
        // must belong to the caller's own workspace. A channel of another
        // workspace is refused even by id (Forbidden); an unknown name in
        // this workspace is an InvalidParams answer naming op=list.
        [[nodiscard]] std::expected<Storage::ChannelRecord, Error> resolve_channel(
            Storage::Database& db, std::int64_t workspace_id, std::string_view ref, std::string_view label)
        {
            std::string_view bare = ref;
            if (!bare.empty() && bare.front() == '#')
            {
                bare.remove_prefix(1);
            }
            if (bare.empty())
            {
                return std::unexpected(make_invalid_params(
                    std::string(label) + ": a channel is named \"#<name>\" (or its channel id) — got \"" + std::string(ref) + "\""));
            }
            if (bare.starts_with(kChannelIdPrefix))
            {
                auto found = Storage::find_channel(db, bare);
                if (!found)
                {
                    return std::unexpected(internal(label, found.error()));
                }
                if (!found->has_value())
                {
                    return std::unexpected(make_invalid_params(
                        std::string(label) + ": no channel with id \"" + std::string(bare) + "\" — session(action=\"channel\", op=\"list\") lists this workspace's channels"));
                }
                if ((*found)->workspace_id != workspace_id)
                {
                    return std::unexpected(make_forbidden(
                        std::string(label) + ": refused — channel \"" + std::string(bare) +
                        "\" belongs to another workspace; a session only reads and posts in its own workspace's channels"));
                }
                return std::move(**found);
            }
            if (!Storage::is_valid_channel_name(bare))
            {
                return std::unexpected(make_invalid_params(
                    std::string(label) + ": \"" + std::string(ref) +
                    "\" is not a channel name — lowercase letters, digits and '-', starting with a letter or digit, at most " +
                    std::to_string(Storage::kChannelNameMaxLength) + " characters"));
            }
            auto found = Storage::find_channel_by_name(db, workspace_id, bare);
            if (!found)
            {
                return std::unexpected(internal(label, found.error()));
            }
            if (!found->has_value())
            {
                return std::unexpected(make_invalid_params(
                    std::string(label) + ": no channel #" + std::string(bare) +
                    " in this session's workspace — session(action=\"channel\", op=\"list\") lists them"));
            }
            return std::move(**found);
        }

        [[nodiscard]] std::expected<Storage::ChannelMemberKey, Error> own_member_key(
            Storage::Database& db, const Storage::AgentSessionRow& own_row, std::string_view label)
        {
            auto key = Storage::session_member_key(db, own_row.session_id);
            if (!key)
            {
                return std::unexpected(internal(label, key.error()));
            }
            if (!key->has_value())
            {
                return std::unexpected(make_internal_error(
                    std::string(label) + ": own session id \"" + own_row.session_id + "\" has no agent_session row"));
            }
            return std::move(**key);
        }

        // nullopt = not a member.
        [[nodiscard]] std::expected<std::optional<Storage::ChannelMemberRecord>, Error> find_membership(
            Storage::Database& db, std::string_view channel_id, const Storage::ChannelMemberKey& key)
        {
            auto members = Storage::list_channel_members(db, channel_id);
            if (!members)
            {
                return std::unexpected(members.error());
            }
            for (auto& member : *members)
            {
                if (member.member.kind == key.kind && member.member.ref == key.ref)
                {
                    return std::optional<Storage::ChannelMemberRecord>{std::move(member)};
                }
            }
            return std::optional<Storage::ChannelMemberRecord>{};
        }

        [[nodiscard]] Error not_member_error(std::string_view label, const Storage::ChannelRecord& channel)
        {
            return make_forbidden(
                std::string(label) + ": refused — this session is not a member of #" + channel.name +
                ". Join it with session(action=\"channel\", op=\"join\", channel=\"#" + channel.name +
                "\") (needs kRoleCapMessageUsers or a profile with can_notify_users), or ask a human to add this session.");
        }

        [[nodiscard]] Error archived_error(std::string_view label, const Storage::ChannelRecord& channel)
        {
            return make_invalid_params(std::string(label) + ": #" + channel.name + " is archived (since " + channel.archived_at +
                                       ") — it takes no new posts or members");
        }

        [[nodiscard]] nlohmann::json channel_json(const Storage::ChannelRecord& channel)
        {
            nlohmann::json out{{"channelId", channel.channel_id}, {"name", channel.name}, {"topic", channel.topic}};
            if (!channel.archived_at.empty())
            {
                out["archivedAt"] = channel.archived_at;
            }
            return out;
        }

        [[nodiscard]] bool mentions_member(const Storage::ChannelPostRecord& post, const Storage::ChannelMemberKey& key)
        {
            return std::ranges::any_of(post.mentions, [&key](const Storage::ChannelMentionRecord& mention) {
                return mention.target.kind == key.kind && mention.target.ref == key.ref;
            });
        }

        [[nodiscard]] nlohmann::json post_json(
            const Storage::ChannelPostRecord& post, const Storage::ChannelMemberKey& me, std::string_view my_lineage,
            const std::unordered_map<std::int64_t, std::string>& principal_slugs, Storage::Database& db)
        {
            nlohmann::json author{{"kind", post.author_kind == Storage::ChannelMemberKind::Principal ? "principal" : "session"}};
            if (post.author_kind == Storage::ChannelMemberKind::Principal)
            {
                if (post.author_principal_id)
                {
                    author["principalId"] = *post.author_principal_id;
                    if (const auto slug = principal_slugs.find(*post.author_principal_id); slug != principal_slugs.end())
                    {
                        author["slug"] = slug->second;
                    }
                }
            }
            else
            {
                author["sessionId"] = post.author_session_id;
            }
            if (!post.author_role.empty())
            {
                author["role"] = post.author_role;
            }
            if (!post.author_title.empty())
            {
                author["title"] = post.author_title;
            }
            nlohmann::json out{
                {"postId", post.post_id},
                {"author", std::move(author)},
                {"body", post.body},
                {"createdAt", post.created_at},
                {"mentionsYou", mentions_member(post, me)},
            };
            if (post.reply_to_post_id)
            {
                out["replyTo"] = *post.reply_to_post_id;
            }
            if (!post.attachments.empty())
            {
                // Metadata only (name, type, size, download url): the bytes are
                // fetched over GET .../attachments/:n, never inlined here.
                out["attachments"] = channel_attachments::attachments_json(post);
            }
            if (!post.deleted_at.empty())
            {
                out["deleted"] = true;
            }
            if (post.author_kind == Storage::ChannelMemberKind::Session && !post.author_session_id.empty())
            {
                // Own = written by any iteration of this lineage.
                bool own = post.author_session_id == my_lineage;
                if (!own)
                {
                    auto author_key = Storage::session_member_key(db, post.author_session_id);
                    own = author_key && author_key->has_value() && (*author_key)->ref == my_lineage;
                }
                if (own)
                {
                    out["own"] = true;
                }
            }
            return out;
        }

        [[nodiscard]] std::size_t envelope_size(const std::string& text, const nlohmann::json& structured)
        {
            return tool_result(text, structured).dump().size();
        }

        // ---- op handlers ----

        [[nodiscard]] std::expected<nlohmann::json, Error> channel_list(
            ToolDeps& deps, const Storage::AgentSessionRow& own_row, const nlohmann::json& arguments, std::string_view label)
        {
            auto key = own_member_key(deps.db, own_row, label);
            if (!key)
            {
                return std::unexpected(std::move(key).error());
            }
            auto channels = Storage::list_channels(deps.db, std::vector<std::int64_t>{own_row.workspace_id});
            if (!channels)
            {
                return std::unexpected(internal(label, channels.error()));
            }
            auto max_chars = optional_integer(arguments, "maxChars", label);
            if (!max_chars)
            {
                return std::unexpected(std::move(max_chars).error());
            }
            const std::size_t budget = std::clamp<std::size_t>(
                static_cast<std::size_t>(std::max<std::int64_t>(max_chars->value_or(static_cast<std::int64_t>(kChannelReadMaxChars)), 0)),
                kChannelReadMinChars, kChannelReadMaxChars);

            nlohmann::json items = nlohmann::json::array();
            std::size_t joined = 0;
            bool more = channels->size() > kChannelListMax;
            for (std::size_t i = 0; i < channels->size() && i < kChannelListMax; ++i)
            {
                const auto& channel = (*channels)[i];
                auto counts = Storage::channel_unread_counts(deps.db, channel.channel_id, *key);
                if (!counts)
                {
                    return std::unexpected(internal(label, counts.error()));
                }
                nlohmann::json item = channel_json(channel);
                item["joined"] = counts->has_value();
                if (counts->has_value())
                {
                    ++joined;
                    item["unread"] = (*counts)->unread;
                    item["mentionUnread"] = (*counts)->mention_unread;
                }
                else
                {
                    // A channel this lineage has NOT joined still
                    // shows the mentions nobody delivered to it (recorded while it
                    // was not a member); joining places the cursor before them.
                    auto undelivered = Storage::count_undelivered_channel_mentions(deps.db, channel.channel_id, *key);
                    if (!undelivered)
                    {
                        return std::unexpected(internal(label, undelivered.error()));
                    }
                    if (*undelivered > 0)
                    {
                        item["mentionUnread"] = *undelivered;
                    }
                }
                items.push_back(std::move(item));
            }
            // Mention-unread first (joined or not -- a mention of a lineage that
            // has not joined is still for it), then joined with unread, then the
            // rest of the joined ones, then the others by name.
            std::stable_sort(items.begin(), items.end(), [](const nlohmann::json& a, const nlohmann::json& b) {
                const auto rank = [](const nlohmann::json& item) {
                    if (item.value("mentionUnread", std::int64_t{0}) > 0)
                    {
                        return 0;
                    }
                    if (!item.at("joined").get<bool>())
                    {
                        return 3;
                    }
                    return item.at("unread").get<std::int64_t>() > 0 ? 1 : 2;
                };
                return rank(a) < rank(b);
            });

            nlohmann::json structured{{"op", "list"}, {"channels", std::move(items)}, {"more", more}};
            const auto summary = [&]() {
                return "channel list: " + std::to_string(structured.at("channels").size()) + " channel(s) in this workspace, " +
                    std::to_string(joined) + " joined" + (structured.at("more").get<bool>() ? " (more exist — narrow with maxChars or archive)" : "");
            };
            while (envelope_size(summary(), structured) > budget && !structured.at("channels").empty())
            {
                structured.at("channels").erase(structured.at("channels").size() - 1);
                structured["more"] = true;
            }
            std::string text = summary(); // before the move: argument evaluation order is unspecified
            return tool_result(std::move(text), std::move(structured));
        }

        [[nodiscard]] std::expected<nlohmann::json, Error> channel_read(
            ToolDeps& deps, const Storage::AgentSessionRow& own_row, const nlohmann::json& arguments, std::string_view label)
        {
            auto ref = optional_string(arguments, "channel", label);
            if (!ref)
            {
                return std::unexpected(std::move(ref).error());
            }
            if (ref->empty())
            {
                return std::unexpected(make_invalid_params(std::string(label) + " op=\"read\" requires `channel` (\"#name\")"));
            }
            auto after = optional_integer(arguments, "after", label);
            if (!after)
            {
                return std::unexpected(std::move(after).error());
            }
            if (after->has_value() && **after < 0)
            {
                return std::unexpected(make_invalid_params(std::string(label) + ": `after` must be >= 0"));
            }
            auto limit_arg = optional_integer(arguments, "limit", label);
            if (!limit_arg)
            {
                return std::unexpected(std::move(limit_arg).error());
            }
            auto max_chars = optional_integer(arguments, "maxChars", label);
            if (!max_chars)
            {
                return std::unexpected(std::move(max_chars).error());
            }
            auto peek = optional_bool(arguments, "peek", label);
            if (!peek)
            {
                return std::unexpected(std::move(peek).error());
            }
            const int limit = static_cast<int>(
                std::clamp<std::int64_t>(limit_arg->value_or(kChannelReadDefaultLimit), 1, Storage::kChannelPostPageMax));
            const std::size_t budget = std::clamp<std::size_t>(
                static_cast<std::size_t>(std::max<std::int64_t>(max_chars->value_or(static_cast<std::int64_t>(kChannelReadMaxChars)), 0)),
                kChannelReadMinChars, kChannelReadMaxChars);

            auto channel = resolve_channel(deps.db, own_row.workspace_id, *ref, label);
            if (!channel)
            {
                return std::unexpected(std::move(channel).error());
            }
            auto key = own_member_key(deps.db, own_row, label);
            if (!key)
            {
                return std::unexpected(std::move(key).error());
            }
            auto membership = find_membership(deps.db, channel->channel_id, *key);
            if (!membership)
            {
                return std::unexpected(internal(label, membership.error()));
            }
            if (!membership->has_value())
            {
                return std::unexpected(not_member_error(label, *channel));
            }
            const std::int64_t cursor_before = (*membership)->last_read_post_id;
            const std::int64_t start = after->value_or(cursor_before);

            auto counts = Storage::channel_unread_counts(deps.db, channel->channel_id, *key);
            if (!counts)
            {
                return std::unexpected(internal(label, counts.error()));
            }
            // Unread mentions FIRST: every unread mention of this lineage in
            // this channel (up to kChannelPostPageMax), even beyond the page.
            auto unread_mentions = Storage::list_unread_channel_mentions(deps.db, *key, Storage::kChannelPostPageMax);
            if (!unread_mentions)
            {
                return std::unexpected(internal(label, unread_mentions.error()));
            }
            nlohmann::json mention_list = nlohmann::json::array();
            for (const auto& mention : *unread_mentions)
            {
                if (mention.channel_id == channel->channel_id)
                {
                    mention_list.push_back({{"postId", mention.post_id}, {"createdAt", mention.created_at}});
                }
            }

            auto page = Storage::list_channel_posts(
                deps.db, channel->channel_id, Storage::ChannelPostQuery{.after = start, .before = std::nullopt, .limit = limit});
            if (!page)
            {
                return std::unexpected(internal(label, page.error()));
            }

            std::unordered_map<std::int64_t, std::string> principal_slugs;
            if (std::ranges::any_of(page->posts, [](const auto& post) { return post.author_kind == Storage::ChannelMemberKind::Principal; }))
            {
                auto principals = Storage::list_principals(deps.db);
                if (!principals)
                {
                    return std::unexpected(internal(label, principals.error()));
                }
                for (const auto& principal : *principals)
                {
                    principal_slugs.emplace(principal.principal_id, principal.slug);
                }
            }

            nlohmann::json structured{
                {"op", "read"},
                {"channel", channel_json(*channel)},
                {"cursorBefore", cursor_before},
                {"after", start},
                {"peek", *peek},
                {"unread", (*counts) ? (*counts)->unread : 0},
                {"mentionUnread", (*counts) ? (*counts)->mention_unread : 0},
                {"unreadMentions", std::move(mention_list)},
                {"posts", nlohmann::json::array()},
                {"nextCursor", start},
                {"more", page->more},
                {"cursor", cursor_before},
            };
            const auto summary = [&]() {
                const auto& mentions = structured.at("unreadMentions");
                std::string text = "channel read #" + channel->name + ": ";
                if (!mentions.empty())
                {
                    text += std::to_string(mentions.size()) + " unread mention(s) of you first (post ";
                    for (std::size_t i = 0; i < mentions.size() && i < 5; ++i)
                    {
                        text += (i == 0 ? "" : ", ") + std::to_string(mentions[i].at("postId").get<std::int64_t>());
                    }
                    text += mentions.size() > 5 ? ", …); " : "); ";
                }
                text += std::to_string(structured.at("posts").size()) + " post(s) after " + std::to_string(start) + ", nextCursor " +
                    std::to_string(structured.at("nextCursor").get<std::int64_t>()) +
                    (structured.at("more").get<bool>() ? ", more — call again" : ", caught up") +
                    (*peek ? " (peek: cursor not moved)" : ", cursor " + std::to_string(structured.at("cursor").get<std::int64_t>()));
                return text;
            };

            // Budget: a contiguous oldest-first prefix of the page that fits.
            // `reserve` covers the numbers and summary words that change
            // after the posts are chosen. A first post too big on its own is
            // clipped (bodyTruncated + bodyChars) so a read always progresses.
            constexpr std::size_t kReserve = 512;
            std::size_t used = envelope_size(summary(), structured);
            auto& posts = structured.at("posts");
            std::size_t included = 0;
            for (const auto& post : page->posts)
            {
                nlohmann::json item = post_json(post, *key, key->ref, principal_slugs, deps.db);
                std::size_t size = item.dump().size() + 1;
                if (used + size + kReserve > budget)
                {
                    if (included > 0)
                    {
                        break;
                    }
                    const std::size_t original = post.body.size();
                    const std::size_t room = budget > used + kReserve ? budget - used - kReserve : 0;
                    item["bodyTruncated"] = true;
                    item["bodyChars"] = original;
                    std::size_t keep = original;
                    // Each pass cuts at least the overshoot in raw bytes; an
                    // escaped body shrinks by at least as much, so this ends.
                    while (keep > 0 && item.dump().size() + 1 > room)
                    {
                        const std::size_t over = item.dump().size() + 1 - room;
                        keep = keep > over ? keep - over : 0;
                        item["body"] = truncate_utf8_safe(post.body, keep);
                    }
                    size = item.dump().size() + 1;
                }
                used += size;
                posts.push_back(std::move(item));
                ++included;
            }
            if (included > 0)
            {
                structured["nextCursor"] = page->posts[included - 1].post_id;
            }
            if (included < page->posts.size())
            {
                structured["more"] = true;
            }

            if (!*peek && included > 0)
            {
                const std::string channel_id = channel->channel_id;
                const std::int64_t through = page->posts[included - 1].post_id;
                const Storage::ChannelMemberKey member = *key;
                auto marked = run_write_job<std::optional<std::int64_t>>(
                    deps, [&channel_id, &member, through](Storage::Database& db) { return Storage::mark_channel_read(db, channel_id, member, through); });
                if (!marked)
                {
                    return std::unexpected(internal(label, marked.error()));
                }
                if (marked->has_value())
                {
                    structured["cursor"] = **marked;
                    // Reading past a mention acknowledges it.
                    (void)ack_inbound_channel_for_caller(deps, channel_id, **marked, label);
                }
            }

            // Final clamp (should never trigger with kReserve): drop newest
            // posts until the envelope fits; the cursor only ever moved over
            // posts that were INCLUDED before this, so never past a dropped
            // one unless the clamp fires -- then say so.
            while (envelope_size(summary(), structured) > budget && posts.size() > 1)
            {
                posts.erase(posts.size() - 1);
                structured["nextCursor"] = posts.back().at("postId");
                structured["more"] = true;
                structured["clamped"] = true;
            }
            std::string text = summary(); // before the move: argument evaluation order is unspecified
            return tool_result(std::move(text), std::move(structured));
        }

        [[nodiscard]] std::expected<nlohmann::json, Error> channel_join(
            ToolDeps& deps, const Storage::AgentSessionRow& own_row, const nlohmann::json& arguments, const SelfJoinGate& gate,
            std::string_view label)
        {
            auto ref = optional_string(arguments, "channel", label);
            if (!ref)
            {
                return std::unexpected(std::move(ref).error());
            }
            if (ref->empty())
            {
                return std::unexpected(make_invalid_params(std::string(label) + " op=\"join\" requires `channel` (\"#name\")"));
            }
            auto channel = resolve_channel(deps.db, own_row.workspace_id, *ref, label);
            if (!channel)
            {
                return std::unexpected(std::move(channel).error());
            }
            auto key = own_member_key(deps.db, own_row, label);
            if (!key)
            {
                return std::unexpected(std::move(key).error());
            }
            auto membership = find_membership(deps.db, channel->channel_id, *key);
            if (!membership)
            {
                return std::unexpected(internal(label, membership.error()));
            }
            if (membership->has_value())
            {
                // added by a human (or joined earlier) -- nothing to gate.
                return tool_result(
                    "channel join: already a member of #" + channel->name,
                    nlohmann::json{{"op", "join"}, {"channel", channel_json(*channel)}, {"joined", false}, {"alreadyMember", true}});
            }
            if (auto allowed = gate(); !allowed)
            {
                return std::unexpected(std::move(allowed).error());
            }
            if (!channel->archived_at.empty())
            {
                return std::unexpected(archived_error(label, *channel));
            }
            const std::string channel_id = channel->channel_id;
            const Storage::ChannelMemberKey member = *key;
            auto joined = run_write_job<bool>(
                deps, [&channel_id, &member](Storage::Database& db) { return Storage::join_channel(db, channel_id, member); });
            if (!joined)
            {
                return std::unexpected(internal(label, joined.error()));
            }
            // The join keeps undelivered mentions unread (the
            // cursor starts before the earliest one) -- say how many.
            auto counts = Storage::channel_unread_counts(deps.db, channel_id, member);
            if (!counts)
            {
                return std::unexpected(internal(label, counts.error()));
            }
            const std::int64_t mention_unread = counts->has_value() ? (*counts)->mention_unread : 0;
            const std::int64_t unread = counts->has_value() ? (*counts)->unread : 0;
            std::string text = !*joined ? "channel join: already a member of #" + channel->name
                : mention_unread > 0
                ? "channel join: joined #" + channel->name + " — " + std::to_string(mention_unread) +
                    " earlier mention(s) of you stay unread; read them with op=\"read\""
                : "channel join: joined #" + channel->name + " — new posts from now on count as unread";
            return tool_result(std::move(text),
                nlohmann::json{{"op", "join"}, {"channel", channel_json(*channel)}, {"joined", *joined}, {"alreadyMember", !*joined},
                    {"unread", unread}, {"mentionUnread", mention_unread}});
        }

        [[nodiscard]] std::expected<nlohmann::json, Error> channel_leave(
            ToolDeps& deps, const Storage::AgentSessionRow& own_row, const nlohmann::json& arguments, std::string_view label)
        {
            auto ref = optional_string(arguments, "channel", label);
            if (!ref)
            {
                return std::unexpected(std::move(ref).error());
            }
            if (ref->empty())
            {
                return std::unexpected(make_invalid_params(std::string(label) + " op=\"leave\" requires `channel` (\"#name\")"));
            }
            auto channel = resolve_channel(deps.db, own_row.workspace_id, *ref, label);
            if (!channel)
            {
                return std::unexpected(std::move(channel).error());
            }
            auto key = own_member_key(deps.db, own_row, label);
            if (!key)
            {
                return std::unexpected(std::move(key).error());
            }
            const std::string channel_id = channel->channel_id;
            const Storage::ChannelMemberKey member = *key;
            auto left = run_write_job<bool>(
                deps, [&channel_id, &member](Storage::Database& db) { return Storage::leave_channel(db, channel_id, member); });
            if (!left)
            {
                return std::unexpected(internal(label, left.error()));
            }
            return tool_result(*left ? "channel leave: left #" + channel->name : "channel leave: was not a member of #" + channel->name,
                               nlohmann::json{{"op", "leave"}, {"channel", channel_json(*channel)}, {"left", *left}});
        }

        struct CreateOutcome
        {
            Storage::CreateChannelStatus status{};
            std::optional<Storage::ChannelRecord> channel;
        };

        [[nodiscard]] std::expected<nlohmann::json, Error> channel_create(
            ToolDeps& deps, const Storage::AgentSessionRow& own_row, const nlohmann::json& arguments, const SelfJoinGate& gate,
            std::string_view label)
        {
            // Gate BEFORE argument checks, so a refused role always reads
            // the same refusal regardless of its args (message's own rule).
            if (auto allowed = gate(); !allowed)
            {
                return std::unexpected(std::move(allowed).error());
            }
            auto ref = optional_string(arguments, "channel", label);
            if (!ref)
            {
                return std::unexpected(std::move(ref).error());
            }
            auto topic = optional_string(arguments, "topic", label);
            if (!topic)
            {
                return std::unexpected(std::move(topic).error());
            }
            std::string name = *ref;
            if (!name.empty() && name.front() == '#')
            {
                name.erase(0, 1);
            }
            if (!Storage::is_valid_channel_name(name))
            {
                return std::unexpected(make_invalid_params(
                    std::string(label) + " op=\"create\": `channel` must be a new channel name (\"#name\": lowercase letters, digits "
                    "and '-', starting with a letter or digit, at most " + std::to_string(Storage::kChannelNameMaxLength) +
                    " characters) — got \"" + *ref + "\""));
            }
            auto key = own_member_key(deps.db, own_row, label);
            if (!key)
            {
                return std::unexpected(std::move(key).error());
            }
            const Storage::ChannelMemberKey member = *key;
            const std::int64_t workspace_id = own_row.workspace_id;
            const std::optional<std::int64_t> creator = own_row.author_id; // the principal this session acts through
            const std::string& topic_text = *topic;
            // Channel + the creating session's membership: one transaction
            // (neither store call opens its own).
            auto created = run_write_job<CreateOutcome>(deps, [&](Storage::Database& db) -> std::expected<CreateOutcome, Error> {
                auto transaction = Storage::Transaction::begin(db);
                if (!transaction)
                {
                    return std::unexpected(transaction.error());
                }
                auto result = Storage::create_channel(db, workspace_id, name, topic_text, creator);
                if (!result)
                {
                    return std::unexpected(result.error());
                }
                if (result->status != Storage::CreateChannelStatus::Created)
                {
                    return CreateOutcome{.status = result->status, .channel = std::nullopt};
                }
                if (auto joined = Storage::join_channel(db, result->channel->channel_id, member); !joined)
                {
                    return std::unexpected(joined.error());
                }
                if (auto committed = transaction->commit(); !committed)
                {
                    return std::unexpected(committed.error());
                }
                return CreateOutcome{.status = result->status, .channel = result->channel};
            });
            if (!created)
            {
                return std::unexpected(internal(label, created.error()));
            }
            if (created->status == Storage::CreateChannelStatus::NameTaken)
            {
                return std::unexpected(make_invalid_params(std::string(label) + " op=\"create\": #" + name +
                                                           " already exists in this workspace (possibly archived) — op=\"join\" it instead"));
            }
            if (created->status != Storage::CreateChannelStatus::Created || !created->channel)
            {
                return std::unexpected(make_invalid_params(std::string(label) + " op=\"create\": \"" + name + "\" was refused as a channel name"));
            }
            return tool_result("channel create: #" + name + " created; this session is its first member",
                               nlohmann::json{{"op", "create"}, {"channel", channel_json(*created->channel)}, {"joined", true}});
        }

        struct PostOutcome
        {
            bool not_member{};
            Storage::AppendChannelPostResult result;
        };
    } // namespace

    std::expected<std::vector<std::string>, Error> parse_mentions_argument(const nlohmann::json& arguments, std::string_view label)
    {
        std::vector<std::string> out;
        if (!arguments.contains("mentions") || arguments.at("mentions").is_null())
        {
            return out;
        }
        const auto& items = arguments.at("mentions");
        if (!items.is_array() || items.size() > Storage::kMaxMentionTokens)
        {
            return std::unexpected(make_invalid_params(
                std::string(label) + ": `mentions` must be an array of at most " + std::to_string(Storage::kMaxMentionTokens) +
                " strings — \"alice\" / \"@alice\" for a person, \"s:<session-id-prefix>\" for an agent"));
        }
        for (const auto& item : items)
        {
            if (!item.is_string() || item.get<std::string>().empty())
            {
                return std::unexpected(make_invalid_params(std::string(label) + ": every `mentions` entry must be a non-empty string"));
            }
            out.push_back(item.get<std::string>());
        }
        return out;
    }

    std::expected<std::optional<std::int64_t>, Error> parse_reply_to_argument(const nlohmann::json& arguments, std::string_view label)
    {
        auto value = optional_integer(arguments, "replyTo", label);
        if (!value)
        {
            return std::unexpected(std::move(value).error());
        }
        if (value->has_value() && **value <= 0)
        {
            return std::unexpected(make_invalid_params(std::string(label) + ": `replyTo` must be a positive post id"));
        }
        return value;
    }

    std::expected<nlohmann::json, Error> post_to_channel(
        ToolDeps& deps, const Storage::AgentSessionRow& own_row, std::string_view to, const std::string& text,
        const std::vector<std::string>& mentions, std::optional<std::int64_t> reply_to, nlohmann::json dropped_attachments,
        std::vector<Storage::ChannelAttachmentInput> attachments, std::string_view label)
    {
        auto channel = resolve_channel(deps.db, own_row.workspace_id, to, label);
        if (!channel)
        {
            return std::unexpected(std::move(channel).error());
        }
        auto key = own_member_key(deps.db, own_row, label);
        if (!key)
        {
            return std::unexpected(std::move(key).error());
        }
        const std::string channel_id = channel->channel_id;
        const Storage::ChannelMemberKey member = *key;
        const Storage::ChannelPostAuthor author{
            .kind = Storage::ChannelMemberKind::Session,
            .principal_id = std::nullopt,
            .session_id = own_row.session_id,
            .role = own_row.role,
            .title = own_row.title,
            .device_id = {},
        };
        // Membership is checked inside the SAME job as the post, so a leave
        // can never slip between the check and the write.
        auto posted = run_write_job<PostOutcome>(deps, [&](Storage::Database& db) -> std::expected<PostOutcome, Error> {
            auto membership = find_membership(db, channel_id, member);
            if (!membership)
            {
                return std::unexpected(membership.error());
            }
            if (!membership->has_value())
            {
                return PostOutcome{.not_member = true, .result = {}};
            }
            auto appended = Storage::append_channel_post(db, channel_id, author, text, reply_to, mentions, attachments);
            if (!appended)
            {
                return std::unexpected(appended.error());
            }
            return PostOutcome{.not_member = false, .result = std::move(*appended)};
        });
        if (!posted)
        {
            return std::unexpected(internal(label, posted.error()));
        }
        if (posted->not_member)
        {
            return std::unexpected(not_member_error(label, *channel));
        }
        const auto& result = posted->result;
        switch (result.status)
        {
        case Storage::AppendChannelPostStatus::Posted:
            break;
        case Storage::AppendChannelPostStatus::Archived:
            return std::unexpected(archived_error(label, *channel));
        case Storage::AppendChannelPostStatus::EmptyBody:
            return std::unexpected(make_invalid_params(std::string(label) + " requires a non-empty `text`"));
        case Storage::AppendChannelPostStatus::BadReplyTo:
            return std::unexpected(make_invalid_params(
                std::string(label) + ": `replyTo` " + std::to_string(reply_to.value_or(0)) + " names no post of #" + channel->name));
        case Storage::AppendChannelPostStatus::UnknownChannel:
            return std::unexpected(make_invalid_params(std::string(label) + ": #" + channel->name + " no longer exists"));
        case Storage::AppendChannelPostStatus::UnknownAuthor:
            return std::unexpected(make_internal_error(std::string(label) + ": the post's author (this session) was not found"));
        }
        // Wake the live member sessions it mentions (after
        // the commit, dispatch_mutex_ released), then acknowledge this
        // session's own unacked mentions in the channel -- posting there answers them.
        std::vector<channel_delivery::MentionDelivery> delivered;
        {
            UnlockForSlowIo unlocked(deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms, deps.dispatch_holder_for_caller);
            delivered =
                channel_delivery::deliver_channel_post_mentions(deps.write_queue, *channel, posted->result, channel_delivery::tool_waker(deps));
        }
        (void)ack_inbound_channel_for_caller(deps, channel->channel_id, std::nullopt, label);

        nlohmann::json principals = nlohmann::json::array();
        for (const auto& target : result.principal_targets)
        {
            principals.push_back({{"principalId", target.principal_id}, {"slug", target.slug}});
        }
        nlohmann::json sessions = nlohmann::json::array();
        for (const auto& target : result.session_targets)
        {
            nlohmann::json delivery = nullptr; // What the wake recorded
            for (const auto& mention : result.post->mentions)
            {
                if (mention.target.kind == Storage::ChannelMemberKind::Session && mention.target.ref == target.lineage_id)
                {
                    delivery = Storage::channel_mention_delivery_text(mention.delivery);
                }
            }
            // A self-mention is skipped on purpose (the stored
            // row says 'none'); name it instead of looking like a lost wake.
            if (std::ranges::any_of(delivered, [&target](const channel_delivery::MentionDelivery& entry) {
                    return entry.lineage_id == target.lineage_id && entry.detail == channel_delivery::kSelfMentionDetail;
                }))
            {
                delivery = "self";
            }
            sessions.push_back({{"sessionId", target.session_id}, {"lineageId", target.lineage_id}, {"delivery", std::move(delivery)}});
        }
        nlohmann::json non_members = nlohmann::json::array();
        for (const auto& target : result.non_member_sessions)
        {
            non_members.push_back({{"sessionId", target.session_id}, {"lineageId", target.lineage_id}});
        }
        nlohmann::json ambiguous = nlohmann::json::array();
        for (const auto& entry : result.ambiguous)
        {
            ambiguous.push_back({{"token", entry.token}, {"sessionIds", entry.session_ids}});
        }
        nlohmann::json structured{
            {"to", "#" + channel->name},
            {"channelId", channel->channel_id},
            {"postId", result.post->post_id},
            {"createdAt", result.post->created_at},
            {"mentions",
             nlohmann::json{
                 {"principals", std::move(principals)},
                 {"sessions", std::move(sessions)},
                 {"nonMemberSessions", std::move(non_members)},
                 {"unresolved", result.unresolved},
                 {"ambiguous", std::move(ambiguous)},
             }},
            {"droppedAttachments", std::move(dropped_attachments)},
            {"attachments", channel_attachments::attachments_json(*result.post)},
        };
        if (reply_to)
        {
            structured["replyTo"] = *reply_to;
        }
        nlohmann::json reply = tool_result(
            "message: posted to #" + channel->name + " (post " + std::to_string(result.post->post_id) + ")", std::move(structured));
        if (!result.non_member_sessions.empty())
        {
            append_result_warning(reply, std::to_string(result.non_member_sessions.size()) +
                                             " mentioned session(s) are not members of #" + channel->name +
                                             ": recorded, never delivered (a session is only reached in channels it belongs to)");
        }
        return reply;
    }

    std::expected<nlohmann::json, Error> handle_channel_action(
        ToolDeps& deps, const Storage::AgentSessionRow& own_row, const nlohmann::json& arguments, const SelfJoinGate& self_join_gate,
        std::string_view label)
    {
        auto op = optional_string(arguments, "op", label);
        if (!op)
        {
            return std::unexpected(std::move(op).error());
        }
        if (*op == "list")
        {
            return channel_list(deps, own_row, arguments, label);
        }
        if (*op == "read")
        {
            return channel_read(deps, own_row, arguments, label);
        }
        if (*op == "join")
        {
            return channel_join(deps, own_row, arguments, self_join_gate, label);
        }
        if (*op == "leave")
        {
            return channel_leave(deps, own_row, arguments, label);
        }
        if (*op == "create")
        {
            return channel_create(deps, own_row, arguments, self_join_gate, label);
        }
        return std::unexpected(make_invalid_params(
            std::string(label) + " requires `op`: \"list\", \"read\", \"join\", \"leave\" or \"create\"" +
            (op->empty() ? std::string{} : " — got \"" + *op + "\"")));
    }

    std::expected<Storage::ResolvedMentions, Error> resolve_thread_mentions(
        Storage::Database& db, std::int64_t workspace_id, std::string_view text, const std::vector<std::string>& mentions)
    {
        return Storage::resolve_mentions(db, workspace_id, text, mentions);
    }

    ThreadMentionOutcome add_thread_mention_participants(
        Storage::Database& db, std::string_view thread_id, const Storage::ResolvedMentions& resolved)
    {
        ThreadMentionOutcome outcome;
        outcome.any_token = !resolved.principals.empty() || !resolved.sessions.empty() || !resolved.unresolved.empty();
        for (const auto& principal : resolved.principals)
        {
            ThreadMentionParticipant row{.principal_id = principal.principal_id, .slug = principal.slug, .added = false};
            auto added = Storage::add_thread_participant(
                db, thread_id, principal.principal_id, Storage::ThreadParticipantAddedBy::Mention, std::nullopt);
            if (added)
            {
                row.added = *added;
            }
            else
            {
                outcome.warnings.push_back("@" + principal.slug + " was not added to the thread (" + added.error().message +
                                           ") — the message itself was delivered");
            }
            outcome.participants.push_back(std::move(row));
        }
        for (const auto& session : resolved.sessions)
        {
            outcome.ignored_session_tokens.push_back("@s:" + session.session_id);
        }
        for (const auto& token : resolved.unresolved)
        {
            if (token.starts_with("@s:"))
            {
                outcome.ignored_session_tokens.push_back(token);
            }
            else
            {
                outcome.unresolved.push_back(token);
            }
        }
        if (!outcome.ignored_session_tokens.empty())
        {
            outcome.warnings.push_back(
                "@s: mentions are ignored in a thread message (" + std::to_string(outcome.ignored_session_tokens.size()) +
                ") — a thread belongs to one agent lineage; reach another agent with orchestrator send or a channel post");
        }
        return outcome;
    }

    nlohmann::json thread_mentions_json(const ThreadMentionOutcome& outcome)
    {
        nlohmann::json participants = nlohmann::json::array();
        for (const auto& row : outcome.participants)
        {
            participants.push_back({{"principalId", row.principal_id}, {"slug", row.slug}, {"added", row.added}});
        }
        return nlohmann::json{
            {"participants", std::move(participants)},
            {"unresolved", outcome.unresolved},
            {"ignoredSessionMentions", outcome.ignored_session_tokens},
        };
    }
} // namespace kaarne::Mcp::Tools::session_channels
