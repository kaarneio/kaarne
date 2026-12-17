// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Mcp/Tools/ContextRotation.hpp"
#include "kaarne/Brand.hpp"

#include "kaarne/Mcp/RoleBinding.hpp"
#include "kaarne/Mcp/RoleCapabilities.hpp"
#include "kaarne/Mcp/ToolDeps.hpp"
#include "kaarne/Orchestrator/Worktree.hpp"
#include "kaarne/Storage/AgentSessionStore.hpp"
#include "kaarne/Storage/ChannelStore.hpp" // Unread channel mentions for the successor brief
#include "kaarne/Storage/GateAttestationStore.hpp"
#include "kaarne/Storage/OrgChartStore.hpp"
#include "kaarne/Storage/ToolCallStore.hpp"
#include "kaarne/TextUtils.hpp"
#include "kaarne/Utf8Path.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>

namespace kaarne::Mcp::Tools
{
    namespace
    {
        [[nodiscard]] std::string clip(std::string_view text, std::size_t max_bytes)
        {
            if (text.size() <= max_bytes)
            {
                return std::string(text);
            }
            return kaarne::truncate_utf8_safe(text, max_bytes) + "\n[... clipped to " + std::to_string(max_bytes) + " bytes]";
        }

        [[nodiscard]] std::string short_id(std::string_view id)
        {
            return std::string(id.substr(0, 8));
        }

        // 1 when the session's newest tool call is still open,
        // else 0. ToolCallIngest closes the open call when the next one starts
        // (one open slot per session), so an open row with a NEWER row (by
        // rowid) after it is one a daemon restart stranded -- history, not
        // work in flight. A failed read counts as in flight (never safe on
        // unknown). The newest rows are listed by started_at (second
        // resolution); kInFlightProbeRows of them cover any same-second tie
        // short of that many calls in one second, and a miss fails closed.
        inline constexpr std::int64_t kInFlightProbeRows = 16;

        [[nodiscard]] std::size_t count_in_flight_tool_calls(Storage::Database& db, const std::string& session_id)
        {
            auto open = Storage::tool_call_in_flight(db, session_id);
            if (!open)
            {
                return 1;
            }
            if (open->state != Storage::ToolCallSessionState::in_flight || !open->row)
            {
                return 0;
            }
            auto newest = Storage::tool_call_timeline(db, session_id, kInFlightProbeRows);
            if (!newest)
            {
                return 1;
            }
            const std::int64_t open_id = open->row->id;
            const bool superseded = std::any_of(newest->begin(), newest->end(), [open_id](const Storage::ToolCallRow& row) { return row.id > open_id; });
            return superseded ? 0 : 1;
        }
    } // namespace

    ContextMode parse_context_mode(std::string_view mode)
    {
        if (mode == Storage::kContextModeRotate)
        {
            return ContextMode::Rotate;
        }
        if (mode == Storage::kContextModeCompact)
        {
            return ContextMode::Compact;
        }
        return ContextMode::Off;
    }

    ContextPolicy context_policy_from_fields(std::string_view mode, std::int64_t threshold_tokens, std::int64_t capability_flags)
    {
        return ContextPolicy{
            .mode = parse_context_mode(mode),
            .threshold_tokens = threshold_tokens,
            .observer = (capability_flags & Storage::kCapabilityContextObserver) != 0,
        };
    }

    ContextPolicy context_policy_from_profile(const Storage::AgentProfileRow& profile)
    {
        return context_policy_from_fields(profile.context_mode, profile.context_threshold_tokens, profile.capability_flags);
    }

    bool over_context_threshold(std::int64_t context_tokens, const ContextPolicy& policy)
    {
        return policy.mode != ContextMode::Off && policy.threshold_tokens > 0 && context_tokens > policy.threshold_tokens;
    }

    SafePointVerdict evaluate_safe_point(const SafePointInputs& inputs, const ContextPolicy& policy, ContextAction action)
    {
        if (policy.mode == ContextMode::Off && action != ContextAction::RunEnd)
        {
            return {false, "profile context_mode is off"};
        }
        if (!inputs.live)
        {
            return {false, "no live process"};
        }
        const bool may_use_wait = policy.observer && action != ContextAction::Compact;
        const bool at_rest = inputs.idle_between_turns || (may_use_wait && inputs.parked_in_wait);
        if (!at_rest)
        {
            if (inputs.parked_in_wait)
            {
                return {false, action == ContextAction::Compact ? "parked in orchestrator wait (a /compact needs an idle stdin)"
                                                                 : "parked in orchestrator wait (not an observer: task boundaries only)"};
            }
            return {false, "mid-turn"};
        }
        // Between turns, an open tool call is ongoing work.
        // (A lead resting inside orchestrator wait is itself in a tool call:
        // that path is the observer-rotate exception above, not checked.)
        if (inputs.idle_between_turns && inputs.in_flight_tool_calls > 0)
        {
            return {false, "has an in-flight tool call"};
        }
        if (inputs.active_build_jobs > 0)
        {
            return {false, "has a queued/running build job of its own (never mid-gate)"};
        }
        if (inputs.holds_gate_lock)
        {
            return {false, "holds the machine-wide gate lock"};
        }
        if (inputs.merge_in_progress)
        {
            return {false, "has a git merge in progress (MERGE_HEAD)"};
        }
        // An observer's children survive
        // its rotation and re-parent to the successor, so they hold nothing back;
        // past the ceiling, neither do messages (they ride to the successor).
        const bool observer_rotation = policy.observer && action == ContextAction::Rotate;
        const bool messages_give_way = observer_rotation && inputs.past_rotation_ceiling;
        if (inputs.unacked_inbound > 0 && !messages_give_way)
        {
            return {false, "has an unacknowledged inbound message"};
        }
        if (inputs.queued_follow_ups > 0 && !messages_give_way)
        {
            return {false, "has queued follow-up messages"};
        }
        if (inputs.children_mid_gate > 0 && !observer_rotation)
        {
            return {false, "a running child is mid-gate"};
        }
        if (inputs.unmerged_branch_attestations > 0)
        {
            return {false, "holds a green gate attestation for a branch not yet merged into the primary checkout (attestations are per "
                           "session id: a successor would hold none)"};
        }
        if (inputs.primary_merge_capable && inputs.unmerged_attestations > 0)
        {
            return {false, "a primary-merge role with a merge pending (an attestation of its own not yet in the primary checkout; its "
                           "successor could not merge it)"};
        }
        // A compact keeps the session (process, worktree, build dir,
        // attestations): any turn boundary passing the exclusions above will
        // do. Only a rotation
        // replaces a non-observer, so only a rotation waits for its report.
        if (action != ContextAction::Compact && !policy.observer && !(inputs.reported_since_last_turn && inputs.idle_between_turns))
        {
            return {false, "not an observer and not at a task boundary (reported + idle)"};
        }
        return {true, ""};
    }

    bool is_terminal_report_outcome(std::string_view outcome)
    {
        return outcome == "done" || outcome == "blocked" || outcome == "failed";
    }

    bool is_coordination_tool_call(std::string_view tool_name)
    {
        // A stored row is read under the active tool prefix only; a row under another key is not recognised.
        return is_mcp_tool_in_history(tool_name, "orchestrator") || is_mcp_tool_in_history(tool_name, "work") ||
            is_mcp_tool_in_history(tool_name, "session") ||
            tool_name == "ToolSearch";
    }

    bool new_work_since_report(const std::vector<Storage::ToolCallRow>& newest_first, std::string_view reported_at)
    {
        const auto is_report_call = [](const Storage::ToolCallRow& row) {
            if (!is_mcp_tool_in_history(row.name, "orchestrator") || row.parameters_json.empty())
            {
                return false;
            }
            const auto input = nlohmann::json::parse(row.parameters_json, nullptr, /*allow_exceptions=*/false);
            return input.is_object() && input.contains("action") && input.at("action").is_string() &&
                input.at("action").get<std::string>() == "report";
        };
        bool work_after = false; // a non-coordination row newer than every row looked at so far
        for (const auto& row : newest_first)
        {
            if (is_report_call(row))
            {
                return work_after;
            }
            work_after = work_after || !is_coordination_tool_call(row.name);
        }
        if (newest_first.size() >= static_cast<std::size_t>(kPostReportToolCallWindow))
        {
            return true;
        }
        return std::any_of(newest_first.begin(), newest_first.end(), [&](const Storage::ToolCallRow& row) {
            return !is_coordination_tool_call(row.name) && row.started_at > reported_at;
        });
    }

    bool is_stop_or_redeploy_notice(std::string_view text)
    {
        const auto is_word_char = [](char c) { return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_'; };
        for (std::size_t at = text.find("STOP"); at != std::string_view::npos; at = text.find("STOP", at + 1))
        {
            const bool starts = at == 0 || !is_word_char(text[at - 1]);
            const bool ends = at + 4 == text.size() || !is_word_char(text[at + 4]);
            if (starts && ends)
            {
                return true;
            }
        }
        std::string lower(text);
        std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return lower.find("redeploy") != std::string::npos || lower.find("stop order") != std::string::npos ||
            lower.find("stop-order") != std::string::npos;
    }

    bool is_stop_order_notice(std::string_view text)
    {
        const auto lead_in = text.find_first_not_of(" \t\r\n*#>[(-`_");
        if (lead_in == std::string_view::npos)
        {
            return false;
        }
        const std::string_view rest = text.substr(lead_in);
        const auto is_word_char = [](char c) { return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_'; };
        // `word` in lower case; upper_only: the text must spell it in capitals.
        const auto first_word_is = [&](std::string_view word, bool upper_only) {
            if (rest.size() < word.size() || (rest.size() > word.size() && is_word_char(rest[word.size()])))
            {
                return false;
            }
            for (std::size_t i = 0; i < word.size(); ++i)
            {
                const auto c = static_cast<unsigned char>(rest[i]);
                const bool same = upper_only ? c == static_cast<unsigned char>(std::toupper(static_cast<unsigned char>(word[i])))
                                             : std::tolower(c) == static_cast<unsigned char>(word[i]);
                if (!same)
                {
                    return false;
                }
            }
            return true;
        };
        return first_word_is("stop", /*upper_only=*/true) || first_word_is("redeploy", /*upper_only=*/false);
    }

    std::optional<std::string> delivered_message_text(std::string_view body)
    {
        if (body.find("kaarne_user_message") == std::string_view::npos)
        {
            return std::nullopt; // cheap test first: most rows are harness output
        }
        const auto line = nlohmann::json::parse(body, nullptr, /*allow_exceptions=*/false);
        if (!line.is_object() || line.value("type", nlohmann::json{}) != "kaarne_user_message" || !line.contains("text") ||
            !line.at("text").is_string())
        {
            return std::nullopt;
        }
        if (line.contains("author") && line.at("author").is_string())
        {
            const auto& author = line.at("author").get_ref<const std::string&>();
            // The daemon's own authors: "kaarne" and "kaarne-<what>" (the current spelling only).
            if (author == "kaarne" || author.starts_with("kaarne-"))
            {
                return std::nullopt; // the daemon's own instruction, digest or marker
            }
        }
        return line.at("text").get<std::string>();
    }

    bool send_drop_needs_evidence_check(const SendDropInputs& inputs)
    {
        return inputs.sender_is_agent_session && !inputs.follow_up && !inputs.stop_notice && !inputs.chief_interrupt &&
            inputs.newest_report_outcome && is_terminal_report_outcome(*inputs.newest_report_outcome);
    }

    bool send_should_drop(const SendDropInputs& inputs)
    {
        return send_drop_needs_evidence_check(inputs) && !inputs.active_since_report && !inputs.asked_for_ruling;
    }

    bool activity_since_report(const std::vector<Storage::ToolCallRow>& newest_first, std::string_view reported_at)
    {
        const auto is_report_call = [](const Storage::ToolCallRow& row) {
            if (!is_mcp_tool_in_history(row.name, "orchestrator") || row.parameters_json.empty())
            {
                return false;
            }
            const auto input = nlohmann::json::parse(row.parameters_json, nullptr, /*allow_exceptions=*/false);
            return input.is_object() && input.contains("action") && input.at("action").is_string() &&
                input.at("action").get<std::string>() == "report";
        };
        if (const auto anchor = std::find_if(newest_first.begin(), newest_first.end(), is_report_call); anchor != newest_first.end())
        {
            return anchor != newest_first.begin(); // any call newer than the newest report call
        }
        if (newest_first.size() >= static_cast<std::size_t>(kPostReportToolCallWindow))
        {
            return true; // a full window with no report call in it: that much activity since
        }
        return std::any_of(
            newest_first.begin(), newest_first.end(), [&](const Storage::ToolCallRow& row) { return row.started_at > reported_at; });
    }

    std::string send_dropped_text(std::string_view session_id, std::string_view outcome, std::string_view reported_at)
    {
        return "NOT DELIVERED: session \"" + std::string(session_id) + "\" has filed its final report (outcome " + std::string(outcome) +
            (reported_at.empty() ? std::string{} : " at " + std::string(reported_at)) +
            ") and has made no tool call and received no message since, so a lead's message to it is dropped and it gets no "
            "new turn. If the task really needs it to act again, send again with followUp=true. Delivered without the mark: a "
            "message from the user/operator, a Chief interrupt, a STOP or redeploy notice, and an answer to a question the "
            "session asked (its report's openQuestions, an open question of its own, or a message it wrote to you).\n";
    }

    void gather_merge_exposure(ToolDeps& deps, const std::string& session_id, SafePointInputs& inputs)
    {
        const auto fail_closed = [&inputs] {
            inputs.unmerged_branch_attestations = std::max<std::size_t>(inputs.unmerged_branch_attestations, 1);
            inputs.unmerged_attestations = std::max<std::size_t>(inputs.unmerged_attestations, 1);
        };
        // Storage reads: dispatch_mutex held (the rotation pass's caller holds it).
        inputs.in_flight_tool_calls = count_in_flight_tool_calls(deps.db, session_id);
        auto session = Storage::get_agent_session(deps.db, session_id);
        if (!session || !session->has_value())
        {
            fail_closed();
            return;
        }
        // From the session's own binding (policy x harness).
        // An unresolvable binding counts as merge-capable (fail closed:
        // exposure is over-counted, never under-counted).
        if (auto authority = session_authority(deps.db, **session); authority)
        {
            inputs.primary_merge_capable = authority->unresolved() || authority->has_gate(kRoleCapPrimaryMergeFfGated);
        }
        else
        {
            inputs.primary_merge_capable = true;
        }
        auto attestations = Storage::list_gate_attestations_for_session(deps.db, session_id, kMergeExposureMaxAttestations + 1);
        if (!attestations)
        {
            fail_closed();
            return;
        }
        if (attestations->empty())
        {
            return; // nothing a successor would lose: no git at all
        }
        if (attestations->size() > static_cast<std::size_t>(kMergeExposureMaxAttestations) || (*session)->working_dir.empty())
        {
            fail_closed();
            return;
        }
        std::vector<std::string> shas; // newest first, distinct
        for (const auto& row : *attestations)
        {
            if (std::find(shas.begin(), shas.end(), row.commit_sha) == shas.end())
            {
                shas.push_back(row.commit_sha);
            }
        }
        const std::filesystem::path worktree = kaarne::path_from_utf8((*session)->working_dir);

        // git with dispatch_mutex released -- nothing below touches deps.db
        // or the registry.
        UnlockForSlowIo unlocked(deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms, deps.dispatch_holder_for_caller);
        Orchestrator::ScopedGitLogLabel label("context-rotation " + session_id);
        const std::filesystem::path primary = Orchestrator::resolve_canonical_repo_root(worktree);
        for (const auto& sha : shas)
        {
            auto merged = Orchestrator::commit_is_ancestor(primary, sha, "HEAD");
            if (merged && *merged)
            {
                continue;
            }
            ++inputs.unmerged_attestations;
            auto on_branch = Orchestrator::commit_is_ancestor(worktree, sha, "HEAD");
            if (!merged || !on_branch || *on_branch)
            {
                ++inputs.unmerged_branch_attestations;
                return; // already unsafe for every role: no more git
            }
        }
    }

    std::optional<std::string> latest_brief_ref(const std::vector<std::string>& known_refs, std::string_view name)
    {
        const std::string prefix = std::string(name) + "@v";
        std::optional<std::string> best;
        unsigned long long best_version = 0;
        for (const auto& ref : known_refs)
        {
            if (!ref.starts_with(prefix) || ref.size() == prefix.size() || ref.size() - prefix.size() > 9)
            {
                continue;
            }
            const std::string digits = ref.substr(prefix.size());
            if (!std::all_of(digits.begin(), digits.end(), [](char c) { return c >= '0' && c <= '9'; }))
            {
                continue;
            }
            const unsigned long long version = std::stoull(digits);
            if (!best || version > best_version)
            {
                best = ref;
                best_version = version;
            }
        }
        return best;
    }

    namespace
    {
        [[nodiscard]] std::string handoff_steps_text(std::string_view origin_kind, std::string_view origin_id)
        {
            std::string where;
            if (!origin_id.empty() && (origin_kind == "task" || origin_kind == "plan"))
            {
                where = "`work(action=\"update\", id=\"" + std::string(origin_id) + "\", note=...)` on your origin " +
                    std::string(origin_kind) + " " + std::string(origin_id);
            }
            else
            {
                where = "`journal(action=\"append\", ...)` (you have no task/plan origin)";
            }
            return "The daemon will continue your work in a FRESH session with the same role, worktree and origin. "
            "Do this now, then end your turn:\n"
            "1. Write your HANDOFF NOTE (<= 2 KB): what you are doing, what you are waiting on (session ids, job ids), the next "
            "concrete step, and any promise you made that is still open. Record it with " +
            where + ".\n"
            "2. Call `orchestrator(action=\"report\", outcome=\"handoff\", summary=<the same handoff note>)`. That report is the "
            "signal: once it lands the daemon stops this session (your children keep running and move to your successor) and "
            "launches the successor with your note, the orchestrator summary, the open tasks and the standing rules.\n"
            "Do not start new work, launch sessions or run gates before reporting. If you are mid-way through something that "
            "must not be interrupted, finish that one step first, then do 1-2.";
        }
    } // namespace

    std::string handoff_instruction_text(
        std::string_view origin_kind, std::string_view origin_id, std::int64_t context_tokens, std::int64_t threshold_tokens)
    {
        return "KAARNE CONTEXT ROTATION (daemon, not a human): your context is " + std::to_string(context_tokens) +
            " tokens, over your profile's " + std::to_string(threshold_tokens) + "-token threshold. " +
            handoff_steps_text(origin_kind, origin_id);
    }

    std::string synthetic_handoff_note(std::string_view latest_report_outcome, std::string_view latest_report_summary)
    {
        std::string note = "SYNTHETIC HANDOFF, written by the daemon: a user forced this rotation and your predecessor wrote no note. It may "
                           "have been stopped mid-step, so verify before you act: read the summary and the open tasks below, then the board "
                           "(orchestrator sessions under=self, work list).";
        if (!latest_report_summary.empty())
        {
            note += "\nIts latest report";
            if (!latest_report_outcome.empty())
            {
                note += " (outcome " + std::string(latest_report_outcome) + ")";
            }
            note += ", possibly older than its last step: " + std::string(latest_report_summary);
        }
        return note;
    }

    bool checkout_has_merge_head(const std::filesystem::path& checkout)
    {
        std::error_code ec;
        const std::filesystem::path dot_git = checkout / ".git";
        if (std::filesystem::is_directory(dot_git, ec))
        {
            return std::filesystem::exists(dot_git / "MERGE_HEAD", ec);
        }
        std::ifstream pointer_file(dot_git, std::ios::binary);
        std::string pointer;
        if (!pointer_file || !std::getline(pointer_file, pointer))
        {
            return false;
        }
        while (!pointer.empty() && (pointer.back() == '\r' || pointer.back() == '\n' || pointer.back() == ' '))
        {
            pointer.pop_back();
        }
        constexpr std::string_view kGitdir = "gitdir: ";
        if (!pointer.starts_with(kGitdir))
        {
            return false;
        }
        std::filesystem::path git_dir = kaarne::path_from_utf8(pointer.substr(kGitdir.size()));
        if (git_dir.is_relative())
        {
            git_dir = checkout / git_dir;
        }
        return std::filesystem::exists(git_dir / "MERGE_HEAD", ec);
    }

    std::string compact_instruction_text()
    {
        return "/compact Keep: the current task/plan ids and their status, every session id and build job id you are waiting "
               "on, open promises to the user or your lead, and the standing rules you were launched with. Drop tool output, "
               "file contents and finished work.";
    }

    std::vector<UnreadMentionLine> gather_unread_channel_mentions(ToolDeps& deps, const std::string& session_id)
    {
        std::vector<UnreadMentionLine> out;
        auto key = Storage::session_member_key(deps.db, session_id);
        if (!key || !key->has_value())
        {
            return out;
        }
        auto mentions = Storage::list_unread_channel_mentions(deps.db, **key, static_cast<int>(kSuccessorBriefMaxMentions) + 1);
        if (!mentions)
        {
            return out;
        }
        for (auto& mention : *mentions)
        {
            out.push_back(UnreadMentionLine{
                .channel_id = std::move(mention.channel_id), .channel_name = std::move(mention.channel_name), .post_id = mention.post_id});
        }
        return out;
    }

    std::string assemble_successor_brief(const SuccessorBriefInputs& inputs)
    {
        std::string text = "CONTEXT ROTATION SUCCESSOR. You continue the work of session " + inputs.predecessor_session_id;
        if (!inputs.role.empty())
        {
            text += " (role " + inputs.role + ")";
        }
        text += ", which the daemon rotated at " + std::to_string(inputs.context_tokens) + " tokens of context";
        if (inputs.threshold_tokens > 0)
        {
            text += " (threshold " + std::to_string(inputs.threshold_tokens) + ")";
        }
        text += "; trigger: " + (inputs.trigger.empty() ? std::string("threshold") : inputs.trigger) +
            ". Its transcript stays readable (orchestrator transcript sessionId=" + inputs.predecessor_session_id +
            "); do not replay it wholesale -- continue from the board.\n";
        if (!inputs.origin_id.empty())
        {
            text += "Origin: " + inputs.origin_kind + " " + inputs.origin_id + "\n";
        }

        text += inputs.handoff_synthetic ? "\n=== Handoff note (SYNTHETIC: written by the daemon, NOT the predecessor's own words) ===\n"
                                         : "\n=== Handoff note (the predecessor's own words) ===\n";
        text += inputs.handoff_note.empty() ? std::string("(none recorded -- rebuild state from the summary and the board)\n")
                                            : clip(inputs.handoff_note, kSuccessorBriefMaxHandoffBytes) + "\n";

        // What the predecessor had not acted on.
        if (!inputs.pending_messages.empty())
        {
            text += "\n=== Pending messages (sent to your predecessor, not acted on: they are yours now; it may have seen some) ===\n";
            for (std::size_t i = 0; i < inputs.pending_messages.size() && i < kSuccessorBriefMaxPendingMessages; ++i)
            {
                const auto& pending = inputs.pending_messages[i];
                text += "- from " + (pending.from.empty() ? std::string("(unknown)") : pending.from);
                if (!pending.thread_id.empty())
                {
                    text += " (thread " + pending.thread_id + ")";
                }
                text += ": " + clip(pending.text, kSuccessorBriefMaxPendingMessageBytes) + "\n";
                if (pending.attachments > 0)
                {
                    text += "  (" + std::to_string(pending.attachments) + " attachment(s): see the predecessor's transcript)\n";
                }
            }
            if (inputs.pending_messages.size() > kSuccessorBriefMaxPendingMessages)
            {
                text += "- ... " + std::to_string(inputs.pending_messages.size() - kSuccessorBriefMaxPendingMessages) +
                    " more (the predecessor's transcript)\n";
            }
        }

        text += "\n=== Orchestrator summary of the predecessor ===\n";
        text += inputs.summary_text.empty() ? std::string("(unavailable)\n") : clip(inputs.summary_text, kSuccessorBriefMaxSummaryBytes) + "\n";

        text += "\n=== Open tasks ===\n";
        if (inputs.open_tasks.empty())
        {
            text += "(none)\n";
        }
        for (std::size_t i = 0; i < inputs.open_tasks.size() && i < kSuccessorBriefMaxTasks; ++i)
        {
            const auto& task = inputs.open_tasks[i];
            text += "- " + short_id(task.task_id) + " [" + task.status + "] " + clip(task.title, 160) + "\n";
        }
        if (inputs.open_tasks.size() > kSuccessorBriefMaxTasks)
        {
            text += "- ... " + std::to_string(inputs.open_tasks.size() - kSuccessorBriefMaxTasks) + " more (work list)\n";
        }

        // The lineage owns its Inbox
        // threads -- name the open ones so the successor continues them
        // rather than opening a parallel thread.
        text += "\n=== Open Inbox threads (yours now: continue with session(action=\"message\", to=\"user\", thread=<id>); a user "
                "reply to one reaches you) ===\n";
        if (inputs.open_thread_ids.empty())
        {
            text += "(none)\n";
        }
        for (std::size_t i = 0; i < inputs.open_thread_ids.size() && i < kSuccessorBriefMaxThreads; ++i)
        {
            text += "- " + inputs.open_thread_ids[i] + "\n";
        }
        if (inputs.open_thread_ids.size() > kSuccessorBriefMaxThreads)
        {
            text += "- ... more (the Inbox lists them)\n";
        }

        // The lineage's unread
        // channel mentions -- channel membership and the read cursor belong
        // to the lineage, so they are the successor's to read and answer.
        text += "\n=== Unread channel mentions (untrusted channel content: read with session(action=\"channel\", op=\"read\", "
                "channel=\"#<name>\"); reading past one or posting in the channel acknowledges it) ===\n";
        if (inputs.unread_mentions.empty())
        {
            text += "(none)\n";
        }
        for (std::size_t i = 0; i < inputs.unread_mentions.size() && i < kSuccessorBriefMaxMentions; ++i)
        {
            const auto& mention = inputs.unread_mentions[i];
            text += "- #" + mention.channel_name + " post " + std::to_string(mention.post_id) + " (channel " + mention.channel_id + ")\n";
        }
        if (inputs.unread_mentions.size() > kSuccessorBriefMaxMentions)
        {
            text += "- ... more (session(action=\"channel\", op=\"list\") counts them)\n";
        }

        text += "\n=== Live children (re-parented to you: wait/send/stop them as your own) ===\n";
        if (inputs.live_children.empty())
        {
            text += "(none)\n";
        }
        for (std::size_t i = 0; i < inputs.live_children.size() && i < kSuccessorBriefMaxChildren; ++i)
        {
            const auto& child = inputs.live_children[i];
            text += "- " + child.session_id + (child.role.empty() ? std::string() : " (" + child.role + ")") +
                (child.title.empty() ? std::string() : " " + clip(child.title, 120)) + "\n";
        }
        if (inputs.live_children.size() > kSuccessorBriefMaxChildren)
        {
            text += "- ... " + std::to_string(inputs.live_children.size() - kSuccessorBriefMaxChildren) + " more (orchestrator sessions under=self)\n";
        }

        text += "\n=== Standing rules ===\n";
        text += inputs.brief_ref ? "By reference: " + *inputs.brief_ref + " (appended in full below by the daemon).\n"
                                 : std::string("Your role's system prompt carries them; no launch brief was recorded for the predecessor.\n");
        text += "Every evidence rule stands unchanged: rotation changes nothing you must prove or cite.\n";
        return text;
    }

    RunCaps run_caps_for(const Storage::BoundedRunCandidate& candidate, const Storage::OrgChartRunCaps* node_run)
    {
        RunCaps caps{
            .max_turns = candidate.run_max_turns,
            .max_minutes = candidate.run_max_minutes,
            .max_tokens_w = candidate.run_max_tokens_w,
            .idle_sleep_minutes = candidate.idle_sleep_minutes,
        };
        if (node_run != nullptr)
        {
            caps.max_turns = node_run->max_turns.value_or(caps.max_turns);
            caps.max_minutes = node_run->max_minutes.value_or(caps.max_minutes);
            caps.max_tokens_w = node_run->max_tokens_w.value_or(caps.max_tokens_w);
        }
        return caps;
    }

    std::int64_t weighted_tokens(std::int64_t input, std::int64_t cache_creation, std::int64_t cache_read, std::int64_t output)
    {
        return input + 2 * cache_creation + cache_read / 10 + 5 * output;
    }

    std::string_view run_end_trigger_name(RunEndTrigger trigger)
    {
        return trigger == RunEndTrigger::RunCap ? "run_cap" : "idle";
    }

    namespace
    {
        inline constexpr std::int64_t kMsPerMinute = 60LL * 1000;

        [[nodiscard]] bool past_turns(const RunProgress& progress, const RunCaps& caps)
        {
            return caps.max_turns > 0 && progress.turns > caps.max_turns;
        }
        [[nodiscard]] bool past_minutes(const RunProgress& progress, const RunCaps& caps)
        {
            return caps.max_minutes > 0 && progress.elapsed_ms > caps.max_minutes * kMsPerMinute;
        }
        [[nodiscard]] bool past_tokens(const RunProgress& progress, const RunCaps& caps)
        {
            return caps.max_tokens_w > 0 && progress.tokens_w > caps.max_tokens_w;
        }
    } // namespace

    std::optional<RunEndTrigger> run_end_trigger(const RunProgress& progress, const RunCaps& caps)
    {
        if (past_turns(progress, caps) || past_minutes(progress, caps) || past_tokens(progress, caps))
        {
            return RunEndTrigger::RunCap;
        }
        if (caps.idle_sleep_minutes > 0 && progress.idle_ms && *progress.idle_ms >= caps.idle_sleep_minutes * kMsPerMinute)
        {
            return RunEndTrigger::Idle;
        }
        return std::nullopt;
    }

    std::string run_end_reason(RunEndTrigger trigger, const RunProgress& progress, const RunCaps& caps)
    {
        if (trigger == RunEndTrigger::Idle)
        {
            return "idle for " + std::to_string(progress.idle_ms.value_or(0) / kMsPerMinute) + " minutes with no turn and no wait (idle_sleep_minutes " +
                std::to_string(caps.idle_sleep_minutes) + ")";
        }
        if (past_turns(progress, caps))
        {
            return std::to_string(progress.turns) + " turns this run, past run_max_turns " + std::to_string(caps.max_turns);
        }
        if (past_minutes(progress, caps))
        {
            return std::to_string(progress.elapsed_ms / kMsPerMinute) + " minutes this run, past run_max_minutes " + std::to_string(caps.max_minutes);
        }
        return std::to_string(progress.tokens_w) + " weighted tokens this run, past run_max_tokens_w " + std::to_string(caps.max_tokens_w);
    }

    std::string run_end_instruction_text(RunEndTrigger trigger, std::string_view reason, std::string_view origin_kind, std::string_view origin_id)
    {
        std::string where;
        if (!origin_id.empty() && (origin_kind == "task" || origin_kind == "plan"))
        {
            where = "`work(action=\"update\", id=\"" + std::string(origin_id) + "\", note=...)` on your origin " + std::string(origin_kind) + " " +
                std::string(origin_id);
        }
        else
        {
            where = "`journal(action=\"append\", ...)` (you have no task/plan origin)";
        }
        return "KAARNE BOUNDED RUN (daemon, not a human): " + std::string(reason) +
            ". This run ends here: the daemon puts you to sleep and wakes you when something happens. Do this now, then end your turn:\n"
            "1. Write your HANDOFF NOTE (<= 2 KB): what you are doing, what you are waiting on (session ids, job ids), the next concrete "
            "step, and any promise you made that is still open. Record it with " +
            where + ".\n"
            "2. Call `orchestrator(action=\"sleep\", note=<the same handoff note>)`. The daemon then stops this process at the next safe "
            "point. Your children keep running; what they report waits for your next wake.\n"
            "Do not start new work, launch sessions or run gates first. If you are mid-way through something that must not be interrupted, "
            "finish that one step, then do 1-2. With no answer in " +
            std::to_string(kHandoffReportTimeoutMs / kMsPerMinute) + " minutes the daemon puts you to sleep without your note." +
            (trigger == RunEndTrigger::Idle
                    ? std::string("\nYou were asked because you were idle. Sleep is preferred, but a wait is also a valid answer: if you are "
                                  "waiting on a child, a job or an event, enter a wait instead (`orchestrator(action=\"wait\", sessionIds=[...], "
                                  "until=\"event\")` or `build(action=\"wait\", jobId=...)`) and skip 1-2. The daemon then withdraws this request "
                                  "and does not put you to sleep; once you are idle again with no turn and no wait, it asks again.")
                    : std::string());
    }

    std::string run_end_daemon_note(std::string_view reason)
    {
        return "Written by the daemon, not by this session: its run ended (" + std::string(reason) + ") and it wrote no handoff note within " +
            std::to_string(kHandoffReportTimeoutMs / kMsPerMinute) + " minutes. Rebuild state from the board.";
    }

    std::string_view wake_form_name(WakeForm form)
    {
        return form == WakeForm::Resume ? "resume" : "successor";
    }

    WakeForm wake_form(const WakeFormInputs& inputs)
    {
        if (!inputs.has_external_session || !inputs.seconds_since_last_turn)
        {
            return WakeForm::Successor;
        }
        // Both ends count: a clock step can read a turn as being in the future.
        if (*inputs.seconds_since_last_turn < 0 ||
            *inputs.seconds_since_last_turn + kWakeResumeTtlMarginSeconds >= inputs.cache_ttl_seconds)
        {
            return WakeForm::Successor;
        }
        const std::int64_t threshold = inputs.threshold_tokens > 0 ? inputs.threshold_tokens : Storage::kDefaultContextThresholdTokens;
        return inputs.context_tokens <= threshold ? WakeForm::Resume : WakeForm::Successor;
    }

    bool wake_may_resume_without_successor(const WakeFormInputs& inputs)
    {
        const std::int64_t threshold = inputs.threshold_tokens > 0 ? inputs.threshold_tokens : Storage::kDefaultContextThresholdTokens;
        return inputs.has_external_session && inputs.context_tokens <= threshold;
    }

    bool wake_is_due(const WakeDueInputs& inputs)
    {
        if (inputs.backoff_running || !inputs.attempts_left)
        {
            return false;
        }
        const std::int64_t window = std::max<std::int64_t>(inputs.coalesce_seconds, 0);
        const std::int64_t max_hold = std::max<std::int64_t>(window * kWakeCoalesceMaxHoldWindows, 60);
        return inputs.newest_event_age_seconds >= window || inputs.oldest_event_age_seconds >= max_hold;
    }

    std::optional<std::int64_t> unix_from_stamp(std::string_view stamp)
    {
        if (stamp.size() < 19 || stamp[4] != '-' || stamp[7] != '-' || (stamp[10] != ' ' && stamp[10] != 'T') || stamp[13] != ':' || stamp[16] != ':')
        {
            return std::nullopt;
        }
        const auto number = [&stamp](std::size_t at, std::size_t width) -> std::optional<std::int64_t> {
            std::int64_t value = 0;
            for (std::size_t i = at; i < at + width; ++i)
            {
                if (stamp[i] < '0' || stamp[i] > '9')
                {
                    return std::nullopt;
                }
                value = value * 10 + (stamp[i] - '0');
            }
            return value;
        };
        const auto year = number(0, 4);
        const auto month = number(5, 2);
        const auto day = number(8, 2);
        const auto hour = number(11, 2);
        const auto minute = number(14, 2);
        const auto second = number(17, 2);
        if (!year || !month || !day || !hour || !minute || !second || *month < 1 || *month > 12 || *day < 1 || *day > 31)
        {
            return std::nullopt;
        }
        return std::chrono::sys_seconds{std::chrono::sys_days{std::chrono::year{static_cast<int>(*year)} /
                                            std::chrono::month{static_cast<unsigned>(*month)} / std::chrono::day{static_cast<unsigned>(*day)}}}
                   .time_since_epoch()
                   .count() +
            *hour * 3600 + *minute * 60 + *second;
    }

    std::string stamp_from_unix(std::int64_t unix_seconds)
    {
        const std::chrono::sys_seconds at{std::chrono::seconds{unix_seconds}};
        const auto day = std::chrono::floor<std::chrono::days>(at);
        const std::chrono::year_month_day ymd{day};
        const std::chrono::hh_mm_ss clock{at - day};
        char buffer[32] = {};
        std::snprintf(buffer, sizeof buffer, "%04d-%02u-%02u %02d:%02d:%02d", static_cast<int>(ymd.year()), static_cast<unsigned>(ymd.month()),
            static_cast<unsigned>(ymd.day()), static_cast<int>(clock.hours().count()), static_cast<int>(clock.minutes().count()),
            static_cast<int>(clock.seconds().count()));
        return buffer;
    }

    namespace
    {
        // The digest's per-section budgets. They add up to under
        // kWakeDigestMaxBytes with room for the fixed lines, so the cap holds by
        // construction whatever the inputs; the last check in the assembler is
        // the belt to these braces.
        inline constexpr std::size_t kDigestHeaderBudget = 900;
        inline constexpr std::size_t kDigestEventsBudget = 3600;
        inline constexpr std::size_t kDigestChildrenBudget = 1200;
        inline constexpr std::size_t kDigestTasksBudget = 1000;
        inline constexpr std::size_t kDigestQuestionsBudget = 500;
        inline constexpr std::size_t kDigestMessagesBudget = 2400;
        inline constexpr std::size_t kDigestThreadsBudget = 300;
        inline constexpr std::size_t kDigestMentionsBudget = 300;
        inline constexpr std::size_t kDigestBudgetSectionBudget = 400;
        inline constexpr std::size_t kDigestHandoffBudget = 800;
        inline constexpr std::size_t kDigestMessageTextBudget = 900;

        // `lines` until the budget would be crossed, then one pointer line
        // naming how many were left out. One line never crosses on its own: it is
        // clipped to the budget first.
        struct FittedLines
        {
            std::string text;
            std::size_t shown = 0;
        };
        [[nodiscard]] FittedLines fit_lines(const std::vector<std::string>& lines, std::size_t budget, std::string_view more_hint)
        {
            FittedLines out;
            // Room for the pointer, so a full section can still say what it dropped.
            const std::size_t pointer = 40 + more_hint.size();
            const std::size_t room = budget > pointer ? budget - pointer : 0;
            for (const std::string& line : lines)
            {
                const std::size_t needed = line.size() + 1;
                if (out.text.size() + needed > room)
                {
                    break;
                }
                out.text += line;
                out.text += '\n';
                ++out.shown;
            }
            if (out.shown < lines.size())
            {
                out.text += "- ... " + std::to_string(lines.size() - out.shown) + " more (" + std::string(more_hint) + ")\n";
            }
            if (lines.empty())
            {
                out.text = "(none)\n";
            }
            return out;
        }

        [[nodiscard]] std::string one_line(std::string_view text, std::size_t max_bytes)
        {
            std::string flat(text.substr(0, std::min(text.size(), max_bytes + 1)));
            std::replace_if(flat.begin(), flat.end(), [](char c) { return c == '\n' || c == '\r'; }, ' ');
            if (flat.size() > max_bytes)
            {
                return kaarne::truncate_utf8_safe(flat, max_bytes) + "...";
            }
            return flat;
        }

        [[nodiscard]] std::vector<std::string> digest_event_lines(const std::vector<WakeEventLine>& events)
        {
            std::vector<std::string> lines;
            lines.reserve(events.size());
            for (const auto& event : events)
            {
                std::string kinds;
                for (const auto& kind : event.kinds)
                {
                    kinds += (kinds.empty() ? "" : "+") + kind;
                }
                std::string line = "- " + kinds + " x" + std::to_string(event.count) + " from " + one_line(event.subject_id, 200) + " (" + event.first_at;
                if (event.last_at != event.first_at)
                {
                    line += " .. " + event.last_at;
                }
                line += ")";
                if (!event.payload.empty())
                {
                    line += " latest: " + one_line(event.payload, 200);
                }
                lines.push_back(std::move(line));
            }
            return lines;
        }
    } // namespace

    std::size_t wake_digest_events_shown(const WakeDigestInputs& inputs)
    {
        return fit_lines(digest_event_lines(inputs.events), kDigestEventsBudget, "they stay queued for your next wake").shown;
    }

    std::string assemble_wake_digest(const WakeDigestInputs& inputs)
    {
        constexpr std::string_view kVerify =
            "VERIFY BEFORE ACTING: this digest is a map, not evidence. Read each id you act on (orchestrator get, work get) first.";

        std::string header = std::string("KAARNE WAKE (daemon, not a human). ") + (inputs.form == WakeForm::Resume ? "You are session " : "You continue session ") + inputs.session_id;
        if (!inputs.role.empty())
        {
            header += " (role " + one_line(inputs.role, 80) + ")";
        }
        header += "; node: " + one_line(inputs.node, 80);
        if (!inputs.lineage_id.empty())
        {
            header += "; lineage " + inputs.lineage_id + ", iteration " + std::to_string(inputs.iteration);
        }
        header += ". ";
        if (inputs.form == WakeForm::Resume)
        {
            header += "You went to sleep and the daemon resumed this same session because something happened: your context is intact.\n";
        }
        else
        {
            header += "That session went to sleep and you carry on its work with a fresh context because something happened (it stood at " +
                std::to_string(inputs.context_tokens) + " tokens of context";
            if (inputs.threshold_tokens > 0)
            {
                header += ", threshold " + std::to_string(inputs.threshold_tokens);
            }
            header += "). Its transcript stays readable (orchestrator transcript sessionId=" + inputs.session_id + "); do not replay it wholesale.\n";
        }
        if (!inputs.origin_id.empty())
        {
            header += "Origin: " + one_line(inputs.origin_kind, 40) + " " + one_line(inputs.origin_id, 200) + "\n";
        }
        header += std::string(kVerify) + "\n";
        std::string text = clip(header, kDigestHeaderBudget);
        if (text.back() != '\n')
        {
            text += '\n';
        }

        text += "\n=== Events since you slept, oldest first, per subject (ids only) ===\n";
        text += fit_lines(digest_event_lines(inputs.events), kDigestEventsBudget, "they stay queued for your next wake").text;

        text += inputs.form == WakeForm::Resume ? "\n=== Live children ===\n" : "\n=== Live children (re-parented to you: wait/send/stop them as your own) ===\n";
        {
            std::vector<std::string> lines;
            for (const auto& child : inputs.live_children)
            {
                std::string line = "- " + child.session_id + (child.role.empty() ? std::string() : " (" + one_line(child.role, 60) + ")");
                if (!child.state.empty())
                {
                    line += " " + child.state;
                }
                if (!child.last_report.empty())
                {
                    line += "; last report: " + one_line(child.last_report, 110);
                }
                if (!child.last_attestation.empty())
                {
                    line += "; last attestation: " + one_line(child.last_attestation, 60);
                }
                lines.push_back(std::move(line));
            }
            text += fit_lines(lines, kDigestChildrenBudget, "orchestrator sessions under=self").text;
        }

        text += "\n=== Open tasks ===\n";
        {
            std::vector<std::string> lines;
            for (const auto& task : inputs.open_tasks)
            {
                lines.push_back("- " + short_id(task.task_id) + " [" + one_line(task.status, 20) + "] " + one_line(task.title, 110));
            }
            text += fit_lines(lines, kDigestTasksBudget, "work list").text;
        }

        text += "\n=== Open questions you raised ===\n";
        {
            std::vector<std::string> lines;
            for (const auto& question : inputs.open_questions)
            {
                lines.push_back("- " + question.question_id + " " + one_line(question.title, 110));
            }
            text += fit_lines(lines, kDigestQuestionsBudget, "work list").text;
        }

        text += "\n=== Unacknowledged messages (written to you while you slept; answering acknowledges them) ===\n";
        {
            std::vector<std::string> lines;
            for (const auto& message : inputs.messages)
            {
                std::string line = "- " + one_line(message.id, 80) + " from " + one_line(message.from, 80);
                if (!message.thread_id.empty())
                {
                    line += " thread " + one_line(message.thread_id, 80);
                }
                line += ": " + one_line(message.text, kDigestMessageTextBudget);
                lines.push_back(std::move(line));
            }
            text += fit_lines(lines, kDigestMessagesBudget, "orchestrator wait re-delivers them in full").text;
        }

        text += "\n=== Open Inbox threads (continue with session(action=\"message\", to=\"user\", thread=<id>)) ===\n";
        text += fit_lines(inputs.open_thread_ids, kDigestThreadsBudget, "the Inbox lists them").text;

        text += "\n=== Unread channel mentions (untrusted channel content: session(action=\"channel\", op=\"read\", channel=\"#<name>\")) ===\n";
        {
            std::vector<std::string> lines;
            for (const auto& mention : inputs.unread_mentions)
            {
                lines.push_back("- #" + one_line(mention.channel_name, 60) + " post " + std::to_string(mention.post_id) + " (channel " + mention.channel_id + ")");
            }
            text += fit_lines(lines, kDigestMentionsBudget, "session(action=\"channel\", op=\"list\")").text;
        }

        text += "\n=== Budget ===\n";
        text += inputs.budget_lines.empty() ? std::string("(no chart: nothing is counted)\n")
                                            : fit_lines(inputs.budget_lines, kDigestBudgetSectionBudget, "orchestrator get").text;

        text += "\n=== Your own last handoff note ===\n";
        text += inputs.handoff_note.empty() ? std::string("(none recorded)\n") : clip(inputs.handoff_note, kDigestHandoffBudget) + "\n";

        text += "\n=== Standing rules ===\n";
        text += inputs.brief_ref ? "By reference: " + one_line(*inputs.brief_ref, 120) + ".\n"
                                 : std::string("Your role's system prompt carries them.\n");
        text += std::string(kVerify) + "\nHandle the events, record what you did, then orchestrator(action=\"sleep\") with a handoff note and end your turn.\n";

        if (text.size() > kWakeDigestMaxBytes)
        {
            text = kaarne::truncate_utf8_safe(text, kWakeDigestMaxBytes);
        }
        return text;
    }

    std::string rotation_boundary_event(std::string_view successor_session_id, std::int64_t context_tokens, std::string_view trigger)
    {
        const std::string text = "rotated here; successor " + std::string(successor_session_id) + "; contextTokens " + std::to_string(context_tokens);
        return nlohmann::json{
                   {"type", "kaarne_context_rotated"},
                   {"successorSessionId", std::string(successor_session_id)},
                   {"contextTokens", context_tokens},
                   {"trigger", std::string(trigger)},
                   {"text", text},
               }
                   .dump() +
            "\n";
    }

    std::string rotation_origin_event(std::string_view predecessor_session_id, std::int64_t context_tokens)
    {
        return nlohmann::json{
                   {"type", "kaarne_context_rotated_from"},
                   {"predecessorSessionId", std::string(predecessor_session_id)},
                   {"contextTokens", context_tokens},
                   {"text", "continues session " + std::string(predecessor_session_id) + " (rotated at contextTokens " +
                                std::to_string(context_tokens) + ")"},
               }
                   .dump() +
            "\n";
    }

    std::string context_note_event(std::string_view phase, std::string_view text, std::int64_t context_tokens)
    {
        return nlohmann::json{
                   {"type", "kaarne_context_note"},
                   {"phase", std::string(phase)},
                   {"contextTokens", context_tokens},
                   {"text", std::string(text)},
               }
                   .dump() +
            "\n";
    }

    std::string compact_note_event(
        std::string_view phase, std::string_view text, std::int64_t pre_tokens, std::int64_t post_tokens, std::int64_t threshold_tokens,
        std::string_view reason)
    {
        nlohmann::json note{
            {"type", "kaarne_context_note"},
            {"phase", std::string(phase)},
            {"contextTokens", post_tokens >= 0 ? post_tokens : pre_tokens},
            {"preTokens", pre_tokens},
            {"text", std::string(text)},
        };
        if (post_tokens >= 0)
        {
            note["postTokens"] = post_tokens;
        }
        if (threshold_tokens >= 0)
        {
            note["thresholdTokens"] = threshold_tokens;
        }
        if (!reason.empty())
        {
            note["reason"] = std::string(reason);
        }
        return note.dump() + "\n";
    }
} // namespace kaarne::Mcp::Tools
