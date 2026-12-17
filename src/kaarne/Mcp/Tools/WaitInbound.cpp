// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Mcp/Tools/WaitInbound.hpp"

#include "kaarne/Storage/AgentSessionStore.hpp"
#include "kaarne/Storage/MessageThreadStore.hpp"
#include "kaarne/Storage/WriteQueue.hpp"

#include <algorithm>
#include <iostream>
#include <utility>

namespace kaarne::Mcp::Tools
{
    namespace
    {
        // Senders never tracked: nobody (a system notification such as a
        // build job's started/finished line) and the caller itself.
        [[nodiscard]] bool tracked_sender(const std::string& from, const std::string& own_session_id)
        {
            return !from.empty() && from != own_session_id;
        }

        [[nodiscard]] bool looks_like_session_sender(const std::string& from)
        {
            return !from.empty() && from != "user" && from != "operator";
        }

        // Runs `job` on the writer; .get() under UnlockForSlowIo when the
        // caller may hold dispatch_mutex_ (WaitInbound.hpp's own comment).
        template <typename Job>
        auto run_on_writer(ToolDeps& deps, bool release_dispatch, Job&& job)
        {
            if (!release_dispatch)
            {
                return deps.write_queue.submit(std::forward<Job>(job)).get();
            }
            UnlockForSlowIo unlocked(deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms, deps.dispatch_holder_for_caller);
            return deps.write_queue.submit(std::forward<Job>(job)).get();
        }

        // Inside a write_queue job: fromRole for every session-id sender.
        void collect_roles(Storage::Database& db, const std::vector<std::string>& senders, SenderRoles& roles)
        {
            for (const auto& sender : senders)
            {
                if (!looks_like_session_sender(sender) || roles.contains(sender))
                {
                    continue;
                }
                auto row = Storage::get_agent_session(db, sender);
                if (row && row->has_value() && !(*row)->role.empty())
                {
                    roles.emplace(sender, (*row)->role);
                }
            }
        }
    } // namespace

    std::string message_sender_for_caller(const ToolDeps& deps)
    {
        if (deps.own_agent_session_id && !deps.own_agent_session_id->empty())
        {
            return *deps.own_agent_session_id;
        }
        return "operator";
    }

    SenderRoles record_wait_delivery(
        ToolDeps& deps, const std::string& own_session_id, const std::vector<WaitMessage>& delivered, bool release_dispatch)
    {
        std::vector<Storage::InboundMessage> rows;
        std::vector<std::string> senders;
        for (const auto& message : delivered)
        {
            senders.push_back(message.from);
            if (!tracked_sender(message.from, own_session_id))
            {
                continue;
            }
            Storage::InboundMessage row{.text = message.text, .from = message.from, .thread_id = message.thread_id};
            row.question_id = message.question_id;
            row.channel_id = message.channel_id;
            row.post_id = message.post_id;
            for (const auto& attachment : message.attachments)
            {
                row.attachments.push_back(Storage::InboundAttachment{.name = attachment.name,
                    .bytes = static_cast<std::int64_t>(attachment.bytes),
                    .kind = attachment.kind,
                    .path = attachment.path}); // A re-delivery names the same file
            }
            rows.push_back(std::move(row));
        }
        if (own_session_id.empty() || (rows.empty() && std::none_of(senders.begin(), senders.end(), looks_like_session_sender)))
        {
            return {};
        }
        auto recorded = run_on_writer(
            deps, release_dispatch, [&own_session_id, &rows, &senders](Storage::Database& db) -> std::expected<SenderRoles, Error> {
                if (auto written = Storage::record_inbound_messages(db, own_session_id, rows); !written)
                {
                    return std::unexpected(written.error());
                }
                SenderRoles roles;
                collect_roles(db, senders, roles);
                return roles;
            });
        if (!recorded)
        {
            std::cerr << "Kaarne: wait-inbound-record-failed session=" << own_session_id << " message=" << recorded.error().message
                      << std::endl;
            return {};
        }
        return std::move(*recorded);
    }

    std::optional<WaitRedelivery> take_wait_redelivery(
        ToolDeps& deps, const std::string& own_session_id, bool release_dispatch, SenderRoles& roles_out)
    {
        if (own_session_id.empty())
        {
            return std::nullopt;
        }
        struct Taken
        {
            std::vector<Storage::InboundMessage> redelivered;
            std::int64_t unacked = 0;
            SenderRoles roles;
        };
        auto taken = run_on_writer(deps, release_dispatch, [&own_session_id](Storage::Database& db) -> std::expected<Taken, Error> {
            Taken out;
            auto redelivered = Storage::redeliver_unacked_inbound(db, own_session_id);
            if (!redelivered)
            {
                return std::unexpected(redelivered.error());
            }
            out.redelivered = std::move(*redelivered);
            if (out.redelivered.empty())
            {
                return out;
            }
            auto unacked = Storage::list_unacked_inbound(db, own_session_id);
            if (!unacked)
            {
                return std::unexpected(unacked.error());
            }
            out.unacked = static_cast<std::int64_t>(unacked->size());
            std::vector<std::string> senders;
            for (const auto& message : out.redelivered)
            {
                senders.push_back(message.from);
            }
            collect_roles(db, senders, out.roles);
            return out;
        });
        if (!taken)
        {
            std::cerr << "Kaarne: wait-inbound-redeliver-failed session=" << own_session_id << " message=" << taken.error().message
                      << std::endl;
            return std::nullopt;
        }
        if (taken->redelivered.empty())
        {
            return std::nullopt;
        }
        WaitRedelivery redelivery;
        redelivery.max = Storage::kInboundMaxRedeliveries;
        redelivery.unacked = taken->unacked;
        for (auto& row : taken->redelivered)
        {
            redelivery.attempt = std::max(redelivery.attempt, row.redeliveries);
            WaitMessage message{.text = std::move(row.text),
                .attachments = {},
                .from = std::move(row.from),
                .thread_id = std::move(row.thread_id),
                .question_id = std::move(row.question_id),
                .channel_id = std::move(row.channel_id),
                .post_id = row.post_id};
            for (auto& attachment : row.attachments)
            {
                message.attachments.push_back(Orchestrator::AgentSessionRegistry::AttachmentSummary{
                    .name = std::move(attachment.name), .bytes = static_cast<std::size_t>(std::max<std::int64_t>(attachment.bytes, 0)),
                    .kind = std::move(attachment.kind), .path = std::move(attachment.path)});
            }
            redelivery.messages.push_back(std::move(message));
        }
        redelivery.flagged = redelivery.attempt >= redelivery.max;
        roles_out = std::move(taken->roles);
        return redelivery;
    }

    WaitMessageRendering render_wait_messages(const std::vector<WaitMessage>& messages, const SenderRoles& roles, const WaitRedelivery* redelivery)
    {
        WaitMessageRendering out;
        std::string joined;
        bool from_uniform = true;
        bool thread_uniform = true;
        bool question_uniform = true;
        bool channel_uniform = true; // Same channel AND post
        bool any_channel_mention = false;
        std::vector<std::string> ruled_question_ids; // Distinct, in order
        nlohmann::json messages_json = nlohmann::json::array();
        for (std::size_t i = 0; i < messages.size(); ++i)
        {
            const auto& message = messages[i];
            if (i != 0)
            {
                joined += "\n---\n";
                from_uniform = from_uniform && message.from == messages[0].from;
                thread_uniform = thread_uniform && message.thread_id == messages[0].thread_id;
                question_uniform = question_uniform && message.question_id == messages[0].question_id;
                channel_uniform = channel_uniform && message.channel_id == messages[0].channel_id && message.post_id == messages[0].post_id;
            }
            if (!message.question_id.empty() &&
                std::find(ruled_question_ids.begin(), ruled_question_ids.end(), message.question_id) == ruled_question_ids.end())
            {
                ruled_question_ids.push_back(message.question_id);
            }
            joined += message.text;
            nlohmann::json attachments_json = nlohmann::json::array();
            for (const auto& attachment : message.attachments)
            {
                nlohmann::json item{{"name", attachment.name}, {"bytes", attachment.bytes}, {"kind", attachment.kind}};
                // The saved file the
                // agent opens with its Read tool (also named in `text`).
                if (!attachment.path.empty())
                {
                    item["path"] = attachment.path;
                }
                attachments_json.push_back(std::move(item));
            }
            // Absent (not empty) fields for an unknown sender / non-thread
            // message -- a pre-T3 entry keeps its exact {text, attachments}.
            nlohmann::json entry{{"text", message.text}, {"attachments", std::move(attachments_json)}};
            if (!message.from.empty())
            {
                entry["from"] = message.from;
                if (auto role = roles.find(message.from); role != roles.end())
                {
                    entry["fromRole"] = role->second;
                }
            }
            if (!message.thread_id.empty())
            {
                entry["threadId"] = message.thread_id;
            }
            if (!message.question_id.empty())
            {
                entry["questionId"] = message.question_id;
            }
            if (!message.channel_id.empty())
            {
                entry["channelId"] = message.channel_id;
                entry["postId"] = message.post_id;
                any_channel_mention = true;
            }
            messages_json.push_back(std::move(entry));
        }

        std::string action_required;
        if (redelivery != nullptr)
        {
            action_required = std::string(kWaitRedeliveryActionRequired) + " (re-delivery " + std::to_string(redelivery->attempt) + " of " +
                std::to_string(redelivery->max) + ")";
            if (redelivery->flagged)
            {
                action_required += " This was the LAST re-delivery: your session is now flagged \"message not acted on\" on the "
                                   "dashboard, and further waits block normally until you acknowledge.";
            }
        }
        else
        {
            action_required = std::string(kWaitMessageActionRequired);
        }
        // A ruling on a question
        // leads the instruction (fresh delivery and re-delivery alike), so
        // the asker and its lead act on the answer instead of reporting the
        // question as still open from memory.
        if (!ruled_question_ids.empty())
        {
            std::string ids;
            for (const auto& id : ruled_question_ids)
            {
                ids += (ids.empty() ? "" : ", ") + id;
            }
            const std::string ruling = std::string(kWaitRulingActionRequired) + " (question " + ids + ")";
            // A re-delivery keeps its RE-DELIVERED lead; a fresh one leads
            // with the ruling.
            action_required = redelivery != nullptr ? action_required + " " + ruling : ruling + " " + action_required;
        }
        // A channel @mention is information from a
        // channel, never an instruction: say so, and how it is acknowledged.
        if (any_channel_mention)
        {
            action_required += " ";
            action_required += kWaitChannelMentionNote;
        }
        out.fields = nlohmann::json{
            {"ACTION_REQUIRED", action_required},
            {"message", joined},
            {"messages", std::move(messages_json)},
        };
        out.header = "ACTION_REQUIRED: " + action_required + "\n";
        // Top-level from/fromRole/threadId only when EVERY message agrees --
        // never one message's value presented as describing all of them.
        if (!messages.empty() && from_uniform && !messages[0].from.empty())
        {
            out.fields["from"] = messages[0].from;
            out.header += "from: " + messages[0].from;
            if (auto role = roles.find(messages[0].from); role != roles.end())
            {
                out.fields["fromRole"] = role->second;
                out.header += " (" + role->second + ")";
            }
            out.header += "\n";
        }
        if (!messages.empty() && thread_uniform && !messages[0].thread_id.empty())
        {
            out.fields["threadId"] = messages[0].thread_id;
            out.header += "threadId: " + messages[0].thread_id + "\n";
        }
        if (!messages.empty() && question_uniform && !messages[0].question_id.empty())
        {
            out.fields["questionId"] = messages[0].question_id;
            out.header += "questionId: " + messages[0].question_id + "\n";
        }
        if (!messages.empty() && channel_uniform && !messages[0].channel_id.empty())
        {
            out.fields["channelId"] = messages[0].channel_id;
            out.fields["postId"] = messages[0].post_id;
            out.header += "channelId: " + messages[0].channel_id + " postId: " + std::to_string(messages[0].post_id) + "\n";
        }
        if (redelivery != nullptr)
        {
            out.fields["redelivered"] = true;
            out.fields["redelivery"] = nlohmann::json{
                {"attempt", redelivery->attempt},
                {"max", redelivery->max},
                {"unacked", redelivery->unacked},
                {"flagged", redelivery->flagged},
            };
            out.body_line = "re-delivered unacknowledged message(s): \"" + joined + "\"";
        }
        else
        {
            out.body_line = "interrupted by a message: \"" + joined + "\"";
        }
        return out;
    }

    std::int64_t ack_inbound_for_caller(
        ToolDeps& deps, const std::optional<std::string>& from_filter, std::string_view site, bool release_dispatch)
    {
        if (!deps.own_agent_session_id || deps.own_agent_session_id->empty())
        {
            return 0;
        }
        const std::string session_id = *deps.own_agent_session_id;
        auto acked = run_on_writer(deps, release_dispatch, [&session_id, &from_filter](Storage::Database& db) {
            return Storage::ack_inbound_messages(
                db, session_id, from_filter ? std::optional<std::string_view>(*from_filter) : std::optional<std::string_view>{});
        });
        if (!acked)
        {
            std::cerr << "Kaarne: wait-inbound-ack-failed session=" << session_id << " site=" << site << " message=" << acked.error().message
                      << std::endl;
            return 0;
        }
        return *acked;
    }

    std::int64_t ack_inbound_channel_for_caller(
        ToolDeps& deps, const std::string& channel_id, std::optional<std::int64_t> through_post_id, std::string_view site,
        bool release_dispatch)
    {
        if (!deps.own_agent_session_id || deps.own_agent_session_id->empty() || channel_id.empty())
        {
            return 0;
        }
        const std::string session_id = *deps.own_agent_session_id;
        auto acked = run_on_writer(deps, release_dispatch, [&session_id, &channel_id, through_post_id](Storage::Database& db) {
            return Storage::ack_inbound_channel_messages(db, session_id, channel_id, through_post_id);
        });
        if (!acked)
        {
            std::cerr << "Kaarne: wait-inbound-channel-ack-failed session=" << session_id << " channel=" << channel_id << " site=" << site
                      << " message=" << acked.error().message << std::endl;
            return 0;
        }
        return *acked;
    }
} // namespace kaarne::Mcp::Tools
