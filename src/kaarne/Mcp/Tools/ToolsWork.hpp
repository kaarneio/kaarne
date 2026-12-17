// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include "kaarne/Mcp/Server.hpp"
#include "kaarne/Mcp/Tools/ChannelAttachments.hpp"     // A ruling's dropped entries
#include "kaarne/Mcp/Tools/QuestionAttachments.hpp"   // PathAccess, who may attach a file by path
#include "kaarne/Storage/QuestionAttachmentStore.hpp" // A ruling's images

#include <cstdint>
#include <expected>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace kaarne::Mcp
{
    struct ToolDeps;
}

namespace kaarne::Mcp::Tools
{
    // The `work` tool — plans and tasks, action-dispatched
    // (plan/add/update/list/ledger + ask/answer/goal).
    // Registered via KAARNE_TOOL_GROUPS.
    void register_work_tools(std::vector<Server::Tool>& tools);

    // The ruling, shared by the tool's `answer` action and the
    // dashboard's PATCH /api/work/questions/:id (the same flow MUST fire
    // from both doors: bounds-check chosenOption against the stored
    // options, record the answer, auto-write the decision memory, and
    // supersede the prior ruling's memory on re-answer).
    struct RuleQuestionResult
    {
        std::string title; // the question's, for the caller's text
        std::optional<std::string> decision_memory_id;
        // Tools::deliver_question_
        // ruling's outcome: sessions the ruling was queued to (the raised_by
        // asker(s) and their spawned_by leads) and those skipped (not
        // running / refused).
        std::vector<std::string> notified_sessions;
        std::vector<std::string> skipped_sessions;
        // The ruling's images after this
        // ruling (kept ones included), metadata only, n order.
        std::vector<Storage::QuestionAttachmentRecord> answer_attachments;
        // Every entry this ruling refused -- the caller's own
        // RulingAttachments::dropped, then the files over the slot's cap (the
        // images that stay plus the new ones are at most 6; counted inside
        // the write). This, not the caller's list, is what droppedAttachments
        // must show: each entry has its visible line on the stored answer.
        std::vector<channel_attachments::DroppedChannelAttachment> dropped_attachments;
    };
    // The files of a ruling, already
    // parsed by the caller with question_attachments::parse_question_attachments
    // (QuestionAttachments.hpp: the tool passes path_access(deps, context), an
    // HTTP route PathForm::Refuse), so the tool's `answer` and the PATCH route share
    // this one flow. `files` are appended to the ruling's images and `remove`
    // names ruling images to drop by their n, both inside the transaction that
    // writes the ruling (a re-answer keeps every image that is not removed; an
    // n that is not there refuses the whole ruling). Each `dropped` entry
    // becomes one visible "[attachment not delivered: ...]" line on the stored
    // answer; the caller lists them as droppedAttachments in its own reply.
    // The ruling holds at most 6 images -- a file that does not
    // fit beside the ones that stay is dropped the same visible way, and the
    // full list is RuleQuestionResult::dropped_attachments.
    struct RulingAttachments
    {
        std::vector<Storage::ChannelAttachmentInput> files;
        std::vector<int> remove;
        std::vector<channel_attachments::DroppedChannelAttachment> dropped;
    };
    // The proposed-answers extension's `chosen_proposal_id` (default
    // nullopt — every prior caller stands unchanged): accepts one of the question's proposals as
    // the ruling. When `answer_text` is empty, the proposal's own body
    // becomes the answer verbatim (accept-as-is); non-empty `answer_text`
    // always wins (the admin's synthesis, whether or not it drew on the
    // proposal), matching chosenOption's "an option pick plus a caveat"
    // precedent. Either way the decision memory notes which proposal (and
    // whose) the ruling accepted — the attribution the storage-layer
    // accepted_proposal_id column alone doesn't narrate.
    [[nodiscard]] std::expected<RuleQuestionResult, Error> rule_question(
        ToolDeps& deps,
        std::string_view question_id,
        const std::string& answer_text,
        std::optional<std::int64_t> chosen_option,
        std::optional<std::int64_t> principal_id,
        std::optional<std::string> chosen_proposal_id = std::nullopt,
        // A line the decision memory carries after the answer text -- the node
        // and chart revision that allowed an agent to rule. "" = none (every human ruling).
        const std::string& ruling_note = std::string(),
        // The ruling's files (default: none -- every prior caller stands unchanged).
        const RulingAttachments& attachments = RulingAttachments());

    // A human re-tiers an OPEN question, shared by the tool's `update` `tier`
    // and the dashboard's PATCH /api/work/questions/:id. The CALLER authorizes (the tool: Maintainer via
    // authorize_content_edit; the route: its admin gate). The old tier and ruling node land in the edit trail;
    // the new ruling node comes from the governing chart and its matching question class; the new ruler
    // (and the class's tell[] nodes) is woken; the user is told by nothing but the open question row.
    struct RetierQuestionResult
    {
        int tier = 0;
        std::string ruled_by_node; // "" = the user
    };
    [[nodiscard]] std::expected<RetierQuestionResult, Error> retier_question(
        ToolDeps& deps, std::string_view question_id, int tier, std::optional<std::int64_t> principal_id);

    // Posing
    // questions, shared by the tool's `ask` action and POST /api/work/questions
    // (ONE creation flow for both doors). The CALLER authorizes and resolves the
    // target, as rule_question and retier_question above require of theirs: the
    // tool with resolve_plan_argument + resolve_work_scope, the route with its
    // own workspace gate.
    struct AskQuestionsTarget
    {
        std::string plan_id;                      // a RESOLVED plan id; "" = loose to the team
        std::int64_t workspace_id = 0;            // used when plan_id is empty; otherwise the plan's workspace wins
        std::optional<std::int64_t> repo_id;      // the tool's `repo`; the route leaves it unset
        std::optional<std::int64_t> principal_id; // question.author_id; nullopt = the operator
        // What the caller may do with an attachment item given by `path`
        // (QuestionAttachments.hpp). The default is the hard refusal
        // of every HTTP door (PathForm::Refuse, kPathRefusedMessage): a route
        // leaves it alone. The tool passes question_attachments::path_access(deps,
        // context), the ONE rule of the `work` tool -- an agent session of this
        // machine reads the file, the operator and a remote principal are refused
        // -- so its reader lives exactly as long as the tool call that made it.
        // (A `bool allow_attachment_path` would not do: the rule
        // depends on the caller, which a bool cannot carry.)
        question_attachments::PathAccess attachment_paths;
    };
    struct AskedQuestion
    {
        std::string question_id;
        int tier = 2;
        std::string tier_source;   // asker | rule | default (default: reply-only, stored as asker)
        std::string ruled_by_node; // "" = the user
        // The draft carried an `attachments` value, and what the parser refused
        // of it (each entry is already one visible "[attachment not delivered:
        // ...]" line on the stored body). The accepted images are on the stored
        // question: read them back from the store.
        bool attachments_given = false;
        std::vector<channel_attachments::DroppedChannelAttachment> dropped_attachments;
    };
    // `arguments` is the tool's own argument object: `questions`[] and the
    // top-level `tier` are read, nothing else. In this order: parse the drafts
    // (options normalised, priority words, tier, the attachment parser), refuse
    // an empty batch, tier each draft (the asker's proposal raised by the
    // governing chart's question classes, the ruling node), create the questions
    // and their images in one write-queue job, embed, write the raised_by links
    // (agent sessions only: deps.own_agent_session_id), route. The result is in
    // creation order. Every caller mistake is ErrorCode::InvalidParams.
    //
    // Runs with or without the dispatch mutex held: every write-queue wait is
    // inside UnlockForSlowIo on deps.dispatch_mutex_held_by_caller, so a route
    // under authed() sets that (and dispatch_holder_for_caller) as the PATCH
    // route does for rule_question.
    [[nodiscard]] std::expected<std::vector<AskedQuestion>, Error> ask_questions(
        ToolDeps& deps, const nlohmann::json& arguments, const AskQuestionsTarget& target);

    // Test seam for the release-tip resolve
    // (goal get, goals list, reach). The real resolve is
    // `git rev-parse HEAD` through run_git_bounded (3000 ms), run inside
    // UnlockForSlowIo. `timeout_ms` overrides that bound. `before_git` runs
    // right before each spawn, i.e. inside the unlocked window. Pass
    // nullopt to clear. Tests only.
    struct ReleaseTipTestHooks
    {
        std::optional<int> timeout_ms;
        std::function<void()> before_git;
    };
    void set_release_tip_test_hooks_for_test(std::optional<ReleaseTipTestHooks> hooks);
} // namespace kaarne::Mcp::Tools
