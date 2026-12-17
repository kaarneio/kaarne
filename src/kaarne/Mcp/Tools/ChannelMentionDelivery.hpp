// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// Mention-only wake: waking the SESSIONS a
// channel post @mentions. Humans are never reached from here (the events/
// push path and the mention badge do that).
//
// One function, two callers: the human post route (ApiRoutes.cpp, POST
// /api/channels/:ch/posts) and the agent post path (SessionChannels.cpp,
// session(action="message", to="#name")). Both call it AFTER the post's
// write_queue job committed, with dispatch_mutex_ released.
//
// Per mentioned session (append_channel_post's result, Storage/ChannelStore):
//   * not a member  -> nothing here: the store already wrote delivery='none'
//                      and listed it in non_member_sessions (an
//                      AGENT's mention never adds anyone, no wake). A HUMAN's
//                      mention of a non-member made it a member in the post's
//                      own transaction (joined_sessions), so it
//                      arrives here as a member target like any other.
//   * member, the post's own author lineage (a self-mention) -> 'none'.
//   * member whose lineage HEAD (the newest rotation iteration) has a live
//     process -> queued to that head with MessageOrigin{from, channel_id,
//     post_id}; delivery='queued'. A waiting head gets it in its wait result
//     (channelId/postId); an idle one starts a turn with it; a mid-turn one
//     gets it at the next turn boundary -- AgentSessionRegistry::queue_message.
//   * member with no live process (exited, killed, never started) -> nothing
//     is queued; delivery stays 'no_live_session' (what the store wrote).
//     The successor brief lists the lineage's unread mentions
//     (ContextRotation) and op=read pulls them any time.
//   notify='all' is not a code path (v1).
//
// LOCK DISCIPLINE: the caller holds NO lock (dispatch_mutex_ released). Two
// write_queue jobs, Storage only: one reads what delivery needs (lineage
// heads, the author label), one writes the delivery column. Every waker call
// (registry or daemon proxy) runs between them, never inside a job, so a
// writer job never touches AgentSessionRegistry and nothing under the
// registry's mutex_ waits on the writer.

#include "kaarne/Error.hpp"
#include "kaarne/Orchestrator/AgentSessionRegistry.hpp"
#include "kaarne/Storage/ChannelStore.hpp"
#include "kaarne/Storage/WriteQueue.hpp"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace kaarne::Mcp
{
    struct ToolDeps;
} // namespace kaarne::Mcp

namespace kaarne::Mcp::Tools::channel_delivery
{
    // The excerpt of the post body the wake text carries (UTF-8 safe).
    inline constexpr std::size_t kMentionExcerptMaxBytes = 1200;

    // The two things delivery needs from "the live sessions": is a process
    // holding this session, and hand it a message. Production wakers below;
    // tests may pass their own.
    struct MentionWaker
    {
        std::function<std::expected<bool, Error>(const std::string& session_id)> is_live;
        std::function<std::expected<void, Error>(
            const std::string& session_id, const std::string& text, const Orchestrator::AgentSessionRegistry::MessageOrigin& origin)>
            queue;
    };

    // In-process: a registry that owns the session processes (the daemon's;
    // the dashboard post route). Live = registered and Running. A null
    // registry is never live.
    [[nodiscard]] MentionWaker registry_waker(Orchestrator::AgentSessionRegistry* registry);

    // A session-tool call: proxied to the daemon when this is a nested
    // per-session kaarne.exe with daemon coordinates (proxy_status /
    // proxy_queue_message -- text, `from` and the
    // channel/post ids, so the target's wait result and its "inbound:" row
    // carry them and its read/post acknowledges it), else the local registry
    // exactly like registry_waker.
    [[nodiscard]] MentionWaker tool_waker(ToolDeps& deps);

    // MentionDelivery::detail of a self-mention: the post's own author
    // lineage mentioned itself -- deliberately never woken (delivery 'none'
    // on the row); a reply may name it "self".
    inline constexpr std::string_view kSelfMentionDetail = "self-mention";

    struct MentionDelivery
    {
        std::string lineage_id;         // the channel member (channel_mention.target_ref)
        std::string session_id;         // the lineage head a wake was attempted on ("" = none)
        Storage::ChannelMentionDelivery delivery{};
        std::string detail;             // why not queued (log/diagnostic), "" when queued
    };

    // The agent-bound wake text: the untrusted-channel-message prefix (one
    // line naming author, channel, post and how to read/answer) followed by
    // the post excerpt. Never parsed back.
    [[nodiscard]] std::string mention_wake_text(
        std::string_view author_label, std::string_view channel_name, std::string_view channel_id, std::int64_t post_id,
        std::string_view body);

    // See the header comment. `posted` must be a Posted result; its
    // post->mentions delivery values are updated in place to what was
    // recorded, so a caller rendering the post afterwards shows the truth.
    // Best-effort by design: the post already committed, so a failure is
    // logged and reported per target, never an error to the poster.
    std::vector<MentionDelivery> deliver_channel_post_mentions(
        Storage::WriteQueue& write_queue, const Storage::ChannelRecord& channel, Storage::AppendChannelPostResult& posted,
        const MentionWaker& waker);
} // namespace kaarne::Mcp::Tools::channel_delivery
