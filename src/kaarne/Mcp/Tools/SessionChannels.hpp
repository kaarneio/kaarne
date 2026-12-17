// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// Public channels, mention-only wake, session membership and one mention
// grammar -- the agent side of channels and
// of thread mentions, kept out of ToolsMemory.cpp's memory region:
//
//   session(action="message", to="#name", text, mentions?, replyTo?)
//       -> post_to_channel: posts in a channel of the caller's OWN workspace;
//          the caller's lineage must be a member (no user-messaging gate --
//          a session a human added may post).
//   session(action="message", to="user", text, mentions?)
//       -> resolve_thread_mentions + add_thread_mention_participants, both
//          run INSIDE write_user_message's one write_queue job: every
//          resolved human becomes a message_thread_participant
//          (added_by='mention', adder NULL = the session); @s: mentions are
//          ignored with a warning (a thread belongs to one lineage).
//   session(action="channel", op=list|read|join|leave|create)
//       -> handle_channel_action. create, and join when not yet a member,
//          need the caller's self-join gate (require_message_users_allowed:
//          kRoleCapMessageUsers or can_notify_users); a session a human
//          already added is a member and needs nothing more.
//
// LOCK DISCIPLINE: reads run on deps.db under the caller's dispatch_mutex_
// (as every gate read of the session tool does); every write is ONE
// deps.write_queue job (Storage only) waited on under UnlockForSlowIo. No
// AgentSessionRegistry call in this file: waking a mentioned session is
// Tools::channel_delivery's job (ChannelMentionDelivery.hpp), called after the
// post's job committed, with dispatch_mutex_ released.

#include "kaarne/Error.hpp"
#include "kaarne/Mcp/ToolDeps.hpp"
#include "kaarne/Storage/AgentSessionStore.hpp"
#include "kaarne/Storage/ChannelStore.hpp"
#include "kaarne/Storage/Database.hpp"
#include "kaarne/Storage/MentionResolver.hpp"

#include <nlohmann/json.hpp>

#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace kaarne::Mcp::Tools::session_channels
{
    // op=read / op=list output bounds (the tool-output-bounds discipline:
    // 24 KB default and ceiling, a page of at most 50 posts).
    inline constexpr std::size_t kChannelReadMaxChars = 24 * 1024;
    inline constexpr std::size_t kChannelReadMinChars = 2 * 1024;
    inline constexpr int kChannelReadDefaultLimit = 20;
    inline constexpr std::size_t kChannelListMax = 200;

    // `mentions` (optional): an array of strings in the mention grammar
    // ("alice", "@alice", "s:9f3c"). Absent/null = empty.
    [[nodiscard]] std::expected<std::vector<std::string>, Error> parse_mentions_argument(
        const nlohmann::json& arguments, std::string_view label);

    // `replyTo` (optional): a positive integer post id. Absent/null = nullopt.
    [[nodiscard]] std::expected<std::optional<std::int64_t>, Error> parse_reply_to_argument(
        const nlohmann::json& arguments, std::string_view label);

    // true when `to` names a channel: a leading '#' is always a channel.
    [[nodiscard]] inline bool is_channel_target(std::string_view to) noexcept
    {
        return !to.empty() && to.front() == '#';
    }

    // message(to="#name"|"#chn_<id>"): the post, its mention rows and the
    // membership check in one write_queue job. `dropped_attachments` is the
    // message handler's own droppedAttachments array, echoed in the reply.
    // `attachments`: the decoded files that passed the caps
    // (ChannelAttachments.hpp), stored with the post in the same job; the reply
    // lists them under `attachments`.
    [[nodiscard]] std::expected<nlohmann::json, Error> post_to_channel(
        ToolDeps& deps, const Storage::AgentSessionRow& own_row, std::string_view to, const std::string& text,
        const std::vector<std::string>& mentions, std::optional<std::int64_t> reply_to, nlohmann::json dropped_attachments,
        std::vector<Storage::ChannelAttachmentInput> attachments, std::string_view label);

    using SelfJoinGate = std::function<std::expected<void, Error>()>;

    // session(action="channel"): dispatches on `op`.
    [[nodiscard]] std::expected<nlohmann::json, Error> handle_channel_action(
        ToolDeps& deps, const Storage::AgentSessionRow& own_row, const nlohmann::json& arguments, const SelfJoinGate& self_join_gate,
        std::string_view label);

    // ---- thread mentions (message to="user") ----

    struct ThreadMentionParticipant
    {
        std::int64_t principal_id{};
        std::string slug;
        bool added{};      // false = already a participant (its row kept), or the write failed (see warnings)
    };

    struct ThreadMentionOutcome
    {
        bool any_token{}; // the text or mentions[] carried at least one mention token
        std::vector<ThreadMentionParticipant> participants;
        std::vector<std::string> unresolved;             // tokens that stayed plain text (never @s:)
        std::vector<std::string> ignored_session_tokens; // @s: tokens, resolved or not -- never a row
        std::vector<std::string> warnings;
    };

    // Runs the shared resolver on `db` -- call it INSIDE the write job,
    // before the thread message is written, so the participant rows written
    // after it see exactly what was resolved (no writer interleaves).
    [[nodiscard]] std::expected<Storage::ResolvedMentions, Error> resolve_thread_mentions(
        Storage::Database& db, std::int64_t workspace_id, std::string_view text, const std::vector<std::string>& mentions);

    // Inside the same job, after the message landed: one participant row per
    // resolved human (added_by='mention', added_by_principal_id NULL). A row
    // that fails to write becomes a warning, never an error -- the message
    // already committed, and an error would invite a duplicate resend.
    [[nodiscard]] ThreadMentionOutcome add_thread_mention_participants(
        Storage::Database& db, std::string_view thread_id, const Storage::ResolvedMentions& resolved);

    // {participants:[{principalId, slug, added}], unresolved:[...], ignoredSessionMentions:[...]}
    [[nodiscard]] nlohmann::json thread_mentions_json(const ThreadMentionOutcome& outcome);
} // namespace kaarne::Mcp::Tools::session_channels
