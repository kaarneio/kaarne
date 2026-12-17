// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Mcp/Tools/ToolsWork.hpp"

#include "kaarne/Env.hpp"
#include "kaarne/Json.hpp"
#include "kaarne/Mcp/RoleBinding.hpp"
#include "kaarne/Mcp/RoleCapabilities.hpp"
#include "kaarne/Mcp/TaskDeliverables.hpp" // deliverables: examine, measure, state
#include "kaarne/Mcp/ToolDeps.hpp"
#include "kaarne/Mcp/Tools/RepoTarget.hpp"
#include "kaarne/Mcp/Tools/ToolHelpers.hpp"
#include "kaarne/Mcp/Tools/IdPrefix.hpp"
#include "kaarne/Mcp/Tools/QuestionAttachments.hpp" // The one attachment parser
#include "kaarne/Mcp/Tools/ToolsOrchestrator.hpp" // deliver_question_ruling
#include "kaarne/Mcp/Tools/ResultBudget.hpp"
#include "kaarne/Mcp/Tools/WaitInbound.hpp" // ack_inbound_for_caller
#include "kaarne/Orchestrator/WaitAttachments.hpp" // get saveAttachments writes into the caller's attachment folder
#include "kaarne/Orchestrator/Worktree.hpp" // run_git_bounded for the release tip
#include "kaarne/Storage/AgentSessionStore.hpp"
#include "kaarne/Storage/ChangeStore.hpp"
#include "kaarne/Storage/Embeddings.hpp"
#include "kaarne/Storage/GateAttestationStore.hpp"
#include "kaarne/Storage/GoalGateStore.hpp"
#include "kaarne/Storage/MemoryStore.hpp"
#include "kaarne/Storage/OrgChartStore.hpp"      // tiers, resolve_org_chart
#include "kaarne/Storage/RepoStore.hpp"
#include "kaarne/Storage/ReviewStore.hpp"
#include "kaarne/Storage/RolePolicyStore.hpp"
#include "kaarne/Storage/SessionReportStore.hpp"
#include "kaarne/Storage/Statement.hpp"
#include "kaarne/Storage/SymbolStore.hpp"
#include "kaarne/Storage/TaskDeliverableStore.hpp"
#include "kaarne/Storage/WakeEventStore.hpp"
#include "kaarne/Storage/WorkspaceStore.hpp"
#include "kaarne/Storage/WorkStore.hpp"
#include "kaarne/TextUtils.hpp"
#include "kaarne/Utf8Path.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <initializer_list>
#include <iostream>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>

namespace kaarne::Mcp::Tools
{
    namespace
    {
        [[nodiscard]] std::expected<std::optional<std::string>, Error> expand_work_id(
            Storage::Database& db, std::string& id, std::string_view expected_kind = {})
        {
            auto kind = Storage::resolve_work_id(db, id);
            if (!kind) { return std::unexpected(make_internal_error(kind.error().message)); }
            if (*kind || !is_id_prefix(id)) { return *kind; }
            auto matches = Storage::resolve_work_id_prefix(db, id);
            if (!matches) { return std::unexpected(make_internal_error(matches.error().message)); }
            std::vector<std::string> candidates;
            std::optional<std::string> found_kind;
            for (const auto& hit : matches->candidates)
            {
                if (expected_kind.empty() || hit.kind == expected_kind)
                {
                    candidates.push_back(hit.id);
                    found_kind = hit.kind;
                }
            }
            if (candidates.empty()) { return std::optional<std::string>{}; }
            auto chosen = choose_id_prefix(id, candidates, "work");
            if (!chosen) { return std::unexpected(chosen.error()); }
            id = *chosen;
            return found_kind;
        }

        // The 4-point priority vocabulary, importance's words verbatim —
        // the tool speaks words, storage
        // speaks the int.
        [[nodiscard]] std::expected<int, Error> parse_priority(const std::string& priority)
        {
            if (priority == "low") { return 0; }
            if (priority == "normal") { return 1; }
            if (priority == "high") { return 2; }
            if (priority == "critical") { return 3; }
            return std::unexpected(Error{
                .code = ErrorCode::InvalidParams,
                .message = "work: `priority` must be \"low\", \"normal\", \"high\", or \"critical\"",
            });
        }

        [[nodiscard]] const char* priority_word(int priority)
        {
            switch (priority)
            {
                case 0: return "low";
                case 2: return "high";
                case 3: return "critical";
                default: return "normal";
            }
        }

        // The link kinds the grammar names. `path` (an absolute path on the machine
        // Kaarne runs on) and `url` (an http(s) link) are new; both are free text in the table (target_kind is not
        // a foreign key), so this is the only place they are checked. `change` is the waits_on target kind
        // (WorkStore validates that one further). An unknown kind is refused with the list, never stored.
        [[nodiscard]] bool is_control_free(const std::string& text)
        {
            return std::none_of(text.begin(), text.end(), [](unsigned char c) { return c < 0x20 || c == 0x7f; });
        }

        // The ONE list of accepted link kinds: the check and the refusal text are both built from it, so they cannot drift.
        constexpr std::array<std::string_view, 12> kLinkKinds{
            "file", "symbol", "memory", "session", "commit", "task", "plan", "question", "journal_entry", "change", "path", "url"};

        [[nodiscard]] std::string link_kinds_joined()
        {
            std::string joined;
            for (const auto kind : kLinkKinds)
            {
                joined += joined.empty() ? "" : "|";
                joined += kind;
            }
            return joined;
        }

        [[nodiscard]] std::optional<std::string> link_target_refusal(const std::string& kind, const std::string& target)
        {
            if (std::find(kLinkKinds.begin(), kLinkKinds.end(), std::string_view{kind}) == kLinkKinds.end())
            {
                return "unknown link `targetKind` `" + kind + "` -- use " + link_kinds_joined();
            }
            if (kind == "path")
            {
                const bool drive = target.size() >= 3 && std::isalpha(static_cast<unsigned char>(target[0])) != 0 && target[1] == ':' &&
                                   (target[2] == '/' || target[2] == '\\');
                const bool unc = target.size() >= 3 && (target.compare(0, 2, "\\\\") == 0 || target.compare(0, 2, "//") == 0);
                const bool posix = !target.empty() && target[0] == '/';
                if (!(drive || unc || posix) || !is_control_free(target))
                {
                    return "a `path` link needs an absolute path (`D:/dir/file` or `/dir/file`) with no control characters";
                }
            }
            else if (kind == "url")
            {
                const auto lower_starts = [&](std::string_view prefix) {
                    return target.size() > prefix.size() &&
                           std::equal(prefix.begin(), prefix.end(), target.begin(), [](char a, char b) {
                               return a == static_cast<char>(std::tolower(static_cast<unsigned char>(b)));
                           });
                };
                const bool spaced = std::any_of(target.begin(), target.end(), [](unsigned char c) { return std::isspace(c) != 0; });
                if (!(lower_starts("http://") || lower_starts("https://")) || spaced || !is_control_free(target))
                {
                    return "a `url` link needs an http:// or https:// address with no spaces";
                }
            }
            return std::nullopt;
        }

        // Same links wire shape as remember's (targetKind/targetId/
        // relation) — one convention across every linking tool.
        [[nodiscard]] std::expected<std::vector<Storage::WorkLink>, Error> parse_links(const nlohmann::json& parent)
        {
            std::vector<Storage::WorkLink> links;
            if (!parent.contains("links") || !parent.at("links").is_array())
            {
                return links;
            }
            for (const auto& link_json : parent.at("links"))
            {
                if (!link_json.is_object() || !link_json.contains("targetKind") || !link_json.contains("targetId"))
                {
                    return std::unexpected(Error{
                        .code = ErrorCode::InvalidParams,
                        .message = "work: each `links` entry needs `targetKind` and `targetId`",
                    });
                }
                Storage::WorkLink link;
                if (!link_json.at("targetKind").is_string() || !link_json.at("targetId").is_string())
                {
                    return std::unexpected(Error{
                        .code = ErrorCode::InvalidParams,
                        .message = "work: `targetKind` and `targetId` of a `links` entry must be strings",
                    });
                }
                link.target_kind = link_json.at("targetKind").get<std::string>();
                link.target_id = link_json.at("targetId").get<std::string>();
                if (auto why = link_target_refusal(link.target_kind, link.target_id))
                {
                    return std::unexpected(Error{.code = ErrorCode::InvalidParams, .message = "work: " + *why});
                }
                if (link_json.contains("relation") && link_json.at("relation").is_string())
                {
                    link.relation = link_json.at("relation").get<std::string>();
                }
                links.push_back(std::move(link));
            }
            return links;
        }

        // work(action="update")'s `unlink`
        // -- the waits_on links to remove from a task, in the `links` wire
        // shape (targetKind/targetId/relation). `relation` defaults to
        // "waits_on", the one removable relation; another value is passed on
        // as given and the STORE refuses it in words (one place for the rule).
        [[nodiscard]] std::expected<std::vector<Storage::WorkLink>, Error> parse_unlinks(const nlohmann::json& parent)
        {
            std::vector<Storage::WorkLink> links;
            if (!parent.contains("unlink"))
            {
                return links;
            }
            const auto bad_shape = [] {
                return std::unexpected(Error{
                    .code = ErrorCode::InvalidParams,
                    .message = "work: `unlink` is an array of {targetKind, targetId} (strings) naming the waits_on links to remove from a "
                               "task; `relation` may be given and must be \"waits_on\"",
                });
            };
            if (!parent.at("unlink").is_array())
            {
                return bad_shape();
            }
            for (const auto& link_json : parent.at("unlink"))
            {
                if (!link_json.is_object() || !link_json.contains("targetKind") || !link_json.at("targetKind").is_string() ||
                    !link_json.contains("targetId") || !link_json.at("targetId").is_string() ||
                    (link_json.contains("relation") && !link_json.at("relation").is_string()))
                {
                    return bad_shape();
                }
                Storage::WorkLink link;
                link.target_kind = link_json.at("targetKind").get<std::string>();
                link.target_id = link_json.at("targetId").get<std::string>();
                link.relation = link_json.contains("relation") ? link_json.at("relation").get<std::string>() : std::string("waits_on");
                links.push_back(std::move(link));
            }
            return links;
        }

        [[nodiscard]] nlohmann::json links_json(const std::vector<Storage::WorkLink>& links)
        {
            nlohmann::json out = nlohmann::json::array();
            for (const auto& link : links)
            {
                nlohmann::json row{{"targetKind", link.target_kind}, {"targetId", link.target_id}, {"relation", link.relation}};
                if (link.target_resolved)
                {
                    row["targetResolved"] = *link.target_resolved; // waits_on links only
                }
                out.push_back(std::move(row));
            }
            return out;
        }

        // remember's resolve_write_provenance semantics (an unresolvable
        // repo/workspace is a refused error, repo carries the
        // authorization gate, repo+workspace together is a contradiction)
        // with one difference dictated by the schema: work rows are team
        // objects (workspace_id NOT NULL), so when
        // `require_workspace` is set, "neither argument" is itself an
        // error rather than a global default.
        [[nodiscard]] std::expected<Storage::WorkProvenance, Error> resolve_work_scope(
            ToolDeps& deps, const nlohmann::json& arguments, const CallContext& context, bool require_workspace)
        {
            Storage::WorkProvenance provenance;
            if (context.principal)
            {
                provenance.author_id = context.principal->principal_id;
            }

            const bool has_repo =
                arguments.contains("repo") && arguments.at("repo").is_string() && !arguments.at("repo").get<std::string>().empty();
            const bool has_workspace = arguments.contains("workspace") && arguments.at("workspace").is_string() &&
                !arguments.at("workspace").get<std::string>().empty();
            if (has_repo && has_workspace)
            {
                return std::unexpected(Error{
                    .code = ErrorCode::InvalidParams,
                    .message = "work: `repo` already implies a workspace — pass one or the other, not both",
                });
            }

            if (has_repo)
            {
                const auto repo_arg = arguments.at("repo").get<std::string>();
                // A name through the one resolver -- an old name of a
                // renamed or moved repo answers to its row, and the workspace below is the row's own.
                auto named = find_named_repo(deps.db, repo_arg, context, Storage::Role::Contributor);
                if (!named)
                {
                    return std::unexpected(std::move(named).error());
                }
                if (!*named)
                {
                    return std::unexpected(Error{
                        .code = ErrorCode::InvalidParams,
                        .message = "work: \"" + repo_arg + "\" has never been indexed — index it first, or pass `workspace`",
                    });
                }
                const std::int64_t repo_id = (*named)->repo_id;
                provenance.repo_id = repo_id;

                auto workspace_id = Storage::repo_workspace_id(deps.db, repo_id);
                if (!workspace_id)
                {
                    return std::unexpected(make_internal_error(workspace_id.error().message));
                }
                if (!*workspace_id)
                {
                    return std::unexpected(Error{
                        .code = ErrorCode::InvalidParams,
                        .message = "work: \"" + repo_arg + "\" belongs to no workspace — assign it first (--assign-repo), or pass `workspace`",
                    });
                }
                provenance.workspace_id = **workspace_id;
                return provenance;
            }

            if (has_workspace)
            {
                const auto workspace_arg = arguments.at("workspace").get<std::string>();
                auto workspace_id = Storage::find_workspace_id(deps.db, workspace_arg);
                if (!workspace_id)
                {
                    return std::unexpected(make_internal_error(workspace_id.error().message));
                }
                if (!*workspace_id)
                {
                    return std::unexpected(Error{
                        .code = ErrorCode::InvalidParams,
                        .message = "work: no workspace \"" + workspace_arg + "\" — create it first (--add-workspace)",
                    });
                }
                provenance.workspace_id = **workspace_id;
                return provenance;
            }

            if (require_workspace)
            {
                return std::unexpected(Error{
                    .code = ErrorCode::InvalidParams,
                    .message = "work: plans and tasks are workspace-scoped (there is no global work item) — pass `workspace`, or `repo` to imply one",
                });
            }
            return provenance;
        }

        // The workspace a plan/task/question lives in — needed by
        // the content-edit gate below, which is scoped per-workspace the
        // same way authorize_repo_target's own membership check is.
        // `kind` is one of resolve_work_id's own vocabulary ("plan" |
        // "task" | "question").
        [[nodiscard]] std::expected<std::int64_t, Error> work_entity_workspace_id(
            Storage::Database& db, std::string_view kind, std::string_view id)
        {
            // The per-kind SELECT
            // lives in WorkStore (find_work_entity_workspace_id).
            auto found = Storage::find_work_entity_workspace_id(db, kind, id);
            if (!found)
            {
                return std::unexpected(found.error());
            }
            if (!*found)
            {
                return std::unexpected(make_internal_error("work: `" + std::string(id) + "` vanished mid-update"));
            }
            return **found;
        }

        // Propose/accept editability of plan/task/question rows:
        // correcting a row's own title/summary/doc_path/body
        // after the fact is a curator's act, matching memory(action=
        // "update")'s own documented reasoning ("re-ranking or retiring
        // someone else's memory is a curator's act, not an ordinary
        // write") — Maintainer, one tier above the Contributor floor the
        // rest of action="update" (status/priority/links/goal) sits at.
        // Stdio/operator bypasses this exactly like authorize_repo_target's
        // own comment explains: "no membership concept applies to a
        // caller who IS the machine's own operator."
        [[nodiscard]] std::expected<void, Error> authorize_content_edit(
            ToolDeps& deps, std::string_view kind, std::string_view id, const CallContext& context)
        {
            if (context.transport != CallContext::Transport::Http)
            {
                return {};
            }
            auto workspace_id = work_entity_workspace_id(deps.db, kind, id);
            if (!workspace_id)
            {
                return std::unexpected(workspace_id.error());
            }
            auto role = Storage::membership_role(deps.db, *workspace_id, context.principal->principal_id);
            if (!role)
            {
                return std::unexpected(make_internal_error(role.error().message));
            }
            if (!*role || **role < Storage::Role::Maintainer)
            {
                return std::unexpected(make_forbidden(
                    "editing a plan/task/question's title, summary, doc_path, or body — or a goal stage's "
                    "title — needs Maintainer in this workspace — correcting already-written content is a curator's act "
                    "(memory(action=\"update\")'s own precedent), not an ordinary write"));
            }
            return {};
        }

        // The tier an agent-raised question gets when it names none.
        constexpr int kAgentDefaultQuestionTier = 1;
        // The transient tier_source of a draft that took the default (response-only, never stored).
        constexpr const char* kDefaultTierSource = "default";

        // A `tier` argument (the asker's proposal, or a human's re-tier) is the
        // integer 1, 2 or 3.
        [[nodiscard]] std::expected<int, Error> parse_tier_value(const nlohmann::json& value)
        {
            if (!value.is_number_integer() || value.get<std::int64_t>() < 1 || value.get<std::int64_t>() > 3)
            {
                return std::unexpected(Error{.code = ErrorCode::InvalidParams,
                    .message = "work: `tier` is the integer 1, 2 or 3 (1 = routine, 2 = design within the plan, 3 = the user's alone)"});
            }
            return static_cast<int>(value.get<std::int64_t>());
        }

        // questions[] entries — {title, body?, anchor?, priority?, tier?,
        // options?: [{label, body?, recommended?}], links?}. The tool owns
        // options' shape (storage stores opaque TEXT): normalized here so
        // the UI can trust every stored options_json to be an array of
        // {label, body, recommended}.
        //
        // An entry with no tier of its own, under a call
        // with none either, is born at tier 1 when `agent_caller` (an agent session raised it) and
        // tier 2 otherwise (a human or the operator). Such a draft carries the transient
        // tier_source kDefaultTierSource until tier_question_drafts decides it; that string is
        // never stored (the question.tier_source column keeps asker|rule|human).
        //
        // An entry's `attachments` go through the one
        // parser (QuestionAttachments.hpp) with the caller's `paths` (path_access: who may attach a file by path); the accepted images
        // land in draft.attachments (stored with the question) and `attachment_reports`
        // gets one entry per draft, same index. A refused entry is NOT folded into the body
        // here: the caller does that with fold_dropped_attachment_lines AFTER tiering, so the
        // name of a file that was not delivered never matches a question class.
        struct DraftAttachmentReport
        {
            bool given = false; // the entry carried an `attachments` value
            std::vector<question_attachments::DroppedAttachment> dropped;
        };

        void fold_dropped_attachment_lines(std::vector<Storage::QuestionDraft>& drafts, const std::vector<DraftAttachmentReport>& reports)
        {
            for (std::size_t i = 0; i < drafts.size() && i < reports.size(); ++i)
            {
                drafts[i].body = channel_attachments::fold_dropped_markers(std::move(drafts[i].body), reports[i].dropped);
            }
        }

        [[nodiscard]] std::expected<std::vector<Storage::QuestionDraft>, Error> parse_question_drafts(
            const nlohmann::json& arguments, bool agent_caller, const question_attachments::PathAccess& paths,
            std::vector<DraftAttachmentReport>& attachment_reports)
        {
            attachment_reports.clear();
            std::vector<Storage::QuestionDraft> drafts;
            if (!arguments.contains("questions"))
            {
                return drafts;
            }
            nlohmann::json questions_value = arguments.at("questions");
            // A session-pinned MCP client's cached (stale) tool schema can
            // silently coerce the `questions` array to its JSON-encoded
            // string form before it ever reaches this server, while scalar
            // params pass through untouched — a half-visible failure the
            // caller has no way to self-diagnose (returning empty would be
            // the same as if `questions` had never been given at all). One
            // parse attempt as JSON when it arrives as a string: decodes
            // to an array, treated exactly as if it had arrived as one;
            // anything else (unparseable, or valid JSON that isn't an
            // array) falls through to the same empty return below.
            if (questions_value.is_string())
            {
                try
                {
                    auto parsed = nlohmann::json::parse(questions_value.get<std::string>());
                    if (parsed.is_array())
                    {
                        questions_value = std::move(parsed);
                    }
                }
                catch (const nlohmann::json::parse_error&)
                {
                    // Leave questions_value as the original string --
                    // falls through to the !is_array() empty return below.
                }
            }
            if (!questions_value.is_array())
            {
                return drafts;
            }
            for (const auto& question_json : questions_value)
            {
                if (!question_json.is_object() || !question_json.contains("title") || !question_json.at("title").is_string())
                {
                    return std::unexpected(Error{
                        .code = ErrorCode::InvalidParams, .message = "work: each `questions` entry needs a string `title`"});
                }
                Storage::QuestionDraft draft;
                draft.title = question_json.at("title").get<std::string>();
                if (question_json.contains("body") && question_json.at("body").is_string())
                {
                    draft.body = question_json.at("body").get<std::string>();
                }
                if (question_json.contains("anchor") && question_json.at("anchor").is_string())
                {
                    draft.anchor = question_json.at("anchor").get<std::string>();
                }
                if (question_json.contains("priority") && question_json.at("priority").is_string())
                {
                    auto priority = parse_priority(question_json.at("priority").get<std::string>());
                    if (!priority)
                    {
                        return std::unexpected(std::move(priority).error());
                    }
                    draft.priority = *priority;
                }
                // The asker's proposed tier -- this entry's own, else the call's
                // top-level `tier`, else the default (1 for an agent caller, 2 otherwise).
                if (question_json.contains("tier"))
                {
                    auto tier = parse_tier_value(question_json.at("tier"));
                    if (!tier)
                    {
                        return std::unexpected(std::move(tier).error());
                    }
                    draft.tier = *tier;
                }
                else if (arguments.contains("tier"))
                {
                    auto tier = parse_tier_value(arguments.at("tier"));
                    if (!tier)
                    {
                        return std::unexpected(std::move(tier).error());
                    }
                    draft.tier = *tier;
                }
                else if (agent_caller)
                {
                    draft.tier = kAgentDefaultQuestionTier;
                    draft.tier_source = kDefaultTierSource;
                }
                if (question_json.contains("options") && question_json.at("options").is_array())
                {
                    nlohmann::json normalized = nlohmann::json::array();
                    for (const auto& option : question_json.at("options"))
                    {
                        if (!option.is_object() || !option.contains("label") || !option.at("label").is_string())
                        {
                            return std::unexpected(Error{
                                .code = ErrorCode::InvalidParams,
                                .message = "work: each question `options` entry needs a string `label`"});
                        }
                        normalized.push_back(nlohmann::json{
                            {"label", option.at("label").get<std::string>()},
                            {"body", option.contains("body") && option.at("body").is_string() ? option.at("body").get<std::string>() : ""},
                            {"recommended", option.contains("recommended") && option.at("recommended").is_boolean() && option.at("recommended").get<bool>()},
                        });
                    }
                    if (!normalized.empty())
                    {
                        draft.options_json = normalized.dump();
                    }
                }
                auto links = parse_links(question_json);
                if (!links)
                {
                    return std::unexpected(std::move(links).error());
                }
                draft.links = std::move(*links);
                DraftAttachmentReport report;
                if (question_json.contains("attachments") && !question_json.at("attachments").is_null())
                {
                    auto batch = question_attachments::parse_question_attachments(question_json.at("attachments"), paths);
                    if (!batch)
                    {
                        return std::unexpected(Error{.code = ErrorCode::InvalidParams, .message = "work: " + batch.error()});
                    }
                    report.given = true;
                    draft.attachments = std::move(batch->accepted);
                    report.dropped = std::move(batch->dropped);
                }
                attachment_reports.push_back(std::move(report));
                drafts.push_back(std::move(draft));
            }
            return drafts;
        }

        // What `ask` and `plan` answer about the images of the questions
        // they just created. Each question that carried an `attachments` value gets, on its
        // own `tiers[]` entry, `attachments` [{n, name, mediaType, bytes}] (read back from the
        // store: the stored name and size, not the request's) and `droppedAttachments`
        // [{name, mediaType, reason}]; every refused entry is also listed in the returned
        // top-level array with its questionId, and named in `text`. Nothing is added for a
        // call without attachments, so its reply keeps its shape.
        [[nodiscard]] nlohmann::json report_question_attachments(
            ToolDeps& deps, const std::vector<std::string>& question_ids, const std::vector<DraftAttachmentReport>& reports,
            nlohmann::json& tiers, std::string& text)
        {
            nlohmann::json all_dropped = nlohmann::json::array();
            const bool any = std::any_of(reports.begin(), reports.end(), [](const DraftAttachmentReport& r) { return r.given; });
            if (!any)
            {
                return all_dropped;
            }
            auto stored = Storage::list_question_attachments_for(deps.db, question_ids);
            for (std::size_t i = 0; i < question_ids.size() && i < reports.size() && i < tiers.size(); ++i)
            {
                if (!reports[i].given)
                {
                    continue;
                }
                std::vector<Storage::QuestionAttachmentRecord> on_question;
                if (stored)
                {
                    if (auto found = stored->find(question_ids[i]); found != stored->end())
                    {
                        for (const auto& record : found->second)
                        {
                            if (record.slot == Storage::QuestionAttachmentSlot::Question)
                            {
                                on_question.push_back(record);
                            }
                        }
                    }
                }
                tiers[i]["attachments"] = question_attachments::attachments_json(on_question);
                tiers[i]["droppedAttachments"] = channel_attachments::dropped_json(reports[i].dropped);
                const std::string short_id = question_ids[i].substr(0, 8) + "…";
                if (!on_question.empty())
                {
                    text += "  " + short_id + " " + std::to_string(on_question.size()) + " image(s) attached\n";
                }
                for (const auto& dropped : reports[i].dropped)
                {
                    all_dropped.push_back(nlohmann::json{{"questionId", question_ids[i]}, {"name", dropped.name},
                        {"mediaType", dropped.media_type}, {"reason", dropped.reason}});
                    text += "  " + short_id + " " + channel_attachments::fold_dropped_markers({}, {dropped}) + "\n";
                }
            }
            return all_dropped;
        }

        // The edit-history read exposure, shared by plan/task/
        // question: {field, oldValue, editedBy?, editedAt, reason?} (the
        // `reason` key — present only on
        // whichever rows a caller actually gave one for; today that's
        // just a plan's `goal` field via `goalReason`), oldest first
        // (list_edit_history's own order — a real history reads
        // chronologically). Omitted from the parent object entirely when
        // empty (this file's standing nullable-omission style), so a
        // never-edited row's JSON looks unchanged.
        // v135: a typed note row's kind and
        // headline; a note without them gains no key (its JSON is unchanged).
        void append_note_type(nlohmann::json& item, const Storage::EditHistoryEntry& entry)
        {
            if (entry.note_kind)
            {
                item["noteKind"] = *entry.note_kind;
            }
            if (entry.note_title)
            {
                item["noteTitle"] = *entry.note_title;
            }
        }

        [[nodiscard]] nlohmann::json edit_history_json(const std::vector<Storage::EditHistoryEntry>& history)
        {
            nlohmann::json out = nlohmann::json::array();
            for (const auto& entry : history)
            {
                nlohmann::json item{
                    {"field", entry.field_name},
                    {"oldValue", entry.old_value},
                    {"editedAt", entry.edited_at},
                };
                if (entry.edited_by)
                {
                    item["editedBy"] = *entry.edited_by;
                }
                if (entry.field_name == Storage::kNoteField)
                {
                    // A task's note row: the text in `reason`
                    // is the ~80-character preview, so it goes out as
                    // `preview`, never as a `reason` a reader could take for
                    // the whole note.
                    item["kind"] = "note";
                    item["preview"] = entry.reason ? *entry.reason : std::string{};
                    append_note_type(item, entry);
                }
                else if (entry.reason)
                {
                    item["reason"] = *entry.reason;
                }
                out.push_back(std::move(item));
            }
            return out;
        }

        // One proposal's wire shape: {proposalId, authorId?,
        // body, proposedAt}. `authorId` is the bare principal id (the MCP
        // side never resolves slugs — that's the HTTP layer's
        // work_question_row_json convention); omitted entirely when the
        // proposal has none, same nullable-omission style as every other
        // field in this file.
        [[nodiscard]] nlohmann::json proposal_json(const Storage::ProposalRow& proposal)
        {
            nlohmann::json out{
                {"proposalId", proposal.proposal_id},
                {"body", proposal.body},
                {"proposedAt", proposal.created_at},
            };
            if (proposal.author_id)
            {
                out["authorId"] = *proposal.author_id;
            }
            // The proposal's images, metadata only.
            if (!proposal.attachments.empty())
            {
                out["attachments"] = question_attachments::attachments_json(proposal.attachments);
            }
            return out;
        }

        [[nodiscard]] nlohmann::json question_json(const Storage::QuestionRow& question)
        {
            nlohmann::json out{
                {"questionId", question.question_id},
                {"title", question.title},
                {"status", question.status},
                {"priority", priority_word(question.priority)},
                {"links", links_json(question.links)},
                {"updatedAt", question.updated_at},
                {"tier", question.tier},
                {"tierSource", question.tier_source},
                {"ruledBy", question.ruled_by_node.empty() ? std::string("user") : question.ruled_by_node},
            };
            // The read-exposure — proposals accumulated on this
            // question, visible before AND after ruling, so a human/agent
            // can see what was proposed either way.
            if (!question.proposals.empty())
            {
                nlohmann::json proposals = nlohmann::json::array();
                for (const auto& proposal : question.proposals)
                {
                    proposals.push_back(proposal_json(proposal));
                }
                out["proposals"] = std::move(proposals);
            }
            if (!question.accepted_proposal_id.empty())
            {
                out["acceptedProposalId"] = question.accepted_proposal_id;
            }
            if (!question.plan_id.empty())
            {
                out["planId"] = question.plan_id;
            }
            if (!question.body.empty())
            {
                out["body"] = question.body;
            }
            if (!question.options_json.empty())
            {
                auto options = nlohmann::json::parse(question.options_json, nullptr, false);
                out["options"] = options.is_discarded() ? nlohmann::json::array() : options;
            }
            if (!question.anchor.empty())
            {
                out["anchor"] = question.anchor;
            }
            if (!question.answer.empty())
            {
                out["answer"] = question.answer;
            }
            if (question.chosen_option)
            {
                out["chosenOption"] = *question.chosen_option;
            }
            if (!question.answered_at.empty())
            {
                out["answeredAt"] = question.answered_at;
            }
            if (!question.edit_history.empty())
            {
                out["editHistory"] = edit_history_json(question.edit_history);
            }
            // The images asked with the question and the
            // images of its ruling -- [{n, name, mediaType, bytes}], never the
            // bytes; omitted when there are none (this file's nullable style).
            // An accepted proposal's images stay on proposals[].attachments.
            if (!question.attachments.empty())
            {
                out["attachments"] = question_attachments::attachments_json(question.attachments);
            }
            if (!question.answer_attachments.empty())
            {
                out["answerAttachments"] = question_attachments::attachments_json(question.answer_attachments);
            }
            return out;
        }

        [[nodiscard]] std::expected<std::vector<Storage::TaskDraft>, Error> parse_task_drafts(const nlohmann::json& arguments)
        {
            std::vector<Storage::TaskDraft> drafts;
            if (!arguments.contains("tasks") || !arguments.at("tasks").is_array())
            {
                return drafts;
            }
            for (const auto& task_json : arguments.at("tasks"))
            {
                if (!task_json.is_object() || !task_json.contains("title") || !task_json.at("title").is_string())
                {
                    return std::unexpected(Error{
                        .code = ErrorCode::InvalidParams,
                        .message = "work: each `tasks` entry needs a string `title`",
                    });
                }
                Storage::TaskDraft draft;
                draft.title = task_json.at("title").get<std::string>();
                if (task_json.contains("body") && task_json.at("body").is_string())
                {
                    draft.body = task_json.at("body").get<std::string>();
                }
                if (task_json.contains("priority") && task_json.at("priority").is_string())
                {
                    auto priority = parse_priority(task_json.at("priority").get<std::string>());
                    if (!priority)
                    {
                        return std::unexpected(std::move(priority).error());
                    }
                    draft.priority = *priority;
                }
                // Born already overriding the
                // owning plan's default goal — validated storage-side.
                if (task_json.contains("goal") && task_json.at("goal").is_string())
                {
                    draft.goal_id = task_json.at("goal").get<std::string>();
                }
                // Same creation-time support extended to
                // stages — validated storage-side against this task's
                // own resolved goal.
                if (task_json.contains("stage") && task_json.at("stage").is_string())
                {
                    draft.stage_id = task_json.at("stage").get<std::string>();
                }
                auto links = parse_links(task_json);
                if (!links)
                {
                    return std::unexpected(std::move(links).error());
                }
                draft.links = std::move(*links);
                drafts.push_back(std::move(draft));
            }
            return drafts;
        }

        // The whole
        // closedBySessionId/selfClosed answer is derivable purely from the
        // links this task already carries: the `closed_by` row this same
        // file's handle_work_update_one writes at close time names WHO,
        // and a `spawned`/`worked_in` row to that SAME session_id (written
        // much earlier, at that session's birth — AgentSessionStore.cpp's
        // `spawned` write / ToolsMemory.cpp's `worked_in` write, both
        // owner=task/target=session) says whether that closer's own
        // origin IS this task. No extra query needed at read time — `work
        // get`/`work list` already fetch `links` for every task.
        [[nodiscard]] std::optional<std::string> closed_by_session_id(const std::vector<Storage::WorkLink>& links)
        {
            for (const auto& link : links)
            {
                if (link.relation == "closed_by" && link.target_kind == "session")
                {
                    return link.target_id;
                }
            }
            return std::nullopt;
        }

        [[nodiscard]] bool is_self_closed(const std::vector<Storage::WorkLink>& links, const std::string& closed_by_session)
        {
            for (const auto& link : links)
            {
                if (link.target_kind == "session" && link.target_id == closed_by_session &&
                    (link.relation == "spawned" || link.relation == "worked_in"))
                {
                    return true;
                }
            }
            return false;
        }

        // The record partition: a task/plan read is (a) the record, (b) its notes
        // log, (c) its attestation stream, (d) its links, and only (a) plus
        // the newest note (clipped) and a one-line attestation summary ride
        // along by default. Everything else is on request, bounded.
        constexpr std::size_t kNoteListingClipBytes = 600;
        constexpr std::size_t kAttestationSummaryBytes = 100;
        constexpr std::int64_t kMaxNotesPage = 200;
        constexpr std::int64_t kNotesSinceDefaultPage = 50;
        constexpr std::int64_t kDefaultAttestationsPage = 10;
        constexpr std::int64_t kMaxAttestationsPage = 50;

        struct StreamQuery
        {
            std::int64_t limit = 1;
            std::optional<std::string> since;
        };

        struct RecordShape
        {
            StreamQuery notes;                                          // notes=N / notesSince=<ts>
            StreamQuery attestations{.limit = kDefaultAttestationsPage}; // fields=[attestations]: limit / since
            bool full_text = false;                                     // full=true: nothing clipped
            bool with_edit_history = false;                             // includeBodies / fields=[editHistory]
        };

        // YYYY-MM-DD, optionally [ T]HH:MM[:SS[.fff]] and Z / ±HH:MM — the
        // forms SQLite's datetime() (list_edit_history_field's `since`)
        // understands; anything else is refused rather than silently
        // matching nothing.
        [[nodiscard]] bool looks_like_timestamp(std::string_view text)
        {
            const auto digits = [&](std::size_t at, std::size_t count) {
                if (at + count > text.size())
                {
                    return false;
                }
                for (std::size_t i = at; i < at + count; ++i)
                {
                    if (text[i] < '0' || text[i] > '9')
                    {
                        return false;
                    }
                }
                return true;
            };
            if (!digits(0, 4) || text.size() < 10 || text[4] != '-' || !digits(5, 2) || text[7] != '-' || !digits(8, 2))
            {
                return false;
            }
            std::size_t at = 10;
            if (at < text.size() && (text[at] == 'T' || text[at] == ' '))
            {
                if (!digits(at + 1, 2) || at + 3 >= text.size() || text[at + 3] != ':' || !digits(at + 4, 2))
                {
                    return false;
                }
                at += 6;
                if (at < text.size() && text[at] == ':')
                {
                    if (!digits(at + 1, 2))
                    {
                        return false;
                    }
                    at += 3;
                    if (at < text.size() && text[at] == '.')
                    {
                        ++at;
                        const std::size_t first = at;
                        while (at < text.size() && text[at] >= '0' && text[at] <= '9')
                        {
                            ++at;
                        }
                        if (at == first)
                        {
                            return false;
                        }
                    }
                }
                if (at < text.size() && text[at] == 'Z')
                {
                    ++at;
                }
                else if (at < text.size() && (text[at] == '+' || text[at] == '-'))
                {
                    if (!digits(at + 1, 2) || at + 3 >= text.size() || text[at + 3] != ':' || !digits(at + 4, 2))
                    {
                        return false;
                    }
                    at += 6;
                }
            }
            return at == text.size();
        }

        // The board `since` filter on work(action="list"). Unlike
        // the attestation/notesSince timestamps above, this is a calendar
        // window, so it is parsed strictly and refused unless it names a real
        // UTC instant. Accepted, all UTC: YYYY-MM-DD (strictly after 00:00:00 of that day,
        // so since=2026-10-19 covers 10-19 after midnight and later); YYYY-MM-DD HH:MM:SS;
        // YYYY-MM-DD[T ]HH:MM[:SS][.fff] with an optional Z or +00:00/-00:00.
        // Any other offset is refused rather than converted. Returns the
        // normalised "YYYY-MM-DD HH:MM:SS" form that updated_at is stored in.
        [[nodiscard]] std::expected<std::string, Error> parse_board_since(const nlohmann::json& value)
        {
            const auto refuse = [&](const std::string& got) {
                return std::unexpected(make_invalid_params(
                    "work(action=\"list\"): `since` must be a UTC date or instant: YYYY-MM-DD (changes after 00:00:00 UTC that day), "
                    "YYYY-MM-DD HH:MM:SS, or ISO YYYY-MM-DDTHH:MM:SSZ (fractional seconds and +00:00 accepted; any other "
                    "offset is refused) -- got " + got));
            };
            if (!value.is_string())
            {
                return refuse(value.dump());
            }
            const std::string text = value.get<std::string>();
            std::size_t at = 0;
            const auto digits = [&](std::size_t count) -> std::optional<int> {
                if (at + count > text.size())
                {
                    return std::nullopt;
                }
                int out = 0;
                for (std::size_t i = 0; i < count; ++i)
                {
                    const char c = text[at + i];
                    if (c < '0' || c > '9')
                    {
                        return std::nullopt;
                    }
                    out = out * 10 + (c - '0');
                }
                at += count;
                return out;
            };
            const auto accept = [&](char c) {
                if (at < text.size() && text[at] == c)
                {
                    ++at;
                    return true;
                }
                return false;
            };
            const auto year = digits(4);
            if (!year || !accept('-'))
            {
                return refuse("`" + text + "`");
            }
            const auto month = digits(2);
            if (!month || !accept('-'))
            {
                return refuse("`" + text + "`");
            }
            const auto day = digits(2);
            if (!day)
            {
                return refuse("`" + text + "`");
            }
            int hour = 0;
            int minute = 0;
            int second = 0;
            if (at < text.size())
            {
                if (!accept('T') && !accept(' '))
                {
                    return refuse("`" + text + "`");
                }
                const auto h = digits(2);
                if (!h || !accept(':'))
                {
                    return refuse("`" + text + "`");
                }
                hour = *h;
                const auto m = digits(2);
                if (!m)
                {
                    return refuse("`" + text + "`");
                }
                minute = *m;
                if (accept(':'))
                {
                    const auto s = digits(2);
                    if (!s)
                    {
                        return refuse("`" + text + "`");
                    }
                    second = *s;
                }
                if (accept('.'))
                {
                    const std::size_t start = at;
                    while (at < text.size() && text[at] >= '0' && text[at] <= '9')
                    {
                        ++at;
                    }
                    if (at == start)
                    {
                        return refuse("`" + text + "`");
                    }
                }
                if (!accept('Z') && at < text.size())
                {
                    if (text.compare(at, std::string::npos, "+00:00") == 0 || text.compare(at, std::string::npos, "-00:00") == 0)
                    {
                        at = text.size();
                    }
                    else
                    {
                        return refuse("`" + text + "` (offset not UTC)");
                    }
                }
            }
            if (at != text.size())
            {
                return refuse("`" + text + "`");
            }
            const bool leap = (*year % 4 == 0 && *year % 100 != 0) || *year % 400 == 0;
            const int days_in_month[] = {31, leap ? 29 : 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
            if (*month < 1 || *month > 12 || *day < 1 || *day > days_in_month[*month - 1] || hour > 23 || minute > 59 ||
                second > 59)
            {
                return refuse("`" + text + "` (not a real calendar date or time)");
            }
            const auto pad2 = [](int v) { return std::string(v < 10 ? "0" : "") + std::to_string(v); };
            return text.substr(0, 4) + "-" + pad2(*month) + "-" + pad2(*day) + " " + pad2(hour) + ":" + pad2(minute) + ":" +
                pad2(second);
        }

        // keeps only rows changed STRICTLY AFTER `since`
        // (already normalised by parse_board_since), the same boundary
        // notesSince uses: a row stamped exactly at the instant is not in the
        // window. updated_at is whole-second, and parse_board_since floors any
        // fraction, so this is exact at second granularity. A row with no
        // updated_at recorded cannot show it changed, so it is dropped.
        template <typename Row>
        void keep_updated_since(std::vector<Row>& rows, const std::optional<std::string>& since)
        {
            if (!since)
            {
                return;
            }
            std::erase_if(rows, [&](const Row& row) { return row.updated_at.empty() || row.updated_at <= *since; });
        }

        // `notes`/`notesSince`/`full`/`since`/`limit` — shared by work get and
        // work list plan= (and the board rows). `limit`/`since` only page the
        // attestation stream (fields=["attestations"]); on a board `limit` is
        // still the board cap, clamped here harmlessly.
        [[nodiscard]] std::expected<RecordShape, Error> parse_record_shape(const nlohmann::json& arguments, std::string_view action)
        {
            RecordShape shape;
            const std::string where = "work(action=\"" + std::string(action) + "\")";
            if (arguments.contains("full"))
            {
                if (!arguments.at("full").is_boolean())
                {
                    return std::unexpected(make_invalid_params(where + ": `full` must be a boolean"));
                }
                shape.full_text = arguments.at("full").get<bool>();
            }
            const bool has_notes = arguments.contains("notes");
            if (has_notes)
            {
                const auto& notes = arguments.at("notes");
                if (!notes.is_number_integer() || notes.get<std::int64_t>() < 0 || notes.get<std::int64_t>() > kMaxNotesPage)
                {
                    return std::unexpected(make_invalid_params(
                        where + ": `notes` must be an integer 0.." + std::to_string(kMaxNotesPage) +
                        " (how many of the newest notes to return; 0 = none, counts.notes still says how many exist)"));
                }
                shape.notes.limit = notes.get<std::int64_t>();
            }
            const auto parse_since = [&](std::string_view name) -> std::expected<std::optional<std::string>, Error> {
                if (!arguments.contains(std::string(name)))
                {
                    return std::optional<std::string>{};
                }
                const auto& value = arguments.at(std::string(name));
                if (!value.is_string() || !looks_like_timestamp(value.get<std::string>()))
                {
                    return std::unexpected(make_invalid_params(
                        where + ": `" + std::string(name) +
                        "` must be a timestamp like \"2026-09-30 12:00:00\" or \"2026-09-30T12:00:00Z\" (only entries strictly after it)"));
                }
                return std::optional<std::string>{value.get<std::string>()};
            };
            auto notes_since = parse_since("notesSince");
            if (!notes_since)
            {
                return std::unexpected(std::move(notes_since).error());
            }
            shape.notes.since = std::move(*notes_since);
            if (shape.notes.since && !has_notes)
            {
                shape.notes.limit = kNotesSinceDefaultPage;
            }
            auto since = parse_since("since");
            if (!since)
            {
                return std::unexpected(std::move(since).error());
            }
            shape.attestations.since = std::move(*since);
            if (arguments.contains("limit") && arguments.at("limit").is_number_integer())
            {
                shape.attestations.limit =
                    std::clamp<std::int64_t>(arguments.at("limit").get<std::int64_t>(), 1, kMaxAttestationsPage);
            }
            return shape;
        }

        // Clipped to `cap` bytes (UTF-8-safe, "…" appended) unless `full`;
        // the second member is the original byte size when clipped.
        [[nodiscard]] std::pair<std::string, std::optional<std::size_t>> clip_note_text(const std::string& text, std::size_t cap, bool full)
        {
            if (full || text.size() <= cap)
            {
                return {text, std::nullopt};
            }
            return {kaarne::truncate_utf8_safe(text, cap) + "\xE2\x80\xA6", text.size()};
        }

        // One notes-log entry: {note, editedAt, editedBy?, truncated?, noteBytes?}
        // — the plan `notes[]` shape, now shared by tasks.
        [[nodiscard]] nlohmann::json note_entry_json(const Storage::EditHistoryEntry& entry, bool full_text)
        {
            auto [text, clipped_from] = clip_note_text(entry.reason.value_or(std::string{}), kNoteListingClipBytes, full_text);
            nlohmann::json item{{"note", std::move(text)}, {"editedAt", entry.edited_at}};
            if (entry.edited_by)
            {
                item["editedBy"] = *entry.edited_by;
            }
            append_note_type(item, entry);
            if (clipped_from)
            {
                item["truncated"] = true;
                item["noteBytes"] = *clipped_from;
            }
            return item;
        }

        [[nodiscard]] nlohmann::json notes_json(const Storage::EditHistoryFieldPage& page, bool full_text)
        {
            nlohmann::json out = nlohmann::json::array();
            for (const auto& entry : page.entries)
            {
                out.push_back(note_entry_json(entry, full_text));
            }
            return out;
        }

        [[nodiscard]] std::expected<Storage::EditHistoryFieldPage, Error> load_stream(
            Storage::Database& db, std::string_view kind, std::string_view id, std::string_view field, const StreamQuery& query)
        {
            auto page = Storage::list_edit_history_field(
                db, kind, id, field, query.limit,
                query.since ? std::optional<std::string_view>(*query.since) : std::optional<std::string_view>{});
            if (!page)
            {
                return std::unexpected(make_internal_error(page.error().message));
            }
            return std::move(*page);
        }

        [[nodiscard]] std::expected<Storage::EditHistoryFieldPage, Error> load_notes(
            Storage::Database& db, std::string_view kind, std::string_view id, const StreamQuery& query)
        {
            return load_stream(db, kind, id, Storage::kNoteField, query);
        }

        // "verdict=<word>" out of a build attestation line, or "".
        [[nodiscard]] std::string attestation_verdict(std::string_view line)
        {
            constexpr std::string_view key = "verdict=";
            const auto at = line.find(key);
            if (at == std::string_view::npos)
            {
                return {};
            }
            const auto rest = line.substr(at + key.size());
            return std::string(rest.substr(0, rest.find_first_of(" \t\r\n")));
        }

        // The build tool's attestation line as ONE line of at most
        // kAttestationSummaryBytes: its trailing " · <log path>" segment is
        // dropped (the stream keeps it: fields=["attestations"]), newlines
        // flattened, the rest clipped.
        [[nodiscard]] std::string attestation_summary(std::string_view line)
        {
            std::string text(line);
            constexpr std::string_view separator = " \xC2\xB7 ";
            if (const auto last = text.rfind(separator); last != std::string::npos)
            {
                const std::string_view tail = std::string_view(text).substr(last + separator.size());
                if (tail.find('\\') != std::string_view::npos || tail.find('/') != std::string_view::npos)
                {
                    text.resize(last);
                }
            }
            std::replace(text.begin(), text.end(), '\n', ' ');
            std::replace(text.begin(), text.end(), '\r', ' ');
            if (text.size() > kAttestationSummaryBytes)
            {
                text = kaarne::truncate_utf8_safe(text, kAttestationSummaryBytes - 3) + "\xE2\x80\xA6";
            }
            return text;
        }

        // A task's edit trail: the
        // field edits AND its note rows (kind "note", `reason` = the ~80
        // character preview list_tasks put there), minus the attestation
        // stream. Oldest first.
        [[nodiscard]] std::vector<Storage::EditHistoryEntry> task_edit_trail(const std::vector<Storage::EditHistoryEntry>& history)
        {
            std::vector<Storage::EditHistoryEntry> out;
            for (const auto& entry : history)
            {
                if (entry.field_name != Storage::kAttestationField)
                {
                    out.push_back(entry);
                }
            }
            return out;
        }

        // A record's own field-edit trail: every work_edit_history row that
        // is neither a note (the notes log) nor an attestation (the stream).
        [[nodiscard]] std::vector<Storage::EditHistoryEntry> field_edits_only(const std::vector<Storage::EditHistoryEntry>& history)
        {
            std::vector<Storage::EditHistoryEntry> out;
            for (const auto& entry : history)
            {
                if (entry.field_name != Storage::kNoteField && entry.field_name != Storage::kAttestationField)
                {
                    out.push_back(entry);
                }
            }
            return out;
        }

        // One task, partitioned: the record + `notes` (the
        // page the caller loaded, newest first, clipped unless full_text) +
        // `lastAttestation` (one-line summary) / `lastVerdict` + `counts`;
        // `editHistory` (field edits only) when shape.with_edit_history. No
        // closeNote/lastNote duplicate, no attestation rows inlined.
        [[nodiscard]] nlohmann::json task_json(
            const Storage::TaskOverview& task, const Storage::EditHistoryFieldPage& notes, const RecordShape& shape)
        {
            nlohmann::json out{
                {"taskId", task.task_id},
                {"title", task.title},
                {"status", task.status},
                {"priority", priority_word(task.priority)},
                {"links", links_json(task.links)},
                {"updatedAt", task.updated_at},
            };
            if (auto closed_by = closed_by_session_id(task.links))
            {
                out["closedBySessionId"] = *closed_by;
                out["selfClosed"] = is_self_closed(task.links, *closed_by);
            }
            if (!task.plan_id.empty())
            {
                out["planId"] = task.plan_id;
            }
            if (task.ordinal)
            {
                out["ordinal"] = *task.ordinal;
            }
            if (!task.body.empty())
            {
                out["body"] = task.body;
            }
            if (!task.closed_at.empty())
            {
                out["closedAt"] = task.closed_at;
            }
            if (!notes.entries.empty())
            {
                out["notes"] = notes_json(notes, shape.full_text);
            }
            std::size_t attestation_count = 0;
            for (const auto& entry : task.edit_history)
            {
                attestation_count += entry.field_name == Storage::kAttestationField ? 1 : 0;
            }
            if (const auto* attestation = Storage::last_attestation(task.edit_history))
            {
                out["lastAttestation"] = attestation_summary(*attestation->reason);
                if (auto verdict = attestation_verdict(*attestation->reason); !verdict.empty())
                {
                    out["lastVerdict"] = std::move(verdict);
                }
            }
            if (!task.goal_id.empty())
            {
                out["goalId"] = task.goal_id;
            }
            if (!task.stage_id.empty())
            {
                out["stageId"] = task.stage_id;
            }
            // The role-variant preference, always
            // present ("" = unset) like the HTTP task rows; set it with
            // work(action="update", preferredVariant=...).
            out["preferredVariant"] = task.preferred_variant;
            // The org chart this task names (absent = inherits
            // its plan's, then the workspace default).
            if (!task.organisation.empty())
            {
                out["organisation"] = task.organisation;
            }
            const auto trail = task_edit_trail(task.edit_history);
            if (shape.with_edit_history && !trail.empty())
            {
                out["editHistory"] = edit_history_json(trail);
            }
            out["counts"] = nlohmann::json{
                {"links", task.links.size()},
                {"notes", notes.total},
                {"attestations", attestation_count},
                {"editHistory", trail.size()},
            };
            return out;
        }

        // One plan, partitioned the same way: record + `notes` (the loaded
        // page) + `editHistory` (field edits only, no note rows) when
        // shape.with_edit_history. Counts are the caller's (plan get adds
        // tasks/questions/links).
        [[nodiscard]] nlohmann::json plan_json(
            const Storage::PlanOverview& plan, const Storage::EditHistoryFieldPage& notes, const RecordShape& shape)
        {
            nlohmann::json out{
                {"planId", plan.plan_id},
                {"title", plan.title},
                {"status", plan.status},
                {"taskTotal", plan.task_total},
                {"taskDone", plan.task_done},
                {"taskCancelled", plan.task_cancelled},
                {"taskDeferred", plan.task_deferred},
                {"updatedAt", plan.updated_at},
            };
            if (!plan.summary.empty())
            {
                out["summary"] = plan.summary;
            }
            if (!plan.doc_path.empty())
            {
                out["docPath"] = plan.doc_path;
            }
            if (!plan.superseded_by.empty())
            {
                out["supersededBy"] = plan.superseded_by;
            }
            if (!plan.goal_id.empty())
            {
                out["goalId"] = plan.goal_id;
            }
            if (!plan.stage_id.empty())
            {
                out["stageId"] = plan.stage_id;
            }
            out["importance"] = priority_word(plan.importance);
            // The org chart this plan names (absent = the workspace default).
            if (!plan.organisation.empty())
            {
                out["organisation"] = plan.organisation;
            }
            if (!notes.entries.empty())
            {
                out["notes"] = notes_json(notes, shape.full_text);
            }
            if (shape.with_edit_history)
            {
                const auto field_edits = field_edits_only(plan.edit_history);
                if (!field_edits.empty())
                {
                    out["editHistory"] = edit_history_json(field_edits);
                }
            }
            return out;
        }

        // ------------------------------------------------------------------
        // release / stage read shapes.
        // ------------------------------------------------------------------

        // The label beside the stored status: the stored words are planned |
        // current | frozen | reached | dropped; the release page
        // speaks planned | open | frozen | released.
        [[nodiscard]] std::string lifecycle_label(std::string_view status)
        {
            if (status == "current")
            {
                return "open";
            }
            if (status == "reached")
            {
                return "released";
            }
            return std::string(status);
        }

        [[nodiscard]] std::string principal_label(Storage::Database& db, std::int64_t principal_id)
        {
            // The read lives in PrincipalStore.
            if (auto slug = Storage::find_principal_slug(db, principal_id))
            {
                return std::move(*slug);
            }
            return std::to_string(principal_id);
        }

        [[nodiscard]] nlohmann::json gate_state_json(const Storage::GoalGateState& gate)
        {
            nlohmann::json out{{"gateId", gate.gate_id}, {"kind", gate.kind}, {"title", gate.title}, {"state", gate.state}};
            if (!gate.detail.empty())
            {
                out["detail"] = gate.detail;
            }
            return out;
        }

        // {green, total[, rows]} — "green" counts every gate that PASSES
        // (green or ticked). `extra_*` folds in the synthesized stage-passed
        // roll-up rows of a release.
        [[nodiscard]] nlohmann::json gate_summary_json(
            const std::vector<Storage::GoalGateState>& gates, bool with_rows, std::int64_t extra_green = 0, std::int64_t extra_total = 0)
        {
            std::int64_t green = extra_green;
            nlohmann::json rows = nlohmann::json::array();
            for (const auto& gate : gates)
            {
                if (Storage::gate_state_passes(gate.state))
                {
                    ++green;
                }
                if (with_rows)
                {
                    rows.push_back(gate_state_json(gate));
                }
            }
            nlohmann::json out{{"green", green}, {"total", static_cast<std::int64_t>(gates.size()) + extra_total}};
            if (with_rows)
            {
                out["rows"] = std::move(rows);
            }
            return out;
        }

        [[nodiscard]] nlohmann::json review_json(Storage::Database& db, const Storage::ReviewRow& review)
        {
            nlohmann::json out{
                {"reviewId", review.review_id},
                {"subjectKind", review.subject_kind},
                {"subjectId", review.subject_id},
                {"verdict", review.verdict},
                {"by", principal_label(db, review.reviewer_id)},
                {"at", review.created_at},
            };
            if (!review.note.empty())
            {
                out["note"] = review.note;
            }
            if (!review.session_id.empty())
            {
                out["sessionId"] = review.session_id;
            }
            if (!review.attestation_id.empty())
            {
                out["attestationId"] = review.attestation_id;
            }
            return out;
        }

        // One stage's wire shape, embedded on its goal.
        // status is planned|open|passed, plus the derived reads —
        // gate summary, the Maintainer approval, plan counts, landed count.
        // `detail` (get on a stage / on its goal) adds the gate rows and the
        // open plan titles.
        [[nodiscard]] nlohmann::json stage_json(Storage::Database& db, const Storage::GoalStageRow& stage, bool detail = false)
        {
            nlohmann::json out{
                {"stageId", stage.stage_id},
                {"goalId", stage.goal_id},
                {"title", stage.title},
                {"status", stage.status},
            };
            if (stage.ordinal)
            {
                out["ordinal"] = *stage.ordinal;
            }
            if (!stage.close_note.empty())
            {
                out["closeNote"] = stage.close_note;
            }
            if (!stage.opened_at.empty())
            {
                out["openedAt"] = stage.opened_at;
            }
            if (!stage.passed_at.empty())
            {
                out["passedAt"] = stage.passed_at;
            }
            // The stage's scope text, on a detail read
            // only (a goal's stage list stays one line per stage).
            if (detail && !stage.body.empty())
            {
                out["body"] = stage.body;
            }
            out["gates"] = gate_summary_json(stage.gates, detail);
            nlohmann::json review{{"approved", stage.review.approved}};
            if (stage.review.approved)
            {
                if (stage.review.by)
                {
                    review["by"] = principal_label(db, *stage.review.by);
                }
                review["at"] = stage.review.at;
            }
            out["review"] = std::move(review);
            nlohmann::json plans{{"done", stage.plans.done}, {"total", stage.plans.total}};
            if (detail && !stage.plans.open_titles.empty())
            {
                plans["openTitles"] = stage.plans.open_titles;
            }
            out["plans"] = std::move(plans);
            out["landed"] = static_cast<std::int64_t>(stage.landed.size());
            if (stage.red_after_pass)
            {
                out["redAfterPass"] = true;
            }
            return out;
        }

        // `detail` (get on a goal): the release note, the release gate rows,
        // the synthesized stage-passed roll-up, every reviewer's newest
        // verdict, the change counts, and full stage objects. The list shape
        // keeps the one-line gate summary (release rows + the stage-passed
        // roll-ups) and the open stage.
        [[nodiscard]] nlohmann::json goal_json(Storage::Database& db, const Storage::GoalOverview& goal, bool detail = false)
        {
            nlohmann::json out{
                {"goalId", goal.goal_id},
                {"title", goal.title},
                {"status", goal.status},
                {"lifecycle", lifecycle_label(goal.status)},
                {"planTotal", goal.plan_total},
                {"planDone", goal.plan_done},
                {"updatedAt", goal.updated_at},
            };
            // parentless todos bound directly to this goal — never
            // folded into planTotal/planDone, a separate line.
            if (goal.loose_task_total > 0)
            {
                out["looseTaskTotal"] = goal.loose_task_total;
                out["looseTaskDone"] = goal.loose_task_done;
            }
            if (!goal.summary.empty())
            {
                out["summary"] = goal.summary;
            }
            if (goal.ordinal)
            {
                out["ordinal"] = *goal.ordinal;
            }
            if (!goal.close_note.empty())
            {
                out["closeNote"] = goal.close_note;
            }
            if (!goal.tag.empty())
            {
                out["tag"] = goal.tag;
            }
            if (!goal.frozen_at.empty())
            {
                out["frozenAt"] = goal.frozen_at;
            }
            if (!goal.released_sha.empty())
            {
                out["releasedSha"] = goal.released_sha;
            }
            std::int64_t stage_green = 0;
            for (const auto& passed : goal.stage_passed)
            {
                if (passed.state == "green")
                {
                    ++stage_green;
                }
            }
            out["gate"] = gate_summary_json(goal.gates, false, stage_green, static_cast<std::int64_t>(goal.stage_passed.size()));
            for (const auto& stage : goal.stages)
            {
                if (stage.status == "open")
                {
                    out["openStage"] = nlohmann::json{{"stageId", stage.stage_id}, {"title", stage.title}};
                    break;
                }
            }
            // This goal's own stages, ordinal-ordered
            // (nulls-last read as a trailing lane group). Always present,
            // even empty — "this goal has no stages yet" is a true,
            // renderable state, not an absent key the UI has to guess at.
            nlohmann::json stages = nlohmann::json::array();
            for (const auto& stage : goal.stages)
            {
                stages.push_back(stage_json(db, stage, detail));
            }
            out["stages"] = std::move(stages);
            if (detail)
            {
                if (!goal.release_note.empty())
                {
                    out["releaseNote"] = goal.release_note;
                }
                out["gates"] = gate_summary_json(goal.gates, true).at("rows");
                nlohmann::json stage_passed = nlohmann::json::array();
                for (const auto& passed : goal.stage_passed)
                {
                    stage_passed.push_back(nlohmann::json{
                        {"stageId", passed.stage_id}, {"title", passed.title}, {"state", passed.state}, {"detail", passed.detail}});
                }
                out["stagePassed"] = std::move(stage_passed);
                nlohmann::json reviews = nlohmann::json::array();
                for (const auto& review : goal.reviews.newest_per_reviewer)
                {
                    reviews.push_back(review_json(db, review));
                }
                out["reviews"] = std::move(reviews);
                out["reviewSummary"] = nlohmann::json{{"approvals", goal.reviews.approvals}, {"requests", goal.reviews.requests}};
                out["changeCounts"] = nlohmann::json{{"gated", goal.change_counts.gated}, {"landed", goal.change_counts.landed}};
            }
            return out;
        }

        // ---- the tip a release's computed rows are evaluated against ----
        //
        // Storage stays git-free: the CALLER resolves the primary checkout's
        // HEAD (KAARNE_PROJECT_ROOT, else the workspace's first repo with a
        // local_root) and passes it in. Fail soft — an unresolvable tip is
        // an empty sha plus the reason, so the tip gates read 'unknown' and
        // a reached attempt is refused with a pointer at why, never a tool
        // error. A candidate without a `.git` entry is skipped without
        // spawning git.
        //
        // This runs on every goal get, every goals list and
        // every reach attempt, so the git spawn is BOUNDED and runs
        // OUTSIDE dispatch_mutex_. The DB part (the candidate roots) is
        // read under the lock, the bounded `git rev-parse HEAD` runs inside
        // UnlockForSlowIo, and the result is only a sha/note. Nothing read
        // from the DB before the unlock is used after the relock. A hung or
        // slow git costs at most kReleaseTipGitTimeoutMs per root, and the
        // tip then reads 'unknown' with the timeout as the reason.
        struct ReleaseTip
        {
            std::string sha;  // 40-hex lowercase, "" = unresolved
            std::string note; // why it is unresolved ("" when sha is set)
        };

        constexpr int kReleaseTipGitTimeoutMs = 3000;

        std::mutex g_release_tip_hooks_mutex;                    // NOLINT(cppcoreguidelines-avoid-non-const-global-variables)
        std::optional<ReleaseTipTestHooks> g_release_tip_hooks; // NOLINT(cppcoreguidelines-avoid-non-const-global-variables)

        [[nodiscard]] std::optional<ReleaseTipTestHooks> release_tip_hooks()
        {
            std::lock_guard lock(g_release_tip_hooks_mutex);
            return g_release_tip_hooks;
        }

        // Under dispatch_mutex_: the env root and the workspace's first
        // repo local_root, deduplicated, in that order.
        [[nodiscard]] std::vector<std::string> release_tip_roots(Storage::Database& db, std::int64_t workspace_id)
        {
            std::vector<std::string> roots;
            if (auto env_root = kaarne::brand_env("PROJECT_ROOT"); env_root && !env_root->empty())
            {
                roots.push_back(*env_root);
            }
            if (auto repo = Storage::first_repo_with_local_root(db, workspace_id); repo && *repo && !(*repo)->local_root.empty())
            {
                if (std::find(roots.begin(), roots.end(), (*repo)->local_root) == roots.end())
                {
                    roots.push_back((*repo)->local_root);
                }
            }
            return roots;
        }

        // No DB access: filesystem + one bounded git per candidate root.
        [[nodiscard]] ReleaseTip resolve_tip_in_roots(const std::vector<std::string>& roots, int timeout_ms, const std::function<void()>& before_git)
        {
            std::string last_note;
            for (const auto& root : roots)
            {
                std::error_code ec;
                if (!std::filesystem::exists(std::filesystem::path(root) / ".git", ec))
                {
                    last_note = "no git checkout at `" + root + "`";
                    continue;
                }
                if (before_git)
                {
                    before_git();
                }
                Orchestrator::ScopedGitLogLabel label("work-release-tip");
                auto result = Orchestrator::run_git_bounded(root, {"rev-parse", "HEAD"}, timeout_ms);
                if (!result)
                {
                    // A spawn failure or the bounded wait expiring (the
                    // child is killed by its own handle in run_git).
                    last_note = "`git rev-parse HEAD` failed in `" + root + "`: " + result.error().message;
                    continue;
                }
                const auto& [exit_code, output] = *result;
                if (exit_code != 0)
                {
                    last_note = "`git rev-parse HEAD` failed in `" + root + "`: exit " + std::to_string(exit_code) + ": " + output;
                    while (!last_note.empty() && (last_note.back() == '\n' || last_note.back() == '\r'))
                    {
                        last_note.pop_back();
                    }
                    continue;
                }
                std::string sha = output;
                while (!sha.empty() && (sha.back() == '\n' || sha.back() == '\r'))
                {
                    sha.pop_back();
                }
                std::transform(sha.begin(), sha.end(), sha.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                if (!Storage::is_full_commit_sha(sha))
                {
                    last_note = "HEAD of `" + root + "` did not resolve to a full sha";
                    continue;
                }
                return {std::move(sha), ""};
            }
            return {"", last_note};
        }

        [[nodiscard]] ReleaseTip resolve_release_tip(ToolDeps& deps, std::int64_t workspace_id)
        {
            const std::vector<std::string> roots = release_tip_roots(deps.db, workspace_id);
            if (roots.empty())
            {
                return {"", "no primary checkout known (KAARNE_PROJECT_ROOT unset, no repo local_root in the workspace)"};
            }
            const auto hooks = release_tip_hooks();
            const int timeout_ms = hooks && hooks->timeout_ms ? *hooks->timeout_ms : kReleaseTipGitTimeoutMs;
            UnlockForSlowIo unlocked(deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms);
            // Each root: the bounded wait plus run_git's own 5 s reap wait after a kill.
            unlocked.expect_up_to(std::chrono::milliseconds(static_cast<std::int64_t>(roots.size()) * (timeout_ms + 5000)));
            return resolve_tip_in_roots(roots, timeout_ms, hooks ? hooks->before_git : std::function<void()>{});
        }

        // list_goals with the release tip resolved once for the workspace.
        // `tip_note` is non-empty only when the tip could not be resolved.
        struct GoalsRead
        {
            std::vector<Storage::GoalOverview> goals;
            std::string tip_note;
        };

        // The tip is resolved first (git unlocked), then the goals are read
        // fresh under the re-taken lock.
        [[nodiscard]] std::expected<GoalsRead, Error> read_goals(ToolDeps& deps, std::int64_t workspace_id)
        {
            const ReleaseTip tip = resolve_release_tip(deps, workspace_id);
            auto goals = Storage::list_goals(deps.db, workspace_id, tip.sha);
            if (!goals)
            {
                return std::unexpected(goals.error());
            }
            return GoalsRead{.goals = std::move(*goals), .tip_note = tip.note};
        }

        // ---- changes joined for reading (list target="changes", get ch_) ----
        //
        // The joined read (the
        // goal/stage resolution, the filter WHERE, the COUNT and the row
        // SELECT) moved unchanged into Storage::read_tool_change_rows
        // (ChangeStore.cpp); this builds the same agent-shaped JSON from it.
        using ChangeFilter = Storage::ChangeReadFilter;

        [[nodiscard]] std::expected<std::vector<nlohmann::json>, Error> read_changes(
            Storage::Database& db, const ChangeFilter& filter, std::int64_t limit, std::int64_t offset, std::int64_t* total = nullptr)
        {
            auto rows = Storage::read_tool_change_rows(db, filter, limit, offset, total);
            if (!rows)
            {
                return std::unexpected(rows.error());
            }
            std::vector<nlohmann::json> out;
            for (const auto& row : *rows)
            {
                nlohmann::json change{
                    {"changeId", row.change_id},
                    {"status", row.status},
                    {"headSha", row.head_sha},
                    {"sessionId", row.session_id},
                    {"createdAt", row.created_at},
                };
                const auto put = [&](const char* key, std::string value) {
                    if (!value.empty())
                    {
                        change[key] = std::move(value);
                    }
                };
                put("branch", row.branch);
                put("baseSha", row.base_sha);
                put("mergedTip", row.merged_tip);
                put("landedAt", row.landed_at);
                if (const std::string task_id = row.task_id; !task_id.empty())
                {
                    change["task"] = nlohmann::json{{"taskId", task_id}, {"title", row.task_title}};
                }
                if (const std::string plan_id = row.plan_id; !plan_id.empty())
                {
                    change["plan"] = nlohmann::json{{"planId", plan_id}, {"title", row.plan_title}};
                }
                if (const std::string goal_id = row.goal_id; !goal_id.empty())
                {
                    change["goal"] = nlohmann::json{{"goalId", goal_id}, {"title", row.goal_title}};
                }
                if (const std::string stage_id = row.stage_id; !stage_id.empty())
                {
                    change["stage"] = nlohmann::json{{"stageId", stage_id}, {"title", row.stage_title}};
                }
                if (const std::string attestation_id = row.attestation_id; !attestation_id.empty())
                {
                    change["attestationId"] = attestation_id;
                    const std::string scope = row.attestation_scope;
                    const auto cases = row.attestation_cases_total;
                    change["attestation"] = (scope.empty() ? std::string("attestation") : scope + " suite green") +
                        (cases >= 0 ? ", " + std::to_string(cases) + " case(s)" : std::string()) +
                        (row.attestation_created_at.empty() ? std::string() : " @ " + row.attestation_created_at);
                    put("buildJobId", row.build_job_id);
                }
                out.push_back(std::move(change));
            }
            return out;
        }

        // How many landed changes a goal / stage read inlines (fields=
        // ["changes"] returns every one).
        constexpr std::int64_t kLandedChangesInline = 5;

        // The compact projection a goal row gets by default (agent callers):
        // identity, the lifecycle label, the tag, the gate summary and the
        // open stage ride along with the plan counts.
        const std::initializer_list<std::string> kGoalCompactFields = {
            "goalId", "title", "status", "lifecycle", "tag", "planTotal", "planDone", "gate", "openStage", "updatedAt"};

        // One text line per goal: status, title, short id, plan progress, the
        // tag, the gate summary and the open stage when there is one.
        [[nodiscard]] std::string goal_line(const Storage::GoalOverview& goal, const nlohmann::json& row)
        {
            std::string line = "goal [" + goal.status + "] " + goal.title + " (" + goal.goal_id.substr(0, 8) + "…) — " +
                std::to_string(goal.plan_done) + "/" + std::to_string(goal.plan_total) + " plan(s) done";
            if (!goal.tag.empty())
            {
                line += ", tag " + goal.tag;
            }
            if (row.contains("gate"))
            {
                line += ", gates " + std::to_string(row.at("gate").at("green").get<std::int64_t>()) + "/" +
                    std::to_string(row.at("gate").at("total").get<std::int64_t>());
            }
            if (row.contains("openStage"))
            {
                line += ", open stage “" + row.at("openStage").at("title").get<std::string>() + "”";
            }
            return line + "\n";
        }

        [[nodiscard]] std::string plan_line(const Storage::PlanOverview& plan)
        {
            std::string line = "[" + plan.status + "] " + plan.title + " (" + plan.plan_id.substr(0, 8) + "…)";
            if (plan.task_total > 0)
            {
                line += " — " + std::to_string(plan.task_done) + "/" + std::to_string(plan.task_total) + " done";
                if (plan.task_deferred > 0)
                {
                    line += " (" + std::to_string(plan.task_deferred) + " deferred)";
                }
            }
            else
            {
                // The anti-0/0 rule in text: no progress theater over an
                // empty denominator.
                line += " — not decomposed";
            }
            if (!plan.superseded_by.empty())
            {
                line += " → superseded by " + plan.superseded_by.substr(0, 8) + "…";
            }
            return line + "\n";
        }

        // `clip_note`: get/list text lines carry the newest
        // note clipped to the listing cap like the structured `notes`; the
        // ledger markdown (a generated document, not a poll response) keeps
        // it whole.
        [[nodiscard]] std::string task_line(const Storage::TaskOverview& task, bool clip_note = false)
        {
            std::string line = "[" + task.status + "] " + task.title + " (" + task.task_id.substr(0, 8) + "…, " +
                priority_word(task.priority) + ")";
            for (const auto& link : task.links)
            {
                if (link.relation == "blocks")
                {
                    line += " — blocks " + link.target_id.substr(0, 8) + "…";
                }
            }
            if (!task.close_note.empty())
            {
                line += " — " + clip_note_text(task.close_note, kNoteListingClipBytes, !clip_note).first;
            }
            return line + "\n";
        }

        // Best-effort, after the write is durable — remember's own "don't
        // fail the write over an embedding hiccup" rule (embedding owner_kind
        // covers plan/task). A pending-scan with no
        // owner_id: one create can produce a plan AND its whole task
        // batch, and "everything not yet embedded" is exactly that set.
        void embed_new_work(ToolDeps& deps)
        {
            if (deps.provider == nullptr)
            {
                return;
            }
            if (auto embedded =
                    Storage::embed_work(deps.db, *deps.provider, "code", 32, std::nullopt, deps.pool, /*high_priority=*/true, &deps.write_queue);
                !embedded)
            {
                std::cerr << "Kaarne: embedding work items failed (" << embedded.error().message
                           << "); they are stored but not embedded" << std::endl;
            }
        }

        // "Who or what agent posted that" — a work_link, not a
        // new column, matching the session—worked_in→task precedent
        // exactly. Only fires when the CALLER's own identity carries a
        // session (deps.own_agent_session_id — the nested-MCP
        // session-identity plumbing, set only for a session Kaarne itself
        // spawned via KAARNE_AGENT_SESSION_ID); a human/HTTP-authenticated
        // caller writes nothing, same "no forged attribution" discipline
        // author_id already follows. Best-effort — a link-write failure
        // never fails the question(s) already durably created, same
        // standing rule embed_new_work above follows for its own class of
        // side effect.
        void link_questions_raised_by(ToolDeps& deps, const std::vector<std::string>& question_ids)
        {
            if (!deps.own_agent_session_id)
            {
                return;
            }
            // NOT converted to post() despite the result only ever driving
            // a best-effort stderr log below — unlike persist_session_
            // output_chunk's own fire-and-forget shape (ToolsOrchestrator.
            // cpp), ordering here is NOT irrelevant: `deps.db` is the SAME
            // physical connection the write queue's writer thread commits
            // through (the read carve-out — Server::tool_deps()
            // binds both to write_queue().database()), so a caller reading
            // this link back via `deps.db` immediately after this tool
            // call returns (work_tool_test.cpp's own raised_by tests do
            // exactly this) would race a post()'d job that hasn't run yet.
            // Keeping this a real .get() wait, released around JUST the
            // wait, preserves the existing "durable by the time the call
            // returns" guarantee those tests already encode.
            for (const auto& question_id : question_ids)
            {
                // add_work_links
                // is an RW-hybrid — wrap the one call in a
                // single submit() job.
                std::expected<void, Error> linked;
                {
                    UnlockForSlowIo unlocked(deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms);
                    linked = deps.write_queue
                                 .submit(
                                     [&](Storage::Database& db) {
                                     // A question routed to the asker's lead to rule
                                     // (best-effort; the link result below is what the call reports).
                                     auto linked_result = Storage::add_work_links(
                                         db, "question", question_id,
                                         {Storage::WorkLink{
                                             .target_kind = "session", .target_id = *deps.own_agent_session_id, .relation = "raised_by"}});
                                     if (linked_result)
                                     {
                                         Storage::wake_lead(db, *deps.own_agent_session_id, "question", question_id,
                                             "question " + question_id + " asked by " + *deps.own_agent_session_id);
                                     }
                                     return linked_result;
                                 })
                                 .get();
                }
                if (!linked)
                {
                    std::cerr << "Kaarne: raised_by link write failed for question " << question_id << " (" << linked.error().message
                               << "); the question is posed either way" << std::endl;
                }
            }
        }

        // The `organisation` argument of plan/add/update: a chart NAME of
        // the workspace, "" clears. Setting one is a Maintainer act in that workspace (the chart decides who
        // may launch whom, so choosing it is a curator's call); the stdio operator is exempt like every gate
        // here. Returns the name, or nullopt when the argument is absent; refuses a name the workspace does not
        // hold BEFORE anything is written.
        [[nodiscard]] std::expected<void, Error> require_workspace_maintainer(
            ToolDeps& deps, std::int64_t workspace_id, const CallContext& context, std::string_view act);

        [[nodiscard]] std::expected<std::optional<std::string>, Error> parse_organisation_argument(
            ToolDeps& deps, const nlohmann::json& arguments, std::int64_t workspace_id, const CallContext& context)
        {
            if (!arguments.contains("organisation"))
            {
                return std::optional<std::string>{};
            }
            if (!arguments.at("organisation").is_string())
            {
                return std::unexpected(Error{.code = ErrorCode::InvalidParams,
                    .message = "work: `organisation` is an org chart name (a string); \"\" clears it"});
            }
            if (auto authorized = require_workspace_maintainer(deps, workspace_id, context, "setting an organisation"); !authorized)
            {
                return std::unexpected(std::move(authorized).error());
            }
            auto name = arguments.at("organisation").get<std::string>();
            if (auto checked = Storage::check_work_organisation(deps.db, workspace_id, name); !checked)
            {
                return std::unexpected(Error{.code = ErrorCode::InvalidParams, .message = "work: " + checked.error().message});
            }
            return std::optional<std::string>(std::move(name));
        }

        // ---- question tiers, ruling and routing --------

        // One link as a line of text for the daemon tier rule ("task <id> blocks").
        [[nodiscard]] std::vector<std::string> link_texts_for_tier_rule(const std::vector<Storage::WorkLink>& links)
        {
            std::vector<std::string> texts;
            texts.reserve(links.size());
            for (const auto& link : links)
            {
                texts.push_back(link.target_kind + " " + link.target_id + " " + link.relation);
            }
            return texts;
        }

        // The chart that governs a question, newest revision parsed: the question's
        // linked task, else its plan, else the workspace default (resolve_org_chart).
        // Nullopt = no chart governs it (or the stored bytes do not parse
        // here): every question goes to the user.
        [[nodiscard]] std::optional<Storage::LoadedOrgChart> governing_chart_for_question(
            ToolDeps& deps, std::int64_t workspace_id, std::string_view plan_id, const std::vector<Storage::WorkLink>& links)
        {
            std::string task_id;
            for (const auto& link : links)
            {
                if (link.target_kind == "task" && !link.target_id.empty())
                {
                    task_id = link.target_id;
                    break;
                }
            }
            auto resolved = Storage::resolve_org_chart(deps.db, workspace_id, task_id, plan_id);
            if (!resolved || !*resolved)
            {
                return std::nullopt;
            }
            auto loaded = Storage::load_newest_org_chart(deps.db, (*resolved)->chart.chart_id);
            if (!loaded || !*loaded)
            {
                return std::nullopt;
            }
            return std::move(**loaded);
        }

        [[nodiscard]] std::string ruled_by_text(std::string_view node)
        {
            return node.empty() ? std::string("user") : std::string(node);
        }

        // Where a new (or re-tiered) question goes: the ruling node's session, else the user.
        struct QuestionRoute
        {
            std::string question_id;
            std::int64_t workspace_id = 0;
            std::string title;
            int tier = 2;
            std::string tier_source = "asker";
            std::string reason;          // why the tier is what it is
            std::string node;            // "" = the user
            std::int64_t chart_id = 0;   // 0 = no chart governs: nothing is routed beyond today's path
            // The class's tell[] -- told, not asked to rule.
            std::vector<std::string> tell_nodes;
        };

        // Routing, after the question is durable and best-effort (a failure is logged,
        // the question stands): a node-ruled question becomes a `question` wake event for
        // that node's oldest live (running or sleeping) session, or a node-keyed one when
        // nobody holds the node. A question the USER rules writes nothing here
        // (a daemon thread per tier-3 question would bury the Chief
        // discussion): the open question row is the signal -- the Needs you feed, the Questions
        // page, and the `question` created event the event stream and the push relay already
        // carry (needs_you while open). The class's tell[] to the user is the same: no thread.
        // A tell[] to nodes is unchanged. No chart = today's path only.
        void route_questions(ToolDeps& deps, const std::vector<QuestionRoute>& routes)
        {
            for (const auto& route : routes)
            {
                if (route.chart_id == 0)
                {
                    continue;
                }
                UnlockForSlowIo unlocked(deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms);
                // `node`'s oldest live session is woken, or a node-keyed event waits for the next holder.
                const auto wake_node = [&](Storage::Database& db, const std::string& node, const std::string& what) -> std::expected<void, Error> {
                    auto live = Storage::list_live_org_node_sessions(db, route.chart_id, node);
                    const bool held = live && !live->empty();
                    Storage::WakeTarget target = held ? Storage::WakeTarget::session(live->front()) : Storage::WakeTarget::chart_node(route.chart_id, node);
                    if (held)
                    {
                        target.node = node;
                    }
                    auto recorded = Storage::record_wake_event(
                        db, "question", target, route.question_id,
                        "tier " + std::to_string(route.tier) + " question " + route.question_id + " " + what + " node " + node);
                    if (!recorded)
                    {
                        return std::unexpected(recorded.error());
                    }
                    return {};
                };
                auto done = deps.write_queue
                                .submit([&](Storage::Database& db) -> std::expected<void, Error> {
                                    if (!route.node.empty())
                                    {
                                        if (auto woken = wake_node(db, route.node, "for"); !woken)
                                        {
                                            return woken;
                                        }
                                    }
                                    // The class's tell[] nodes: heard of, not asked to rule. A failure of one does not stop the rest.
                                    // (The user, as ruler or in tell[], gets no thread: see the comment above.)
                                    std::expected<void, Error> first_failure;
                                    for (const auto& told : route.tell_nodes)
                                    {
                                        if (auto woken = wake_node(db, told, "told to"); !woken && first_failure)
                                        {
                                            first_failure = std::move(woken);
                                        }
                                    }
                                    return first_failure;
                                })
                                .get();
                if (!done)
                {
                    std::cerr << "Kaarne: routing question " << route.question_id << " failed (" << done.error().message
                              << "); the question is posed either way" << std::endl;
                }
            }
        }

        // Tiers one batch of drafts and returns their routes (ask and plan share this).
        // `chart_for` yields the chart that governs a draft (nullopt = none: the default classes apply).
        template <typename ChartFor>
        [[nodiscard]] std::vector<QuestionRoute> tier_question_drafts(
            std::vector<Storage::QuestionDraft>& drafts, std::int64_t workspace_id, ChartFor&& chart_for)
        {
            std::vector<QuestionRoute> routes;
            routes.reserve(drafts.size());
            for (auto& draft : drafts)
            {
                const std::optional<Storage::LoadedOrgChart> governing = chart_for(draft);
                const Storage::OrgChart* chart = governing ? &governing->chart : nullptr;
                const auto link_texts = link_texts_for_tier_rule(draft.links);
                const auto ruling = Storage::decide_question_tier(chart, draft.tier, draft.title, draft.body, link_texts);
                const auto ruler = Storage::org_question_ruler(chart, ruling.tier, draft.title, draft.body, link_texts);
                // A draft that took the agent default and was not raised by a rule reports
                // tierSource "default" in the response; it is stored as "asker".
                const bool took_default = draft.tier_source == kDefaultTierSource && ruling.source != "rule";
                draft.tier = ruling.tier;
                draft.tier_source = ruling.source;
                draft.ruled_by_node = ruler.node;
                QuestionRoute route;
                route.workspace_id = workspace_id;
                route.title = draft.title;
                route.tier = ruling.tier;
                route.tier_source = took_default ? std::string(kDefaultTierSource) : ruling.source;
                route.reason = ruling.source == "rule"
                    ? "Raised to tier " + std::to_string(ruling.tier) + " by the rule \"" + ruling.rule_class + "\" (matched \"" + ruling.rule_match + "\")"
                    : took_default ? "Tier " + std::to_string(ruling.tier) + " by the agent default"
                                   : "Tier " + std::to_string(ruling.tier) + " as proposed by the asker";
                route.node = ruler.node;
                route.chart_id = governing ? governing->row.chart_id : 0;
                route.tell_nodes = ruler.tell_nodes;
                routes.push_back(std::move(route));
            }
            return routes;
        }

        // The chart a NEW plan's questions fall under: the `organisation` the call names, else the workspace
        // default (a plan has no chart row of its own yet when its questions are born).
        [[nodiscard]] std::optional<Storage::LoadedOrgChart> governing_chart_for_new_plan(
            ToolDeps& deps, std::int64_t workspace_id, const std::optional<std::string>& organisation)
        {
            std::int64_t chart_id = 0;
            if (organisation && !organisation->empty())
            {
                auto found = Storage::find_org_chart(deps.db, workspace_id, *organisation);
                if (!found || !*found)
                {
                    return std::nullopt;
                }
                chart_id = (*found)->chart_id;
            }
            else
            {
                auto resolved = Storage::resolve_org_chart(deps.db, workspace_id);
                if (!resolved || !*resolved)
                {
                    return std::nullopt;
                }
                chart_id = (*resolved)->chart.chart_id;
            }
            auto loaded = Storage::load_newest_org_chart(deps.db, chart_id);
            if (!loaded || !*loaded)
            {
                return std::nullopt;
            }
            return std::move(**loaded);
        }

        std::expected<nlohmann::json, Error> handle_work_plan_action(
            ToolDeps& deps, const nlohmann::json& arguments, const CallContext& context)
        {
            auto title = invalid_params(require_field<std::string>(arguments, "title"), "work(action=\"plan\") requires a string `title`");
            if (!title)
            {
                return std::unexpected(std::move(title).error());
            }
            const auto summary = optional_field<std::string>(arguments, "summary", std::string{}).value_or(std::string{});
            const auto doc_path = optional_field<std::string>(arguments, "docPath", std::string{}).value_or(std::string{});
            const auto status = optional_field<std::string>(arguments, "status", std::string{"active"}).value_or(std::string{"active"});

            auto tasks = parse_task_drafts(arguments);
            if (!tasks)
            {
                return std::unexpected(std::move(tasks).error());
            }
            std::vector<DraftAttachmentReport> question_attachment_reports;
            auto questions = parse_question_drafts(
                arguments, deps.own_agent_session_id.has_value(), question_attachments::path_access(deps, context), question_attachment_reports);
            if (!questions)
            {
                return std::unexpected(std::move(questions).error());
            }
            auto links = parse_links(arguments);
            if (!links)
            {
                return std::unexpected(std::move(links).error());
            }
            const auto goal = optional_field<std::string>(arguments, "goal", std::string{}).value_or(std::string{});
            // This plan's own default stage, born already set
            // — validated storage-side against `goal` above.
            const auto stage = optional_field<std::string>(arguments, "stage", std::string{}).value_or(std::string{});
            int importance = 1;
            if (arguments.contains("importance") && arguments.at("importance").is_string())
            {
                auto parsed = parse_priority(arguments.at("importance").get<std::string>());
                if (!parsed)
                {
                    return std::unexpected(std::move(parsed).error());
                }
                importance = *parsed;
            }
            auto provenance = resolve_work_scope(deps, arguments, context, /*require_workspace=*/true);
            if (!provenance)
            {
                return std::unexpected(std::move(provenance).error());
            }

            // `organisation` names the plan's org chart; checked first,
            // applied in the SAME writer job as the create.
            auto organisation = parse_organisation_argument(deps, arguments, provenance->workspace_id, context);
            if (!organisation)
            {
                return std::unexpected(std::move(organisation).error());
            }

            // A plan's born-with questions are tiered by the SAME rule as
            // `ask` -- the asker's proposal raised by the governing chart's questionClasses (the
            // named `organisation`, else the workspace default, else the built-in classes).
            std::vector<QuestionRoute> question_routes;
            if (!questions->empty())
            {
                const auto plan_chart = governing_chart_for_new_plan(deps, provenance->workspace_id, *organisation);
                question_routes = tier_question_drafts(
                    *questions, provenance->workspace_id, [&](const Storage::QuestionDraft&) { return plan_chart; });
            }
            // After tiering (parse_question_drafts's own comment).
            fold_dropped_attachment_lines(*questions, question_attachment_reports);

            // create_plan is a
            // plain W site (already Transaction::begin-wrapped internally)
            // — wrap the one call in a single submit() job.
            //
            // The
            // result IS needed (plan_id/task_ids/question_ids feed the
            // response below) so this stays a real .get() wait — same
            // safe-minimum approach as the update_task site below:
            // release dispatch_mutex_ around JUST the wait.
            std::expected<Storage::CreatePlanResult, Error> result;
            {
                UnlockForSlowIo unlocked(deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms);
                result = deps.write_queue
                             .submit([&](Storage::Database& db) -> std::expected<Storage::CreatePlanResult, Error> {
                                 auto created = Storage::create_plan(
                                     db, *title, summary, doc_path, status, *tasks, *links, *provenance, *questions, goal, importance, stage);
                                 if (created && organisation->has_value() && !(*organisation)->empty())
                                 {
                                     if (auto set = Storage::set_work_organisation(db, "plan", created->plan_id, **organisation, provenance->author_id);
                                         !set)
                                     {
                                         return std::unexpected(set.error());
                                     }
                                 }
                                 return created;
                             })
                             .get();
            }
            if (!result)
            {
                // create_plan's own validation errors (born-dead status,
                // bad priority, missing titles) are caller mistakes, not
                // server faults.
                return std::unexpected(Error{.code = ErrorCode::InvalidParams, .message = "work: " + result.error().message});
            }

            embed_new_work(deps);

            std::string text = "plan " + result->plan_id + " created";
            text += tasks->empty() ? " (not decomposed — add tasks with action=\"add\")\n"
                                   : " with " + std::to_string(result->task_ids.size()) + " task(s)\n";
            nlohmann::json task_ids = nlohmann::json::array();
            for (const auto& id : result->task_ids)
            {
                task_ids.push_back(id);
            }
            link_questions_raised_by(deps, result->question_ids);
            nlohmann::json question_ids = nlohmann::json::array();
            for (const auto& id : result->question_ids)
            {
                question_ids.push_back(id);
            }
            nlohmann::json question_tiers = nlohmann::json::array();
            for (std::size_t i = 0; i < result->question_ids.size() && i < question_routes.size(); ++i)
            {
                question_routes[i].question_id = result->question_ids[i];
                question_tiers.push_back(nlohmann::json{{"questionId", result->question_ids[i]}, {"tier", question_routes[i].tier},
                    {"tierSource", question_routes[i].tier_source}, {"ruledBy", ruled_by_text(question_routes[i].node)}});
            }
            route_questions(deps, question_routes);
            nlohmann::json dropped_attachments =
                report_question_attachments(deps, result->question_ids, question_attachment_reports, question_tiers, text);
            nlohmann::json structured{{"planId", result->plan_id}, {"taskIds", task_ids}, {"questionIds", question_ids}, {"tiers", question_tiers}};
            if (!dropped_attachments.empty())
            {
                structured["droppedAttachments"] = std::move(dropped_attachments);
            }
            return tool_result(std::move(text), std::move(structured));
        }

        // Resolves a `plan` argument (a real
        // plan id OR its short doc-number ordinal, "44") to a real plan_id
        // before any of the four places this tool accepts `plan` touch
        // storage, so they share one resolution path instead of four
        // copies. Same "caller mistake, not a server fault" treatment
        // create_plan's own validation errors already get elsewhere in
        // this file — the one real failure mode here is an ambiguous
        // ordinal (Storage::resolve_plan_ref's own refusal).
        [[nodiscard]] std::expected<std::string, Error> resolve_plan_argument(ToolDeps& deps, const std::string& plan_raw)
        {
            auto resolved = Storage::resolve_plan_ref(deps.db, plan_raw);
            if (!resolved)
            {
                return std::unexpected(Error{.code = ErrorCode::InvalidParams, .message = "work: " + resolved.error().message});
            }
            if (!*resolved)
            {
                return std::unexpected(Error{.code = ErrorCode::InvalidParams, .message = "work: no plan with id or ordinal `" + plan_raw + "`"});
            }
            return std::move(**resolved);
        }

        // What `answer` records about an agent caller that was allowed to rule.
        struct AgentAnswerGate
        {
            std::string citation; // "" = a human, or no chart: nothing to cite
            std::string node;
            std::string chart_name;
            std::int64_t chart_revision = 0;
            std::vector<std::string> warnings; // advise mode: what enforce would have refused
        };

        // An agent session (deps.own_agent_session_id) may rule a question only when
        // its node's rules[] cover the question's tier, read from the chart revision the
        // session was launched under (a chart edit never re-roles a running
        // session). Tier 3 refuses every agent, in advise mode too. No chart governing
        // the question, or a human caller: exactly as before.
        [[nodiscard]] std::expected<AgentAnswerGate, Error> gate_agent_answer(ToolDeps& deps, const std::string& question_id)
        {
            AgentAnswerGate gate;
            if (!deps.own_agent_session_id)
            {
                return gate;
            }
            auto question = Storage::get_question(deps.db, question_id);
            if (!question)
            {
                return std::unexpected(make_internal_error(question.error().message));
            }
            if (!*question)
            {
                return gate; // rule_question reports the unknown id
            }
            auto governing = governing_chart_for_question(deps, (*question)->workspace_id, (*question)->plan_id, (*question)->links);
            if (!governing)
            {
                return gate;
            }
            auto session = Storage::get_agent_session(deps.db, *deps.own_agent_session_id);
            std::string node;
            std::int64_t revision = governing->row.latest_revision;
            std::optional<Storage::OrgChart> bound_chart;
            if (session && *session && (*session)->org_chart_id == governing->row.chart_id && (*session)->org_node != Storage::kOrgNodeUnassigned)
            {
                node = (*session)->org_node;
                if ((*session)->org_chart_revision > 0 && (*session)->org_chart_revision != governing->row.latest_revision)
                {
                    auto raw = Storage::export_org_chart(
                        deps.db, governing->row.workspace_id, governing->row.name, (*session)->org_chart_revision);
                    if (raw && raw->has_value())
                    {
                        if (auto parsed = Storage::parse_org_chart(**raw); parsed)
                        {
                            bound_chart = std::move(*parsed);
                            revision = (*session)->org_chart_revision;
                        }
                    }
                }
            }
            const Storage::OrgChart& evaluated = bound_chart ? *bound_chart : governing->chart;
            const int tier = (*question)->tier;
            const auto check = Storage::check_org_agent_answer(evaluated, node, tier);
            gate.node = node;
            gate.chart_name = governing->row.name;
            gate.chart_revision = revision;
            if (!check.allowed)
            {
                const std::string reason = "org chart \"" + governing->row.name + "\" revision " + std::to_string(revision) + ": " + check.reason;
                if (governing->row.enforcement == "enforce" || tier >= 3)
                {
                    return std::unexpected(make_forbidden("work: answer refused -- " + reason));
                }
                gate.warnings.push_back("advise mode, would be refused: " + reason);
                return gate;
            }
            gate.citation = "ruled by node \"" + node + "\" under org chart \"" + governing->row.name + "\" revision " + std::to_string(revision);
            return gate;
        }

        // `ask` (Contributor): agents pose. Plan-scoped when
        // `plan` is given (the container decides the workspace), loose to
        // the team otherwise.
        //
        // The creation itself is
        // Tools::ask_questions (below, after this namespace), shared with
        // POST /api/work/questions. This handler keeps what is the tool's own:
        // the plan ordinal, the workspace/repo scope and its authorization,
        // and the reply.
        std::expected<nlohmann::json, Error> handle_work_ask_action(
            ToolDeps& deps, const nlohmann::json& arguments, const CallContext& context)
        {
            auto plan = optional_field<std::string>(arguments, "plan", std::string{}).value_or(std::string{});
            if (!plan.empty())
            {
                auto resolved_plan = resolve_plan_argument(deps, plan);
                if (!resolved_plan)
                {
                    return std::unexpected(std::move(resolved_plan).error());
                }
                plan = std::move(*resolved_plan);
            }
            auto provenance = resolve_work_scope(deps, arguments, context, /*require_workspace=*/plan.empty());
            if (!provenance)
            {
                return std::unexpected(std::move(provenance).error());
            }
            auto asked = ask_questions(
                deps, arguments,
                AskQuestionsTarget{.plan_id = plan,
                    .workspace_id = provenance->workspace_id,
                    .repo_id = provenance->repo_id,
                    .principal_id = provenance->author_id,
                    // The tool's one `path` rule for THIS caller.
                    .attachment_paths = question_attachments::path_access(deps, context)});
            if (!asked)
            {
                return std::unexpected(std::move(asked).error());
            }
            std::vector<std::string> question_ids;
            std::vector<DraftAttachmentReport> attachment_reports;
            nlohmann::json ids = nlohmann::json::array();
            nlohmann::json tiers = nlohmann::json::array();
            std::string tier_lines;
            for (auto& question : *asked)
            {
                ids.push_back(question.question_id);
                tiers.push_back(nlohmann::json{{"questionId", question.question_id}, {"tier", question.tier}, {"tierSource", question.tier_source},
                    {"ruledBy", ruled_by_text(question.ruled_by_node)}});
                if (question.tier_source == "rule" || !question.ruled_by_node.empty())
                {
                    tier_lines += "  " + question.question_id.substr(0, 8) + "… tier " + std::to_string(question.tier) + " (" + question.tier_source +
                        "), ruled by " + ruled_by_text(question.ruled_by_node) + "\n";
                }
                question_ids.push_back(question.question_id);
                attachment_reports.push_back(
                    DraftAttachmentReport{.given = question.attachments_given, .dropped = std::move(question.dropped_attachments)});
            }
            std::string text =
                std::to_string(question_ids.size()) + " question(s) posed" + (plan.empty() ? " to the team" : "") + " — awaiting ruling\n" + tier_lines;
            nlohmann::json dropped_attachments = report_question_attachments(deps, question_ids, attachment_reports, tiers, text);
            nlohmann::json structured{{"questionIds", ids}, {"tiers", tiers}};
            if (!dropped_attachments.empty())
            {
                structured["droppedAttachments"] = std::move(dropped_attachments);
            }
            return tool_result(std::move(text), std::move(structured));
        }

        // `goal` (Contributor): the milestone tier. Born planned
        // (upcoming) unless status says current.
        std::expected<nlohmann::json, Error> handle_work_goal_action(
            ToolDeps& deps, const nlohmann::json& arguments, const CallContext& context)
        {
            auto title = invalid_params(require_field<std::string>(arguments, "title"), "work(action=\"goal\") requires a string `title`");
            if (!title)
            {
                return std::unexpected(std::move(title).error());
            }
            const auto summary = optional_field<std::string>(arguments, "summary", std::string{}).value_or(std::string{});
            const auto status = optional_field<std::string>(arguments, "status", std::string{"planned"}).value_or(std::string{"planned"});
            std::optional<std::int64_t> ordinal;
            if (arguments.contains("ordinal") && arguments.at("ordinal").is_number_integer())
            {
                ordinal = arguments.at("ordinal").get<std::int64_t>();
            }
            auto provenance = resolve_work_scope(deps, arguments, context, /*require_workspace=*/true);
            if (!provenance)
            {
                return std::unexpected(std::move(provenance).error());
            }
            // create_goal is a
            // plain W site (already Transaction::begin-wrapped internally)
            // — wrap the one call in a single submit() job.
            //
            // The result is needed for the response — release dispatch_mutex_
            // around JUST the wait.
            std::expected<std::string, Error> goal_id;
            {
                UnlockForSlowIo unlocked(deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms);
                goal_id = deps.write_queue
                              .submit([&](Storage::Database& db) { return Storage::create_goal(db, *title, summary, status, ordinal, *provenance); })
                              .get();
            }
            if (!goal_id)
            {
                return std::unexpected(Error{.code = ErrorCode::InvalidParams, .message = "work: " + goal_id.error().message});
            }
            embed_new_work(deps);
            return tool_result(
                "goal " + *goal_id + " created (" + status + "): " + *title + "\n", nlohmann::json{{"goalId", *goal_id}});
        }

        // `stage` (Contributor): a goal's own phases/lanes.
        // Mirrors `goal`'s own creation shape one tier down — born planned
        // unless status says current, requires a `goal` to belong to.
        std::expected<nlohmann::json, Error> handle_work_stage_action(
            ToolDeps& deps, const nlohmann::json& arguments, const CallContext& context)
        {
            auto goal = invalid_params(
                require_field<std::string>(arguments, "goal"), "work(action=\"stage\") requires a string `goal` (the goal id this stage belongs to)");
            if (!goal)
            {
                return std::unexpected(std::move(goal).error());
            }
            auto title = invalid_params(require_field<std::string>(arguments, "title"), "work(action=\"stage\") requires a string `title`");
            if (!title)
            {
                return std::unexpected(std::move(title).error());
            }
            const auto status = optional_field<std::string>(arguments, "status", std::string{"planned"}).value_or(std::string{"planned"});
            std::optional<std::int64_t> ordinal;
            if (arguments.contains("ordinal") && arguments.at("ordinal").is_number_integer())
            {
                ordinal = arguments.at("ordinal").get<std::int64_t>();
            }
            // stages are workspace-agnostic rows keyed only by
            // goal_id (mirroring goal_stage's own schema — no
            // workspace_id column of its own), but WorkProvenance still
            // supplies author_id from CallContext; workspace scoping
            // itself is irrelevant here since `goal` already resolved it.
            auto provenance = resolve_work_scope(deps, arguments, context, /*require_workspace=*/false);
            if (!provenance)
            {
                return std::unexpected(std::move(provenance).error());
            }
            // create_goal_stage
            // is a plain W site (already Transaction::begin-wrapped
            // internally) — wrap the one call in a single submit() job.
            //
            // The result is needed for the response — release dispatch_mutex_
            // around JUST the wait.
            std::expected<std::string, Error> stage_id;
            {
                UnlockForSlowIo unlocked(deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms);
                stage_id =
                    deps.write_queue.submit([&](Storage::Database& db) { return Storage::create_goal_stage(db, *goal, *title, ordinal, status, *provenance); })
                        .get();
            }
            if (!stage_id)
            {
                return std::unexpected(Error{.code = ErrorCode::InvalidParams, .message = "work: " + stage_id.error().message});
            }
            return tool_result(
                "stage " + *stage_id + " created (" + status + ") under goal " + *goal + ": " + *title + "\n",
                nlohmann::json{{"stageId", *stage_id}, {"goalId", *goal}});
        }

        // A Maintainer-or-above gate
        // INSIDE a handler (the same rule as authorize_content_edit, with
        // the workspace and the act named by the caller). The `gate` and
        // `review` actions register at the Contributor floor because part of
        // each is a Contributor act (creating a gate row; an agent's verdict
        // on a task it verified); the Maintainer-only parts check here. The
        // stdio operator is exempt, like every role gate in this tool; an
        // admin principal counts as Maintainer-or-above, the rule
        // ReviewStore's principal_is_maintainer applies to approvals.
        [[nodiscard]] std::expected<void, Error> require_workspace_maintainer(
            ToolDeps& deps, std::int64_t workspace_id, const CallContext& context, std::string_view act)
        {
            if (context.transport != CallContext::Transport::Http || !context.principal)
            {
                return {};
            }
            if (context.principal->is_admin)
            {
                return {};
            }
            auto role = Storage::membership_role(deps.db, workspace_id, context.principal->principal_id);
            if (!role)
            {
                return std::unexpected(make_internal_error(role.error().message));
            }
            if (!*role || **role < Storage::Role::Maintainer)
            {
                return std::unexpected(make_forbidden(std::string(act) + " needs Maintainer in this workspace"));
            }
            return {};
        }

        // `gate` (Contributor to create; Maintainer to
        // tick). Two shapes:
        //   create: `goal` (+ `stage`, a stage id of that goal -> stage
        //     scope; absent -> a release gate), `kind` (default manual),
        //     `title`, `ordinal`? -- GoalGateStore's scope/kind refusals
        //     (a release-only kind on a stage, a stage-only kind on the
        //     release, a second computed row of a kind, a stage of another
        //     goal) ride back verbatim.
        //   tick: `id` = a gate id, `ticked` true|false, `note` -- a MANUAL
        //     row only (a computed kind refuses).
        std::expected<nlohmann::json, Error> handle_work_gate_action(
            ToolDeps& deps, const nlohmann::json& arguments, const CallContext& context)
        {
            const auto gate_id = optional_field<std::string>(arguments, "id", std::string{}).value_or(std::string{});
            if (!gate_id.empty())
            {
                auto existing = Storage::get_goal_gate(deps.db, gate_id);
                if (!existing)
                {
                    return std::unexpected(make_internal_error(existing.error().message));
                }
                if (!*existing)
                {
                    return std::unexpected(Error{.code = ErrorCode::InvalidParams, .message = "work: no gate with id `" + gate_id + "`"});
                }
                if (!arguments.contains("ticked") || !arguments.at("ticked").is_boolean())
                {
                    return std::unexpected(Error{
                        .code = ErrorCode::InvalidParams,
                        .message = "work(action=\"gate\") with an `id` ticks or unticks a manual gate -- pass `ticked` true|false (and a `note`)",
                    });
                }
                const bool ticked = arguments.at("ticked").get<bool>();
                const auto note = optional_field<std::string>(arguments, "note", std::string{}).value_or(std::string{});
                auto workspace_id = work_entity_workspace_id(deps.db, "goal", (*existing)->goal_id);
                if (!workspace_id)
                {
                    return std::unexpected(std::move(workspace_id).error());
                }
                if (auto authorized = require_workspace_maintainer(deps, *workspace_id, context, "ticking a gate"); !authorized)
                {
                    return std::unexpected(std::move(authorized).error());
                }
                const std::optional<std::int64_t> principal_id =
                    context.principal ? std::optional<std::int64_t>(context.principal->principal_id) : std::nullopt;
                std::expected<void, Error> r;
                {
                    UnlockForSlowIo unlocked(deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms);
                    r = deps.write_queue
                            .submit([&](Storage::Database& db) {
                                return ticked ? Storage::tick_goal_gate(db, gate_id, principal_id, note) : Storage::untick_goal_gate(db, gate_id, note);
                            })
                            .get();
                }
                if (!r)
                {
                    return std::unexpected(Error{.code = ErrorCode::InvalidParams, .message = "work: " + r.error().message});
                }
                return tool_result(
                    "gate " + gate_id + (ticked ? " ticked" : " unticked") + " (" + (*existing)->title + ")\n",
                    nlohmann::json{{"gateId", gate_id}, {"kind", "gate"}, {"goalId", (*existing)->goal_id}, {"ticked", ticked}});
            }

            auto goal = invalid_params(
                require_field<std::string>(arguments, "goal"),
                "work(action=\"gate\") requires a string `goal` (the release the gate belongs to) -- or an `id` + `ticked` to tick a manual gate");
            if (!goal)
            {
                return std::unexpected(std::move(goal).error());
            }
            const auto stage = optional_field<std::string>(arguments, "stage", std::string{}).value_or(std::string{});
            const auto kind = optional_field<std::string>(arguments, "kind", std::string{"manual"}).value_or(std::string{"manual"});
            const auto title = optional_field<std::string>(arguments, "title", std::string{}).value_or(std::string{});
            std::optional<std::int64_t> ordinal;
            if (arguments.contains("ordinal") && arguments.at("ordinal").is_number_integer())
            {
                ordinal = arguments.at("ordinal").get<std::int64_t>();
            }
            std::expected<std::string, Error> created;
            {
                UnlockForSlowIo unlocked(deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms);
                created = deps.write_queue.submit([&](Storage::Database& db) { return Storage::add_goal_gate(db, *goal, stage, kind, title, ordinal); })
                              .get();
            }
            if (!created)
            {
                return std::unexpected(Error{.code = ErrorCode::InvalidParams, .message = "work: " + created.error().message});
            }
            nlohmann::json structured{{"gateId", *created}, {"goalId", *goal}, {"kind", kind}, {"scope", stage.empty() ? "release" : "stage"}};
            if (!stage.empty())
            {
                structured["stageId"] = stage;
            }
            return tool_result(
                "gate " + *created + " created (" + kind + ", " + (stage.empty() ? "release" : "stage " + stage) + "): " + title + "\n",
                std::move(structured));
        }

        // `review`: a verdict on a goal, a stage or a
        // task (kind auto-detected from `id`). `verdict` approve |
        // request_changes, `note`?. Who may file:
        //   * a human / operator-side principal: Maintainer in the
        //     subject's workspace, any of the three kinds (the stdio
        //     operator has no principal to attribute the row to -- refused
        //     with a pointer);
        //   * an AGENT session (deps.own_agent_session_id): only on a TASK it
        //     verified (the task carries a spawned|worked_in link to this
        //     session, or a change row joins the attestation to the task)
        //     and only with an `attestationId` that session owns. Goal and
        //     stage verdicts are a human's act -- agents never release. (The
        //     automatic Verifier path is separate; this is the manual one.)
        std::expected<nlohmann::json, Error> handle_work_review_action(
            ToolDeps& deps, const nlohmann::json& arguments, const CallContext& context)
        {
            auto id = invalid_params(
                require_field<std::string>(arguments, "id"), "work(action=\"review\") requires a string `id` (a goal, stage or task id)");
            if (!id)
            {
                return std::unexpected(std::move(id).error());
            }
            auto verdict = invalid_params(
                require_field<std::string>(arguments, "verdict"), "work(action=\"review\") requires a string `verdict` (approve | request_changes)");
            if (!verdict)
            {
                return std::unexpected(std::move(verdict).error());
            }
            if (*verdict != "approve" && *verdict != "request_changes")
            {
                return std::unexpected(Error{
                    .code = ErrorCode::InvalidParams,
                    .message = "work(action=\"review\"): `verdict` is approve | request_changes -- got `" + *verdict + "`",
                });
            }
            const auto note = optional_field<std::string>(arguments, "note", std::string{}).value_or(std::string{});
            const auto attestation_id = optional_field<std::string>(arguments, "attestationId", std::string{}).value_or(std::string{});

            auto kind = expand_work_id(deps.db, *id);
            if (!kind)
            {
                return std::unexpected(kind.error());
            }
            if (!*kind)
            {
                return std::unexpected(Error{.code = ErrorCode::InvalidParams, .message = "work: no goal, stage or task with id `" + *id + "`"});
            }
            if (**kind != "goal" && **kind != "stage" && **kind != "task")
            {
                return std::unexpected(Error{
                    .code = ErrorCode::InvalidParams,
                    .message = "work(action=\"review\"): `" + *id + "` is a " + **kind + " -- a review is filed on a goal (release), a stage or a task",
                });
            }
            if (!context.principal)
            {
                return std::unexpected(Error{
                    .code = ErrorCode::InvalidParams,
                    .message = "work(action=\"review\"): a review is attributed to a principal and the operator (stdio) has none -- file it as an "
                               "authenticated Maintainer (the dashboard, or an authenticated session)",
                });
            }
            auto workspace_id = work_entity_workspace_id(deps.db, **kind, *id);
            if (!workspace_id)
            {
                return std::unexpected(std::move(workspace_id).error());
            }

            if (!attestation_id.empty())
            {
                // Prepared+bound in
                // GateAttestationStore, stepped here as before.
                auto owner = Storage::prepare_attestation_owner_query(deps.db, attestation_id);
                if (!owner)
                {
                    return std::unexpected(make_internal_error("work: review could not read the attestation"));
                }
                auto owner_row = owner->step();
                if (!owner_row)
                {
                    return std::unexpected(make_internal_error(owner_row.error().message));
                }
                if (!*owner_row)
                {
                    return std::unexpected(Error{
                        .code = ErrorCode::InvalidParams, .message = "work(action=\"review\"): no gate attestation with id `" + attestation_id + "`"});
                }
                if (deps.own_agent_session_id && owner->column_text(0) != *deps.own_agent_session_id)
                {
                    return std::unexpected(make_forbidden(
                        "an agent session files a verdict only with an attestation id it owns -- `" + attestation_id +
                        "` belongs to another session"));
                }
            }

            std::string session_id;
            if (deps.own_agent_session_id)
            {
                session_id = *deps.own_agent_session_id;
                if (**kind != "task")
                {
                    return std::unexpected(make_forbidden(
                        "an agent session may file a verdict only on a task it verified -- a goal or stage verdict is a Maintainer's (human) act"));
                }
                if (attestation_id.empty())
                {
                    return std::unexpected(Error{
                        .code = ErrorCode::InvalidParams,
                        .message = "work(action=\"review\"): an agent session files a verdict only with the `attestationId` of its own gate "
                                   "attestation on that task",
                    });
                }
                bool verified = false;
                auto task = Storage::get_task(deps.db, *id);
                if (!task)
                {
                    return std::unexpected(make_internal_error(task.error().message));
                }
                if (*task)
                {
                    for (const auto& link : (*task)->links)
                    {
                        if (link.target_kind == "session" && link.target_id == session_id && (link.relation == "spawned" || link.relation == "worked_in"))
                        {
                            verified = true;
                            break;
                        }
                    }
                }
                if (!verified)
                {
                    // The join probe lives in ChangeStore.
                    verified = Storage::change_joins_attestation(deps.db, *id, attestation_id, session_id);
                }
                if (!verified)
                {
                    return std::unexpected(make_forbidden(
                        "an agent session may file a verdict only on a task it verified -- `" + *id +
                        "` carries no spawned/worked_in link to this session and no change joining your attestation to it"));
                }
            }
            else if (auto authorized = require_workspace_maintainer(deps, *workspace_id, context, "filing a review"); !authorized)
            {
                return std::unexpected(std::move(authorized).error());
            }

            Storage::ReviewDraft draft{
                .subject_kind = **kind,
                .subject_id = *id,
                .reviewer_id = context.principal->principal_id,
                .session_id = session_id,
                .verdict = *verdict,
                .note = note,
                .attestation_id = attestation_id,
            };
            std::expected<std::string, Error> review_id;
            {
                UnlockForSlowIo unlocked(deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms);
                review_id = deps.write_queue.submit([&](Storage::Database& db) { return Storage::add_review(db, draft); }).get();
            }
            if (!review_id)
            {
                return std::unexpected(Error{.code = ErrorCode::InvalidParams, .message = "work: " + review_id.error().message});
            }
            return tool_result(
                "review " + *review_id + " filed on " + **kind + " " + *id + ": " + *verdict + "\n",
                nlohmann::json{{"reviewId", *review_id}, {"subjectKind", **kind}, {"subjectId", *id}, {"verdict", *verdict}});
        }

        // `propose` (Contributor): any team member's turn to weigh
        // in on a still-open question (a secondary answers table for multiple
        // proposals from team members is a later step). Refused once the question has
        // left 'open', the same closed-thing rule create_plan's born-done
        // refusal follows.
        std::expected<nlohmann::json, Error> handle_work_propose_action(
            ToolDeps& deps, const nlohmann::json& arguments, const CallContext& context)
        {
            auto id = invalid_params(require_field<std::string>(arguments, "id"), "work(action=\"propose\") requires a string `id` (a question id)");
            if (!id)
            {
                return std::unexpected(std::move(id).error());
            }
            auto proposal = invalid_params(
                require_field<std::string>(arguments, "proposal"),
                "work(action=\"propose\") requires a string `proposal` (the proposed answer text)");
            if (!proposal)
            {
                return std::unexpected(std::move(proposal).error());
            }
            const std::optional<std::int64_t> principal_id =
                context.principal ? std::optional<std::int64_t>(context.principal->principal_id) : std::nullopt;

            // The proposal's images, through the one
            // parser. A refused entry is a visible line on the proposal text (an empty
            // proposal stays empty, so the store's "needs body text" refusal stands) and a
            // droppedAttachments item; the accepted images are stored with the proposal.
            const bool attachments_given = arguments.contains("attachments") && !arguments.at("attachments").is_null();
            question_attachments::QuestionAttachmentBatch batch;
            if (attachments_given)
            {
                auto parsed = question_attachments::parse_question_attachments(
                    arguments.at("attachments"), question_attachments::path_access(deps, context));
                if (!parsed)
                {
                    return std::unexpected(Error{.code = ErrorCode::InvalidParams, .message = "work: " + parsed.error()});
                }
                batch = std::move(*parsed);
            }
            const std::string proposal_text =
                proposal->empty() ? *proposal : channel_attachments::fold_dropped_markers(*proposal, batch.dropped);

            // propose_answer is
            // an RW-hybrid — wrap the one call in a single
            // submit() job.
            //
            // The result is needed for the response — release dispatch_mutex_
            // around JUST the wait.
            std::expected<std::string, Error> proposal_id;
            {
                UnlockForSlowIo unlocked(deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms);
                proposal_id = deps.write_queue
                                  .submit([&](Storage::Database& db) {
                                      return Storage::propose_answer(db, *id, proposal_text, principal_id, batch.accepted);
                                  })
                                  .get();
            }
            if (!proposal_id)
            {
                return std::unexpected(Error{.code = ErrorCode::InvalidParams, .message = "work: " + proposal_id.error().message});
            }
            std::string text = "proposal `" + *proposal_id + "` added to question `" + *id + "` — awaiting the ruling\n";
            nlohmann::json structured{{"proposalId", *proposal_id}, {"questionId", *id}};
            if (attachments_given)
            {
                // Read back: the stored name and size, not the request's.
                std::vector<Storage::QuestionAttachmentRecord> stored;
                if (auto row = Storage::get_proposal(deps.db, *proposal_id); row && *row)
                {
                    stored = (*row)->attachments;
                }
                structured["attachments"] = question_attachments::attachments_json(stored);
                structured["droppedAttachments"] = channel_attachments::dropped_json(batch.dropped);
                if (!stored.empty())
                {
                    text += std::to_string(stored.size()) + " image(s) attached\n";
                }
                if (!batch.dropped.empty())
                {
                    text += channel_attachments::fold_dropped_markers({}, batch.dropped) + "\n";
                }
            }
            return tool_result(std::move(text), std::move(structured));
        }

        // `answer` (Maintainer): humans rule; an agent may scribe
        // a ruling given in chat (answered_by records the scribe honestly).
        // The ruling auto-writes a decision memory; RE-answering
        // supersedes the earlier one — ruling history lives where history
        // lives, and the next session's digest carries the current ruling.
        // `chosenProposal` (a proposal id) accepts one of the
        // question's proposals — with `answer` given too, the admin's text
        // wins (a synthesis that may draw on the proposal); with `answer`
        // omitted, the proposal's own body becomes the ruling verbatim.
        // Both `chosenOption` and `chosenProposal` may ride the same call.
        std::expected<nlohmann::json, Error> handle_work_answer_action(
            ToolDeps& deps, const nlohmann::json& arguments, const CallContext& context)
        {
            auto id = invalid_params(require_field<std::string>(arguments, "id"), "work(action=\"answer\") requires a string `id` (a question id)");
            if (!id)
            {
                return std::unexpected(std::move(id).error());
            }
            auto resolved_kind = expand_work_id(deps.db, *id, "question");
            if (!resolved_kind) { return std::unexpected(resolved_kind.error()); }
            const auto answer_text = optional_field<std::string>(arguments, "answer", std::string{}).value_or(std::string{});
            std::optional<std::int64_t> chosen_option;
            if (arguments.contains("chosenOption") && arguments.at("chosenOption").is_number_integer())
            {
                chosen_option = arguments.at("chosenOption").get<std::int64_t>();
            }
            std::optional<std::string> chosen_proposal;
            if (arguments.contains("chosenProposal") && arguments.at("chosenProposal").is_string())
            {
                chosen_proposal = arguments.at("chosenProposal").get<std::string>();
            }
            const std::optional<std::int64_t> principal_id =
                context.principal ? std::optional<std::int64_t>(context.principal->principal_id) : std::nullopt;

            // The ruling's images (`attachments`) and the
            // ruling images to drop (`removeAttachments`: their n), parsed before anything is
            // read or written -- a malformed list refuses the call.
            const bool attachments_given = arguments.contains("attachments") && !arguments.at("attachments").is_null();
            RulingAttachments ruling_attachments;
            if (attachments_given)
            {
                auto parsed = question_attachments::parse_question_attachments(
                    arguments.at("attachments"), question_attachments::path_access(deps, context));
                if (!parsed)
                {
                    return std::unexpected(Error{.code = ErrorCode::InvalidParams, .message = "work: " + parsed.error()});
                }
                ruling_attachments.files = std::move(parsed->accepted);
                ruling_attachments.dropped = std::move(parsed->dropped);
            }
            if (arguments.contains("removeAttachments"))
            {
                auto remove = question_attachments::parse_remove_attachments(arguments.at("removeAttachments"));
                if (!remove)
                {
                    return std::unexpected(Error{.code = ErrorCode::InvalidParams, .message = "work: " + remove.error()});
                }
                ruling_attachments.remove = std::move(*remove);
            }

            // An agent session rules only what its node's rules[] cover; tier 3 is the
            // user's alone. No chart governing the question, or a human caller: unchanged.
            auto gate = gate_agent_answer(deps, *id);
            if (!gate)
            {
                return std::unexpected(std::move(gate).error());
            }

            // A ruled question is not silently re-ruled by an agent session: a re-answer needs the explicit
            // `supersede`=true. A human/operator caller (no agent session) keeps "re-answering supersedes".
            if (deps.own_agent_session_id)
            {
                const bool supersede = arguments.contains("supersede") && arguments.at("supersede").is_boolean() &&
                    arguments.at("supersede").get<bool>();
                auto current = Storage::get_question(deps.db, *id);
                if (!current)
                {
                    return std::unexpected(make_internal_error(current.error().message));
                }
                if (*current && (*current)->status == "answered" && !supersede)
                {
                    return std::unexpected(Error{
                        .code = ErrorCode::InvalidParams,
                        .message = "work: question `" + *id + "` is already answered; an agent session may re-answer it only with "
                                   "an explicit `supersede`=true (the earlier ruling and its decision memory are then superseded)",
                    });
                }
            }

            auto ruled =
                rule_question(deps, *id, answer_text, chosen_option, principal_id, chosen_proposal, gate->citation, ruling_attachments);
            if (!ruled)
            {
                return std::unexpected(std::move(ruled).error());
            }

            nlohmann::json structured{{"questionId", *id}};
            // Every image on the ruling after this call (a re-answer's kept
            // ones included) and what was refused. A ruling without images keeps its reply shape.
            // "refused" is the flow's list -- the parser's entries, then the
            // files that did not fit beside the images the ruling keeps (6 in all).
            if (attachments_given || !ruling_attachments.remove.empty() || !ruled->answer_attachments.empty())
            {
                structured["answerAttachments"] = question_attachments::attachments_json(ruled->answer_attachments);
                structured["droppedAttachments"] = channel_attachments::dropped_json(ruled->dropped_attachments);
            }
            if (!gate->citation.empty())
            {
                structured["ruledByNode"] = gate->node;
                structured["orgChart"] = gate->chart_name;
                structured["orgChartRevision"] = gate->chart_revision;
            }
            if (!gate->warnings.empty())
            {
                structured["warnings"] = gate->warnings;
            }
            std::string text = "ruled: " + ruled->title + "\n";
            if (!ruled->answer_attachments.empty())
            {
                text += std::to_string(ruled->answer_attachments.size()) + " image(s) on the ruling\n";
            }
            if (!ruled->dropped_attachments.empty())
            {
                text += channel_attachments::fold_dropped_markers({}, ruled->dropped_attachments) + "\n";
            }
            if (ruled->decision_memory_id)
            {
                structured["decisionMemoryId"] = *ruled->decision_memory_id;
                text += "decision memory `" + *ruled->decision_memory_id + "` written — the next session's digest carries this ruling\n";
            }
            // who the ruling was delivered to (the asker and
            // its lead) and who was skipped (not running).
            structured["notifiedSessions"] = ruled->notified_sessions;
            if (!ruled->skipped_sessions.empty())
            {
                structured["skippedSessions"] = ruled->skipped_sessions;
            }
            if (!ruled->notified_sessions.empty())
            {
                text += "ruling delivered to " + std::to_string(ruled->notified_sessions.size()) + " session(s) (the asker and its lead)\n";
            }
            return tool_result(std::move(text), std::move(structured));
        }

        std::expected<nlohmann::json, Error> handle_work_add_action(
            ToolDeps& deps, const nlohmann::json& arguments, const CallContext& context)
        {
            // A single quick add surprised on the
            // non-empty `tasks` array requirement (first instinct is a
            // top-level title/body, the way `remember` itself works).
            // Accepts a single-task shorthand: a top-level `title` (with
            // the same optional body/priority/goal/stage/links every
            // tasks[] entry already carries) is treated as
            // tasks:[{title, ...}] when `tasks` itself wasn't given.
            // `tasks` wins if both are present — one obvious meaning for
            // "you gave both," not a merge worth inventing.
            nlohmann::json effective_arguments = arguments;
            const bool has_real_tasks_array = effective_arguments.contains("tasks") && effective_arguments.at("tasks").is_array() &&
                !effective_arguments.at("tasks").empty();
            if (!has_real_tasks_array && effective_arguments.contains("title") && effective_arguments.at("title").is_string())
            {
                nlohmann::json shorthand_task{{"title", effective_arguments.at("title")}};
                for (const char* field : {"body", "priority", "goal", "stage", "links"})
                {
                    if (effective_arguments.contains(field))
                    {
                        shorthand_task[field] = effective_arguments.at(field);
                    }
                }
                effective_arguments["tasks"] = nlohmann::json::array({std::move(shorthand_task)});
            }

            auto tasks = parse_task_drafts(effective_arguments);
            if (!tasks)
            {
                return std::unexpected(std::move(tasks).error());
            }
            if (tasks->empty())
            {
                return std::unexpected(Error{
                    .code = ErrorCode::InvalidParams,
                    .message = "work(action=\"add\") requires either a non-empty `tasks` array, or a top-level `title` for a single "
                               "task (each shape accepts: title, body?, priority?, goal?, stage?, links?)",
                });
            }

            auto plan = optional_field<std::string>(arguments, "plan", std::string{}).value_or(std::string{});
            if (!plan.empty())
            {
                auto resolved_plan = resolve_plan_argument(deps, plan);
                if (!resolved_plan)
                {
                    return std::unexpected(std::move(resolved_plan).error());
                }
                plan = std::move(*resolved_plan);
            }
            // With a plan, the tasks land in the plan's workspace (the
            // store overrides); without one these are parentless todos and
            // need their scope stated.
            auto provenance = resolve_work_scope(deps, arguments, context, /*require_workspace=*/plan.empty());
            if (!provenance)
            {
                return std::unexpected(std::move(provenance).error());
            }

            // A top-level `organisation` names the org chart of every task this
            // call adds (the tasks' workspace is the plan's when there is one).
            std::int64_t add_workspace_id = provenance->workspace_id;
            if (!plan.empty())
            {
                auto plan_workspace = work_entity_workspace_id(deps.db, "plan", plan);
                if (!plan_workspace)
                {
                    return std::unexpected(std::move(plan_workspace).error());
                }
                add_workspace_id = *plan_workspace;
            }
            auto organisation = parse_organisation_argument(deps, arguments, add_workspace_id, context);
            if (!organisation)
            {
                return std::unexpected(std::move(organisation).error());
            }

            // add_tasks is a
            // plain W site (already Transaction::begin-wrapped internally)
            // — wrap the one call in a single submit() job.
            //
            // The result is needed for the response — release dispatch_mutex_
            // around JUST the wait.
            std::expected<std::vector<std::string>, Error> result;
            {
                UnlockForSlowIo unlocked(deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms);
                result = deps.write_queue
                             .submit([&](Storage::Database& db) -> std::expected<std::vector<std::string>, Error> {
                                 auto added = Storage::add_tasks(db, plan.empty() ? std::nullopt : std::optional<std::string_view>(plan), *tasks, *provenance);
                                 if (added && organisation->has_value() && !(*organisation)->empty())
                                 {
                                     for (const auto& task_id : *added)
                                     {
                                         if (auto set = Storage::set_work_organisation(db, "task", task_id, **organisation, provenance->author_id); !set)
                                         {
                                             return std::unexpected(set.error());
                                         }
                                     }
                                 }
                                 return added;
                             })
                             .get();
            }
            if (!result)
            {
                return std::unexpected(Error{.code = ErrorCode::InvalidParams, .message = "work: " + result.error().message});
            }

            embed_new_work(deps);

            nlohmann::json task_ids = nlohmann::json::array();
            for (const auto& id : *result)
            {
                task_ids.push_back(id);
            }
            std::string text = std::to_string(result->size()) + " task(s) added" + (plan.empty() ? " as parentless todos\n" : "\n");
            return tool_result(std::move(text), nlohmann::json{{"taskIds", task_ids}});
        }

        // The single-update body, unchanged, just renamed
        // so handle_work_update_action below can become a thin batch
        // dispatcher over it without duplicating any of this logic.
        std::expected<nlohmann::json, Error> handle_work_update_one_body(
            ToolDeps& deps, const nlohmann::json& arguments, const CallContext& context)
        {
            auto id = invalid_params(require_field<std::string>(arguments, "id"), "work(action=\"update\") requires a string `id` (a plan or task id)");
            if (!id)
            {
                return std::unexpected(std::move(id).error());
            }

            auto kind = expand_work_id(deps.db, *id);
            if (!kind)
            {
                return std::unexpected(kind.error());
            }
            if (!*kind)
            {
                return std::unexpected(Error{
                    .code = ErrorCode::InvalidParams, .message = "work: no plan, task, question, or goal with id `" + *id + "`"});
            }

            auto links = parse_links(arguments);
            if (!links)
            {
                return std::unexpected(std::move(links).error());
            }
            // `unlink` removes waits_on
            // links, and only a TASK carries them. On any other kind it is
            // refused here rather than silently ignored -- a removal that did
            // not happen must never read as an update that succeeded.
            auto unlinks = parse_unlinks(arguments);
            if (!unlinks)
            {
                return std::unexpected(std::move(unlinks).error());
            }
            if (!unlinks->empty() && **kind != "task")
            {
                return std::unexpected(Error{
                    .code = ErrorCode::InvalidParams,
                    .message = "work: `unlink` removes a task's waits_on link -- `" + *id + "` is a " + **kind +
                               " (its links are append-only)",
                });
            }
            std::optional<std::string> status;
            if (arguments.contains("status") && arguments.at("status").is_string())
            {
                status = arguments.at("status").get<std::string>();
            }
            std::optional<std::string> note;
            if (arguments.contains("note") && arguments.at("note").is_string())
            {
                note = arguments.at("note").get<std::string>();
            }
            // v135: the kind and headline of THIS
            // call's note -- a plan or task note only, and only with a note.
            std::optional<std::string> note_kind;
            std::optional<std::string> note_title;
            for (const auto& [key, slot] : {std::pair{"noteKind", &note_kind}, std::pair{"noteTitle", &note_title}})
            {
                if (!arguments.contains(key))
                {
                    continue;
                }
                if (!arguments.at(key).is_string())
                {
                    return std::unexpected(Error{.code = ErrorCode::InvalidParams, .message = std::string("work: `") + key + "` is a string"});
                }
                if (**kind != "plan" && **kind != "task")
                {
                    return std::unexpected(Error{.code = ErrorCode::InvalidParams,
                        .message = std::string("work: `") + key + "` types a plan or task note -- `" + *id + "` is a " + **kind});
                }
                if (!note || note->empty())
                {
                    return std::unexpected(Error{.code = ErrorCode::InvalidParams,
                        .message = std::string("work: `") + key + "` describes a note -- pass `note` with it"});
                }
                *slot = arguments.at(key).get<std::string>();
            }
            if (auto typed = Storage::validate_note_type(note_kind, note_title); !typed)
            {
                return std::unexpected(Error{.code = ErrorCode::InvalidParams, .message = "work: " + typed.error().message});
            }
            // The content-edit fields, shared vocabulary across
            // plan/task/question — which ones apply is validated per kind
            // below (a plan has no `body`, a task/question has no
            // `summary`/`docPath`).
            std::optional<std::string> title_arg;
            if (arguments.contains("title") && arguments.at("title").is_string())
            {
                title_arg = arguments.at("title").get<std::string>();
            }
            std::optional<std::string> summary_arg;
            if (arguments.contains("summary") && arguments.at("summary").is_string())
            {
                summary_arg = arguments.at("summary").get<std::string>();
            }
            std::optional<std::string> doc_path_arg;
            if (arguments.contains("docPath") && arguments.at("docPath").is_string())
            {
                doc_path_arg = arguments.at("docPath").get<std::string>();
            }
            std::optional<std::string> body_arg;
            if (arguments.contains("body") && arguments.at("body").is_string())
            {
                body_arg = arguments.at("body").get<std::string>();
            }
            const std::optional<std::int64_t> principal_id =
                context.principal ? std::optional<std::int64_t>(context.principal->principal_id) : std::nullopt;

            // `tier` re-tiers an open question (Maintainer); it means nothing on any other kind.
            std::optional<int> tier_arg;
            if (arguments.contains("tier"))
            {
                if (**kind != "question")
                {
                    return std::unexpected(Error{.code = ErrorCode::InvalidParams,
                        .message = "work: `tier` applies to a question only -- `" + *id + "` is a " + **kind});
                }
                auto parsed_tier = parse_tier_value(arguments.at("tier"));
                if (!parsed_tier)
                {
                    return std::unexpected(std::move(parsed_tier).error());
                }
                tier_arg = *parsed_tier;
            }

            if (**kind == "task")
            {
                if (arguments.contains("supersededBy"))
                {
                    return std::unexpected(Error{
                        .code = ErrorCode::InvalidParams,
                        .message = "work: `" + *id + "` is a task — supersession is a plan concept (a replaced task is 'cancelled' with a note)",
                    });
                }
                if (summary_arg || doc_path_arg)
                {
                    return std::unexpected(Error{
                        .code = ErrorCode::InvalidParams,
                        .message = "work: `" + *id + "` is a task — tasks have `title`/`body`, not `summary`/`docPath` (those are plan fields)",
                    });
                }
                if (title_arg || body_arg)
                {
                    if (auto authorized = authorize_content_edit(deps, "task", *id, context); !authorized)
                    {
                        return std::unexpected(std::move(authorized).error());
                    }
                }
                // A "done" reaching this call site raw (no mechanical
                // check) would let an Implementer self-close its own task, and a
                // Verifier close one without its own report ever having
                // passed the mergedTip/gateLog check (ToolsOrchestrator.cpp's
                // handle_orchestrator_report_action / ApiRoutes.cpp's POST
                // /internal/session-reports). Resolved here, on this call's OWN thread,
                // BEFORE the write_queue job a few lines down — same
                // "identity resolved outside any writer job" discipline
                // the report path follows (a writer job
                // must never touch AgentSessionRegistry; this is a plain
                // Storage read, not a registry one, but the underlying
                // rule — resolve who's calling before you're on the
                // writer thread — is the same).
                //
                // This used to be a DENY-list
                // (refuse the literal "Implementer", gate the literal
                // "Verifier", let every other role through) — so a "Senior
                // Implementer" profile, the empty ad-hoc role, or any future
                // profile could self-close its own task. Now deny-by-default
                // via RoleCapabilities.hpp's one grant table:
                // kRoleCapCloseTask (Overseer/Chief) closes outright,
                // kRoleCapCloseTaskAfterGate (Verifier) closes only once its
                // own report passed the report gate, and EVERY other role —
                // including a session id with no agent_session row
                // (identity unresolvable) — gets the same refusal. A caller
                // with no own_agent_session_id at all is the operator/root
                // process, not a spawned agent, and stays unrestricted
                // exactly as before.
                // The capability comes from the
                // caller's own immutable launch binding (session_authority),
                // keyed on its policy and harness family -- a Codex variant
                // of the verifier policy holds neither close bit, and an
                // unresolvable binding holds nothing.
                if (status && *status == "done" && deps.own_agent_session_id)
                {
                    auto caller_session = Storage::get_agent_session(deps.db, *deps.own_agent_session_id);
                    if (!caller_session)
                    {
                        return std::unexpected(make_internal_error(caller_session.error().message));
                    }
                    const std::string caller_role = *caller_session ? (*caller_session)->role : std::string{};
                    SessionAuthority caller_authority;
                    if (caller_session->has_value())
                    {
                        auto resolved = session_authority(deps.db, **caller_session);
                        if (!resolved)
                        {
                            return std::unexpected(make_internal_error(resolved.error().message));
                        }
                        caller_authority = std::move(*resolved);
                    }
                    if (caller_authority.has_gate(kRoleCapCloseTask))
                    {
                        // Overseer/Chief — allowed, no evidence required.
                    }
                    else if (caller_authority.has_gate(kRoleCapCloseTaskAfterGate))
                    {
                        auto own_latest_report = Storage::get_latest_session_report(deps.db, *deps.own_agent_session_id);
                        if (!own_latest_report)
                        {
                            return std::unexpected(make_internal_error(own_latest_report.error().message));
                        }
                        const bool gate_passed = own_latest_report->has_value() && (*own_latest_report)->outcome == "done" &&
                            !(*own_latest_report)->merged_tip.empty();
                        if (!gate_passed)
                        {
                            return std::unexpected(Error{
                                .code = ErrorCode::InvalidParams,
                                .message = "work: " + caller_role +
                                    " cannot close a task without an orchestrator(report, outcome=\"done\") "
                                    "that already passed the mergedTip/gateLog check (REPORT-GATE) — report first",
                            });
                        }
                    }
                    else
                    {
                        const std::string role_label = !*caller_session ? std::string("<unknown session>")
                            : caller_role.empty()                        ? std::string("<none>")
                                                                         : caller_role;
                        return std::unexpected(Error{
                            .code = ErrorCode::InvalidParams,
                            .message = "work: role \"" + role_label +
                                "\" cannot close a task; report to your lead — status=\"done\" is reserved for " +
                                describe_task_closers() + " (REPORT-GATE-3)" +
                                (caller_authority.resolved() ? " -- this session is bound to " + caller_authority.describe()
                                    : caller_authority.unresolved() ? " -- " + caller_authority.reason
                                                                    : std::string()),
                        });
                    }
                }
                // self-
                // close, a DIFFERENT axis from the report-gate role check
                // just above (that one gates by ROLE — Implementer never,
                // Verifier only post-report — regardless of which task the
                // closing session was ever spawned for). Self-close asks
                // "did THIS task itself spawn the session now closing it"
                // (or worked in it — the same task—session work_link
                // precedent link_questions_raised_by's own header comment
                // cites: the `spawned` write and the `worked_in` write both
                // land owner=task/target=session): an Implementer or Verifier whose
                // OWN origin points at this exact task, closing it with no
                // one else ever looking — the "no check of WHO closes"
                // gap. Independent of role: an
                // Overseer/Chief spawned FOR this specific task (unusual,
                // but the mechanism doesn't special-case role) would count
                // too. Resolved on this call's own thread, before the
                // write_queue job below — same "identity resolved outside
                // any writer job" discipline the block above already
                // follows (a plain Storage read, not a registry one).
                bool self_close = false;
                if (status && *status == "done" && deps.own_agent_session_id)
                {
                    auto task_before_close = Storage::get_task(deps.db, *id);
                    if (!task_before_close)
                    {
                        return std::unexpected(make_internal_error(task_before_close.error().message));
                    }
                    if (*task_before_close)
                    {
                        for (const auto& link : (*task_before_close)->links)
                        {
                            if (link.target_kind == "session" && link.target_id == *deps.own_agent_session_id &&
                                (link.relation == "spawned" || link.relation == "worked_in"))
                            {
                                self_close = true;
                                break;
                            }
                        }
                        if (self_close)
                        {
                            auto refuse_setting = Storage::refuse_self_close_tasks_enabled(deps.db, (*task_before_close)->workspace_id);
                            if (!refuse_setting)
                            {
                                return std::unexpected(make_internal_error(refuse_setting.error().message));
                            }
                            if (*refuse_setting)
                            {
                                return std::unexpected(Error{
                                    .code = ErrorCode::InvalidParams,
                                    .message = "work: this workspace refuses self-close of tasks — `" + *id +
                                               "` was spawned/worked in by your own session; report to your lead instead of closing it",
                                });
                            }
                        }
                    }
                }
                Storage::TaskUpdate update{
                    .status = status,
                    .note = note,
                    .priority = std::nullopt,
                    .links = std::move(*links),
                    .goal_id = std::nullopt,
                    .title = title_arg,
                    .body = body_arg,
                    .edited_by = principal_id};
                update.note_kind = note_kind;
                update.note_title = note_title;
                // F-B3a: applied by update_task inside its own transaction,
                // ahead of the blocked rule and of `links` (TaskUpdate::unlinks).
                const nlohmann::json unlinked = links_json(*unlinks);
                update.unlinks = std::move(*unlinks);
                if (arguments.contains("priority") && arguments.at("priority").is_string())
                {
                    auto priority = parse_priority(arguments.at("priority").get<std::string>());
                    if (!priority)
                    {
                        return std::unexpected(std::move(priority).error());
                    }
                    update.priority = *priority;
                }
                // `goal` overrides (validated in storage); the
                // EMPTY string unbinds — falls back to the plan's own
                // goal_id again, live. Same convention as the plan branch.
                if (arguments.contains("goal") && arguments.at("goal").is_string())
                {
                    update.goal_id = arguments.at("goal").get<std::string>();
                }
                // `stage` overrides one tier down, same
                // nullopt/empty/non-empty convention — validated in
                // storage against this task's own resolved goal.
                if (arguments.contains("stage") && arguments.at("stage").is_string())
                {
                    update.stage_id = arguments.at("stage").get<std::string>();
                }
                // Plan reassignment: the same top-level `plan` argument
                // used elsewhere (create/add/ask/list) as a SCOPING
                // param, reused here as a task-update FIELD — the two
                // roles never collide because this branch is reached only
                // when `id` already resolved to a task via
                // resolve_work_id, so `plan` can only mean "what to set
                // this task's plan membership to." Empty string detaches
                // (a standalone loose task); non-empty reassigns,
                // validated in storage to name a real plan — same
                // goal_id-override convention one column over.
                if (arguments.contains("plan") && arguments.at("plan").is_string())
                {
                    auto plan_field = arguments.at("plan").get<std::string>();
                    if (plan_field.empty())
                    {
                        update.plan_id = plan_field; // empty = detach, resolve_plan_argument has nothing to look up
                    }
                    else
                    {
                        auto resolved_plan = resolve_plan_argument(deps, plan_field);
                        if (!resolved_plan)
                        {
                            return std::unexpected(std::move(resolved_plan).error());
                        }
                        update.plan_id = std::move(*resolved_plan);
                    }
                }
                // update_task is
                // an RW-hybrid that needs care (a prior TOCTOU fix) — the whole call runs as ONE submit() job,
                // identical to a direct call today.
                //
                // A genuine
                // cross-connection BUSY on the writer thread can turn into a
                // dispatch_mutex_ long-hold here, same mechanism as the
                // drain paths above, just via a tool handler instead of the
                // background/SSE ticks. Same safe-minimum fix: release
                // dispatch_mutex_ around JUST the wait.
                // Validate preferredVariant BEFORE update_task applies
                // anything: a refused key must leave sibling fields (status,
                // note, ...) unapplied too, not half-applied.
                const bool sets_preferred_variant =
                    arguments.contains("preferredVariant") && arguments.at("preferredVariant").is_string();
                if (sets_preferred_variant)
                {
                    const std::string preferred = arguments.at("preferredVariant").get<std::string>();
                    std::expected<bool, Error> checked;
                    {
                        UnlockForSlowIo unlocked(deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms);
                        checked = deps.write_queue
                                      .submit([&](Storage::Database& db) { return Storage::check_task_preferred_variant(db, *id, preferred); })
                                      .get();
                    }
                    if (!checked)
                    {
                        return std::unexpected(Error{.code = ErrorCode::InvalidParams, .message = "work: " + checked.error().message});
                    }
                }
                // update_task refuses an update with no field of its own
                // ("nothing to update"); a preferredVariant-only call has
                // none, so it skips update_task and goes straight to the setter.
                const bool task_fields_empty = !update.status && !update.note && !update.priority && update.links.empty() &&
                                               update.unlinks.empty() && !update.goal_id && !update.stage_id && !update.title &&
                                               !update.body && !update.plan_id;
                std::expected<void, Error> update_task_result;
                if (!(sets_preferred_variant && task_fields_empty))
                {
                    UnlockForSlowIo unlocked(deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms);
                    update_task_result =
                        deps.write_queue.submit([&](Storage::Database& db) { return Storage::update_task(db, *id, update); }).get();
                }
                if (auto& r = update_task_result; !r)
                {
                    return std::unexpected(Error{.code = ErrorCode::InvalidParams, .message = "work: " + r.error().message});
                }
                // The task's preferred
                // execution variant key ("codex"; "" clears). It only NARROWS a
                // policy-key launch originating from this task (never picks
                // a policy, never enables a variant); an explicit launch
                // `variant` -- human direction relayed by the lead -- wins.
                if (sets_preferred_variant)
                {
                    const std::string preferred = arguments.at("preferredVariant").get<std::string>();
                    std::expected<bool, Error> set_preference;
                    {
                        UnlockForSlowIo unlocked(deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms);
                        set_preference = deps.write_queue
                                             .submit([&](Storage::Database& db) {
                                                 return Storage::set_task_preferred_variant(db, *id, preferred, principal_id);
                                             })
                                             .get();
                    }
                    if (!set_preference)
                    {
                        return std::unexpected(Error{.code = ErrorCode::InvalidParams, .message = "work: " + set_preference.error().message});
                    }
                }

                // "always record a closed_by work_link": every "done" close gets one, self-close or
                // not — `work get`'s closedBySessionId (task_json below)
                // reads it straight back, and it's the ONLY signal that
                // distinguishes a self-close from a lead's close once the
                // closing session has long since exited (task.links
                // already carries any `spawned`/`worked_in` row from
                // BEFORE the close; this adds the row that says WHO
                // actually flipped the switch). Same best-effort tier as
                // link_questions_raised_by/embed_new_work above — a
                // link-write failure must never fail the close itself,
                // and the same "no forged attribution" rule applies: no
                // deps.own_agent_session_id, no link, exactly like that
                // function's own guard.
                if (status && *status == "done" && deps.own_agent_session_id)
                {
                    UnlockForSlowIo unlocked(deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms);
                    auto linked = deps.write_queue
                                      .submit([&](Storage::Database& db) {
                                          return Storage::add_work_links(
                                              db, "task", *id,
                                              {Storage::WorkLink{
                                                  .target_kind = "session", .target_id = *deps.own_agent_session_id, .relation = "closed_by"}});
                                      })
                                      .get();
                    if (!linked)
                    {
                        std::cerr << "Kaarne: closed_by link write failed (" << linked.error().message
                                   << "); the task close is unaffected" << std::endl;
                    }
                }

                // Auto-promote draft plans to active: a task closing done on a
                // still-draft plan, once that plan's own blocking
                // questions are all answered, is exactly the "real work
                // has started" signal this keys off
                // of — the same query shape as update_plan's own
                // done-close refusal proves "zero open
                // questions." Best-effort, never fails the task close
                // itself — same standing rule the goal-reached/
                // plan-shipped auto-decision blocks above already
                // follow for this class of side effect.
                std::optional<std::string> promoted_plan_id;
                if (status && *status == "done")
                {
                    const auto try_promote = [&]() -> std::expected<void, Error> {
                        auto task = Storage::get_task(deps.db, *id);
                        if (!task)
                        {
                            return std::unexpected(task.error());
                        }
                        if (!*task || (*task)->plan_id.empty())
                        {
                            return {}; // parentless todo — nothing to promote
                        }
                        auto plan = Storage::get_plan(deps.db, (*task)->plan_id);
                        if (!plan)
                        {
                            return std::unexpected(plan.error());
                        }
                        if (!*plan || (*plan)->plan.status != "draft")
                        {
                            return {};
                        }
                        auto has_open = Storage::plan_has_open_questions(deps.db, (*plan)->plan.plan_id);
                        if (!has_open)
                        {
                            return std::unexpected(has_open.error());
                        }
                        if (*has_open)
                        {
                            return {}; // real blockers remain — stays draft
                        }
                        // update_plan
                        // is a plain W site (already Transaction::begin-wrapped
                        // internally) — wrap the one call in a single submit()
                        // job. The reads above (get_plan/plan_has_open_questions)
                        // stay outside — they are this handler's own business-
                        // logic composition, not part of update_plan's own
                        // RW-hybrid surface (it isn't one).
                        //
                        // The result is needed (gates the rest of this
                        // best-effort promotion) — release dispatch_mutex_
                        // around JUST the wait.
                        {
                            std::expected<void, Error> r;
                            {
                                UnlockForSlowIo unlocked(deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms);
                                r = deps.write_queue
                                        .submit([&](Storage::Database& db) {
                                            return Storage::update_plan(
                                                db, (*plan)->plan.plan_id,
                                                Storage::PlanUpdate{.status = std::string("active"), .edited_by = principal_id});
                                        })
                                        .get();
                            }
                            if (!r)
                            {
                                return std::unexpected(r.error());
                            }
                        }
                        // Disclose via a low-importance fact memory
                        // rather than a silent status flip, matching this
                        // codebase's own standing convention for
                        // automatic state changes.
                        Storage::MemoryProvenance provenance;
                        provenance.workspace_id = (*plan)->plan.workspace_id;
                        provenance.repo_id = (*plan)->plan.repo_id;
                        if (context.principal)
                        {
                            provenance.author_id = context.principal->principal_id;
                        }
                        // Routed
                        // through the WriteQueue — mechanical shape
                        // change, same behavior. `title` materialized into
                        // a named local first so the lambda's by-reference
                        // capture binds a real, named lifetime rather than
                        // the string-concatenation call-argument temporary.
                        const std::string title = "Plan auto-activated: " + (*plan)->plan.title;
                        // The result is needed (fails try_promote on
                        // error) — release dispatch_mutex_ around JUST the
                        // wait.
                        std::expected<Storage::RememberResult, Error> remembered;
                        {
                            UnlockForSlowIo unlocked(deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms);
                            remembered = deps.write_queue
                                             .submit([&title, &provenance](Storage::Database& db) {
                                                 return Storage::remember(
                                                     db, "fact", "", title, "its blocking questions are answered and work has started",
                                                     "work", {}, std::nullopt, provenance, /*importance=*/0);
                                             })
                                             .get();
                        }
                        if (!remembered)
                        {
                            return std::unexpected(remembered.error());
                        }
                        promoted_plan_id = (*plan)->plan.plan_id;
                        return {};
                    };
                    if (auto tried = try_promote(); !tried)
                    {
                        std::cerr << "Kaarne: auto-promote draft plan failed (" << tried.error().message
                                   << "); the task close is unaffected" << std::endl;
                    }
                }

                nlohmann::json structured{{"taskId", *id}, {"kind", "task"}};
                std::string text = "task " + *id + " updated" + (status ? " → " + *status : "");
                if (status && *status == "done")
                {
                    structured["selfClosed"] = self_close;
                    if (self_close)
                    {
                        text += " (self-closed)";
                    }
                }
                if (promoted_plan_id)
                {
                    structured["promotedPlanId"] = *promoted_plan_id;
                    text += " (plan " + *promoted_plan_id + " auto-promoted to active)";
                }
                // F-B3a: what this call removed (the update is all-or-nothing,
                // so every `unlink` entry is gone once we are here).
                if (!unlinked.empty())
                {
                    structured["unlinked"] = unlinked;
                    text += " (" + std::to_string(unlinked.size()) + " waits_on link" + (unlinked.size() == 1 ? "" : "s") + " removed)";
                }
                text += "\n";
                return tool_result(std::move(text), std::move(structured));
            }

            // A question's status update is retraction only.
            // Ruling goes through action="answer" (a different role gate
            // — Maintainer) so the auto-decision machinery can't be
            // sidestepped. title/body content edits ride here too
            // — an orthogonal axis from the status transition (correcting
            // the question's own wording vs. ruling/retracting it).
            if (**kind == "question")
            {
                if (status && *status == "answered")
                {
                    return std::unexpected(Error{
                        .code = ErrorCode::InvalidParams,
                        .message = "work: answering goes through action=\"answer\" (Maintainer) — it writes the ruling's decision memory; update can only withdraw",
                    });
                }
                if (status && *status != "withdrawn")
                {
                    return std::unexpected(Error{
                        .code = ErrorCode::InvalidParams,
                        .message = "work: `" + *id + "` is a question — the only status update is \"withdrawn\" (with a note); answering is action=\"answer\"",
                    });
                }
                if (summary_arg || doc_path_arg)
                {
                    return std::unexpected(Error{
                        .code = ErrorCode::InvalidParams,
                        .message = "work: `" + *id + "` is a question — questions have `title`/`body`, not `summary`/`docPath` (those are plan fields)",
                    });
                }
                if (status && *status == "withdrawn")
                {
                    if (!note || note->empty())
                    {
                        return std::unexpected(Error{
                            .code = ErrorCode::InvalidParams,
                            .message = "work: withdrawing a question requires a `note` — retractions need reasons (the blocked-needs-a-note discipline)",
                        });
                    }
                    // withdraw_question
                    // is an RW-hybrid — wrap the one call in a
                    // single submit() job.
                    //
                    // The result is needed for the response — release
                    // dispatch_mutex_ around JUST the wait.
                    std::expected<void, Error> r;
                    {
                        UnlockForSlowIo unlocked(deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms);
                        r = deps.write_queue.submit([&](Storage::Database& db) { return Storage::withdraw_question(db, *id, *note, principal_id); })
                                .get();
                    }
                    if (!r)
                    {
                        return std::unexpected(Error{.code = ErrorCode::InvalidParams, .message = "work: " + r.error().message});
                    }
                    return tool_result(
                        "question " + *id + " withdrawn\n", nlohmann::json{{"questionId", *id}, {"kind", "question"}});
                }
                std::string retier_text;
                nlohmann::json retier_structured = nlohmann::json::object();
                if (tier_arg)
                {
                    // A human may re-tier, up or down. The old tier and
                    // ruling node land in the question's edit trail; the new ruling node comes from the
                    // governing chart (the user when none, at tier 3, or when no node's rules cover it).
                    if (auto authorized = authorize_content_edit(deps, "question", *id, context); !authorized)
                    {
                        return std::unexpected(std::move(authorized).error());
                    }
                    auto retiered = retier_question(deps, *id, *tier_arg, principal_id);
                    if (!retiered)
                    {
                        return std::unexpected(std::move(retiered).error());
                    }
                    const std::string& node = retiered->ruled_by_node;
                    retier_text = "question " + *id + " re-tiered to tier " + std::to_string(*tier_arg) + ", ruled by " + ruled_by_text(node) + "\n";
                    retier_structured = nlohmann::json{{"tier", *tier_arg}, {"tierSource", "human"}, {"ruledBy", ruled_by_text(node)}};
                }
                // `plan` moves the question onto a plan (id or
                // ordinal) or, as "", makes it loose -- the same meaning it has for a task, in EVERY status.
                // Only the container changes: no tier recompute, no re-routing, no notice (an open question
                // keeps its tier and ruling node; the target plan's chart governs only questions asked later).
                const bool plan_arg_given = arguments.contains("plan") && arguments.at("plan").is_string();
                if (!title_arg && !body_arg && !plan_arg_given)
                {
                    if (tier_arg)
                    {
                        retier_structured["questionId"] = *id;
                        retier_structured["kind"] = "question";
                        return tool_result(std::move(retier_text), std::move(retier_structured));
                    }
                    return std::unexpected(Error{
                        .code = ErrorCode::InvalidParams,
                        .message = "work: `" + *id + "` is a question — pass `title`/`body` to edit its text, `plan` to move it onto a plan (\"\" = loose), `tier` to re-tier it, or status \"withdrawn\" (with a note) to retract it",
                    });
                }
                if (auto authorized = authorize_content_edit(deps, "question", *id, context); !authorized)
                {
                    return std::unexpected(std::move(authorized).error());
                }
                std::optional<std::string> moved_to_plan;
                if (plan_arg_given)
                {
                    auto plan_field = arguments.at("plan").get<std::string>();
                    if (plan_field.empty())
                    {
                        moved_to_plan = std::string();
                    }
                    else
                    {
                        auto resolved_plan = resolve_plan_argument(deps, plan_field);
                        if (!resolved_plan)
                        {
                            return std::unexpected(std::move(resolved_plan).error());
                        }
                        moved_to_plan = std::move(*resolved_plan);
                    }
                }
                Storage::QuestionContentUpdate content_update{
                    .title = title_arg, .body = body_arg, .edited_by = principal_id, .plan_id = moved_to_plan};
                // update_question_content
                // is a plain W site (already Transaction::begin-wrapped
                // internally) — wrap the one call in a single submit() job.
                //
                // The result is needed for the response — release dispatch_mutex_
                // around JUST the wait.
                std::expected<void, Error> r;
                {
                    UnlockForSlowIo unlocked(deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms);
                    r = deps.write_queue.submit([&](Storage::Database& db) { return Storage::update_question_content(db, *id, content_update); }).get();
                }
                if (!r)
                {
                    return std::unexpected(Error{.code = ErrorCode::InvalidParams, .message = "work: " + r.error().message});
                }
                nlohmann::json updated{{"questionId", *id}, {"kind", "question"}};
                std::string updated_text = "question " + *id + " updated";
                if (moved_to_plan)
                {
                    updated["planId"] = *moved_to_plan;
                    updated_text += moved_to_plan->empty() ? " (now loose)" : " (moved to plan " + *moved_to_plan + ")";
                }
                return tool_result(updated_text + "\n", std::move(updated));
            }

            // Goal transitions. `reached` fires the auto-decision machinery
            // at CRITICAL importance (a milestone crossing outranks a
            // plan shipping) — but goals carry no work_links in v1 (the
            // tier test), so the decision stands alone, unlinked.
            if (**kind == "goal")
            {
                Storage::GoalUpdate update{.status = status, .ordinal = std::nullopt, .note = note};
                if (arguments.contains("ordinal") && arguments.at("ordinal").is_number_integer())
                {
                    update.ordinal = arguments.at("ordinal").get<std::int64_t>();
                }
                // The release fields.
                // `tag` / `releaseNote`: absent = untouched, "" = cleared.
                // status "frozen" (and current-from-frozen with a `note`) is
                // the existing `status` argument -- its refusals ride back
                // verbatim. A reached attempt carries the primary tip the
                // computed release rows are judged against; an unresolved
                // tip is soft (the tip gates read 'unknown'), and its reason
                // is appended to a refusal below.
                if (arguments.contains("tag") && arguments.at("tag").is_string())
                {
                    update.tag = arguments.at("tag").get<std::string>();
                }
                if (arguments.contains("releaseNote") && arguments.at("releaseNote").is_string())
                {
                    update.release_note = arguments.at("releaseNote").get<std::string>();
                }
                update.edited_by = principal_id;
                ReleaseTip release_tip;
                if (status && *status == "reached")
                {
                    auto goal_workspace = work_entity_workspace_id(deps.db, "goal", *id);
                    if (!goal_workspace)
                    {
                        return std::unexpected(std::move(goal_workspace).error());
                    }
                    release_tip = resolve_release_tip(deps, *goal_workspace);
                    update.tip_sha = release_tip.sha;
                }
                // update_goal is
                // a plain W site (already Transaction::begin-wrapped
                // internally) — wrap the one call in a single submit() job.
                //
                // The result is needed for the response — release dispatch_mutex_
                // around JUST the wait.
                std::expected<void, Error> r;
                {
                    UnlockForSlowIo unlocked(deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms);
                    r = deps.write_queue.submit([&](Storage::Database& db) { return Storage::update_goal(db, *id, update); }).get();
                }
                if (!r)
                {
                    std::string message = "work: " + r.error().message;
                    if (status && *status == "reached" && release_tip.sha.empty() && !release_tip.note.empty())
                    {
                        message += " [release tip unresolved: " + release_tip.note + "]";
                    }
                    return std::unexpected(Error{.code = ErrorCode::InvalidParams, .message = std::move(message)});
                }

                std::optional<std::string> decision_memory_id;
                if (status && *status == "reached")
                {
                    const auto write_decision = [&]() -> std::expected<std::string, Error> {
                        // Prepared+bound in
                        // WorkStore. Read into a local and the
                        // statement finalized at the end of this block, so no
                        // stepped cursor (and its WAL read snapshot) on deps.db
                        // survives into the remember() and embed_memories() below.
                        std::int64_t workspace_id = 0;
                        {
                            auto scope_stmt = Storage::prepare_goal_workspace_query(deps.db, *id);
                            if (!scope_stmt)
                            {
                                return std::unexpected(scope_stmt.error());
                            }
                            auto scope_row = scope_stmt->step();
                            if (!scope_row)
                            {
                                return std::unexpected(scope_row.error());
                            }
                            workspace_id = scope_stmt->column_int64(0);
                        }
                        Storage::MemoryProvenance provenance;
                        provenance.workspace_id = workspace_id;
                        if (context.principal)
                        {
                            provenance.author_id = context.principal->principal_id;
                        }
                        auto goals = Storage::list_goals(deps.db, workspace_id);
                        if (!goals)
                        {
                            return std::unexpected(goals.error());
                        }
                        const Storage::GoalOverview* goal = nullptr;
                        for (const auto& g : *goals)
                        {
                            if (g.goal_id == *id)
                            {
                                goal = &g;
                                break;
                            }
                        }
                        if (goal == nullptr)
                        {
                            return std::unexpected(Error{.code = 0, .message = "goal vanished mid-update"});
                        }
                        // v101: the same body plus the tag, the released sha
                        // and the release note (WorkStore builds it).
                        std::string body = Storage::goal_reached_decision_body(*goal);
                        // Routed
                        // through the WriteQueue — mechanical shape
                        // change, same behavior. `title` materialized into
                        // a named local first, same reasoning as the other
                        // Storage::remember call sites in this file.
                        const std::string title = "Goal reached: " + goal->title;
                        // The result is needed (memory_id feeds the
                        // response's decisionMemoryId, and gates embed_
                        // memories below) — release dispatch_mutex_ around
                        // JUST the wait.
                        std::expected<Storage::RememberResult, Error> remembered;
                        {
                            UnlockForSlowIo unlocked(deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms);
                            remembered = deps.write_queue
                                             .submit([&title, &body, &provenance](Storage::Database& db) {
                                                 return Storage::remember(
                                                     db, "decision", "", title, body, "work", {}, std::nullopt, provenance,
                                                     /*importance=*/3);
                                             })
                                             .get();
                        }
                        if (!remembered)
                        {
                            return std::unexpected(remembered.error());
                        }
                        if (deps.provider != nullptr)
                        {
                            if (auto embedded = Storage::embed_memories(
                                    deps.db, *deps.provider, "code", 32, std::string_view(remembered->memory_id), deps.pool,
                                    /*high_priority=*/true, &deps.write_queue);
                                !embedded)
                            {
                                std::cerr << "Kaarne: embedding goal-reach decision failed (" << embedded.error().message << ")"
                                           << std::endl;
                            }
                        }
                        return remembered->memory_id;
                    };
                    if (auto written = write_decision(); written)
                    {
                        decision_memory_id = *written;
                    }
                    else
                    {
                        std::cerr << "Kaarne: goal-reach decision write failed (" << written.error().message
                                   << "); the goal is reached either way" << std::endl;
                    }
                }

                nlohmann::json structured{{"goalId", *id}, {"kind", "goal"}};
                std::string text = "goal " + *id + " updated" + (status ? " → " + *status : "") + "\n";
                if (decision_memory_id)
                {
                    structured["decisionMemoryId"] = *decision_memory_id;
                    text += "decision memory `" + *decision_memory_id + "` written at critical importance (a milestone crossing)\n";
                }
                return tool_result(std::move(text), std::move(structured));
            }

            // A stage's `title` can be corrected
            // (Maintainer-gated like every content edit).
            // A stage also takes `status`
            // open|passed -- planned->open, open->passed (every stage gate
            // passing + a Maintainer approval), passed->open (needs a
            // `note`) -- and the transition's refusal text (stage order, the
            // red-gate list, the missing approval) is the store's, passed through
            // verbatim. The transition stays at the Contributor floor: the
            // approval REVIEW carries the Maintainer weight.
            // A stage also takes `body` -- its scope
            // text (markdown; "" clears it), Maintainer-gated like the
            // title. A stage
            // also takes `ordinal` -- an integer, or JSON null = a lane --
            // passed to GoalStageUpdate; the store's refusal (planned only,
            // "stage N is taken by ... use reorder") is returned as-is.
            // Maintainer-gated like the title.
            if (**kind == "stage")
            {
                if (summary_arg || doc_path_arg)
                {
                    return std::unexpected(Error{
                        .code = ErrorCode::InvalidParams,
                        .message = "work: `" + *id + "` is a goal stage — it takes `status` (open|passed; reopening a passed stage needs a "
                                   "`note`), `title`, `body` (its scope text) and `ordinal` (an integer, or null for a lane)",
                    });
                }
                std::optional<std::optional<std::int64_t>> ordinal_arg;
                if (arguments.contains("ordinal"))
                {
                    const auto& ordinal_value = arguments.at("ordinal");
                    if (ordinal_value.is_null())
                    {
                        ordinal_arg = std::optional<std::int64_t>{}; // a lane
                    }
                    else if (ordinal_value.is_number_integer())
                    {
                        ordinal_arg = std::optional<std::int64_t>{ordinal_value.get<std::int64_t>()};
                    }
                    else
                    {
                        return std::unexpected(Error{
                            .code = ErrorCode::InvalidParams,
                            .message = "work: `" + *id + "` is a goal stage — `ordinal` is an integer (or null to make it a lane)",
                        });
                    }
                }
                if (!status && !title_arg && !body_arg && !note && !ordinal_arg)
                {
                    return std::unexpected(Error{
                        .code = ErrorCode::InvalidParams,
                        .message = "work: `" + *id + "` is a goal stage — pass `status` (open|passed) and/or `title` / `body` (its scope text) / "
                                   "`ordinal` (an integer, or null for a lane)",
                    });
                }
                if (title_arg || body_arg || ordinal_arg)
                {
                    if (auto authorized = authorize_content_edit(deps, "stage", *id, context); !authorized)
                    {
                        return std::unexpected(std::move(authorized).error());
                    }
                }
                const Storage::GoalStageUpdate stage_update{
                    .title = title_arg, .body = body_arg, .status = status, .note = note, .ordinal = ordinal_arg, .edited_by = principal_id};
                // update_goal_stage
                // is an RW-hybrid — wrap the one call in a
                // single submit() job.
                //
                // The result is needed for the response — release dispatch_mutex_
                // around JUST the wait.
                std::expected<bool, Error> r;
                {
                    UnlockForSlowIo unlocked(deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms);
                    r = deps.write_queue.submit([&](Storage::Database& db) { return Storage::update_goal_stage(db, *id, stage_update); }).get();
                }
                if (!r)
                {
                    return std::unexpected(Error{.code = ErrorCode::InvalidParams, .message = "work: " + r.error().message});
                }
                if (!*r)
                {
                    return std::unexpected(Error{.code = ErrorCode::InvalidParams, .message = "work: no goal stage with id `" + *id + "`"});
                }
                return tool_result(
                    "stage " + *id + " updated" + (status ? " → " + *status : "") + "\n",
                    nlohmann::json{{"stageId", *id}, {"kind", "stage"}});
            }

            // A plan accepts `note`: a refusal
            // ("plans carry no note column") would make sense for
            // REASONING (still `summary`/`docPath`'s job, pointing at the
            // vault), but it would also block the one-line status note a Chief
            // writes at a boundary, with nowhere else for it to
            // land short of a task. A note becomes a work_edit_history
            // row (Storage::PlanUpdate::note's own comment) — same
            // Contributor floor as a status update, no Maintainer gate
            // (matching a task's own `note`, which was never gated either).
            if (note && note->empty())
            {
                return std::unexpected(Error{
                    .code = ErrorCode::InvalidParams,
                    .message = "work: `" + *id + "` — an empty `note` says nothing; pass real text or omit the argument",
                });
            }
            if (body_arg)
            {
                return std::unexpected(Error{
                    .code = ErrorCode::InvalidParams,
                    .message = "work: `" + *id + "` is a plan — plans have `title`/`summary`/`docPath`, not `body` (that's a task/question field)",
                });
            }
            if (title_arg || summary_arg || doc_path_arg)
            {
                if (auto authorized = authorize_content_edit(deps, "plan", *id, context); !authorized)
                {
                    return std::unexpected(std::move(authorized).error());
                }
            }
            std::optional<std::string> superseded_by;
            if (arguments.contains("supersededBy") && arguments.at("supersededBy").is_string())
            {
                superseded_by = arguments.at("supersededBy").get<std::string>();
            }
            Storage::PlanUpdate update{
                .status = status,
                .superseded_by = superseded_by,
                .links = std::move(*links),
                .goal_id = std::nullopt,
                .stage_id = std::nullopt,
                .importance = std::nullopt,
                .title = title_arg,
                .summary = summary_arg,
                .doc_path = doc_path_arg,
                .note = note,
                .note_kind = note_kind,
                .note_title = note_title,
                .edited_by = principal_id};
            // `goal` binds (validated in storage); the EMPTY
            // string unbinds (descope) — nullopt/absent leaves it alone.
            if (arguments.contains("goal") && arguments.at("goal").is_string())
            {
                update.goal_id = arguments.at("goal").get<std::string>();
            }
            // "Drop from goal": the reason recorded on THIS goal_id change's own
            // work_edit_history row — only meaningful alongside `goal`
            // above (Storage::update_plan ignores it otherwise, nothing
            // to attach it to). The dashboard's forced-reason modal
            // is the intended real caller; nothing stops an
            // agent from supplying one too.
            if (arguments.contains("goalReason") && arguments.at("goalReason").is_string())
            {
                update.goal_reason = arguments.at("goalReason").get<std::string>();
            }
            // `stage` binds this plan's own default stage
            // (validated in storage against the SAME goal); same
            // nullopt/empty/non-empty convention as `goal` above.
            if (arguments.contains("stage") && arguments.at("stage").is_string())
            {
                update.stage_id = arguments.at("stage").get<std::string>();
            }
            if (arguments.contains("importance") && arguments.at("importance").is_string())
            {
                auto importance = parse_priority(arguments.at("importance").get<std::string>());
                if (!importance)
                {
                    return std::unexpected(std::move(importance).error());
                }
                update.importance = *importance;
            }
            // update_plan is a
            // plain W site (already Transaction::begin-wrapped internally)
            // — wrap the one call in a single submit() job.
            //
            // The result is needed for the response — release dispatch_mutex_
            // around JUST the wait.
            std::expected<void, Error> r;
            {
                UnlockForSlowIo unlocked(deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms);
                r = deps.write_queue.submit([&](Storage::Database& db) { return Storage::update_plan(db, *id, update); }).get();
            }
            if (!r)
            {
                return std::unexpected(Error{.code = ErrorCode::InvalidParams, .message = "work: " + r.error().message});
            }

            // Closing a plan auto-writes a
            // `decision` memory at importance high, so digest's "recent
            // decisions" reflects shipped plans for free. Best-effort
            // after the close is durable — same rule as embedding. The
            // plan links to its decision (`produced`, a work_link
            // row) so provenance points both ways.
            std::optional<std::string> decision_memory_id;
            if (status && *status == "done")
            {
                const auto write_decision = [&]() -> std::expected<std::string, Error> {
                    auto detail = Storage::get_plan(deps.db, *id);
                    if (!detail)
                    {
                        return std::unexpected(detail.error());
                    }
                    if (!*detail)
                    {
                        return std::unexpected(Error{.code = 0, .message = "plan vanished mid-update"});
                    }
                    // Prepared+bound in
                    // WorkStore. Read into `provenance` and the
                    // statement finalized at the end of this block, so no
                    // stepped cursor (and its WAL read snapshot) on deps.db
                    // survives into the remember() and embed_memories() below.
                    Storage::MemoryProvenance provenance;
                    {
                        auto scope_stmt = Storage::prepare_plan_scope_query(deps.db, *id);
                        if (!scope_stmt)
                        {
                            return std::unexpected(scope_stmt.error());
                        }
                        auto scope_row = scope_stmt->step();
                        if (!scope_row)
                        {
                            return std::unexpected(scope_row.error());
                        }
                        provenance.workspace_id = scope_stmt->column_int64(0);
                        if (!scope_stmt->column_is_null(1))
                        {
                            provenance.repo_id = scope_stmt->column_int64(1);
                        }
                    }
                    if (context.principal)
                    {
                        provenance.author_id = context.principal->principal_id;
                    }

                    const auto& plan = (*detail)->plan;
                    std::string body = plan.summary;
                    if (plan.task_total > 0)
                    {
                        body += (body.empty() ? "" : "\n") + std::string("shipped ") + std::to_string(plan.task_done) + "/" +
                            std::to_string(plan.task_total) + " task(s)";
                    }
                    if (!plan.doc_path.empty())
                    {
                        body += (body.empty() ? "" : "\n") + std::string("doc: ") + plan.doc_path;
                    }
                    // Routed
                    // through the WriteQueue — mechanical shape change,
                    // same behavior. `title` materialized into a named
                    // local first, same reasoning as the other
                    // Storage::remember call sites in this file.
                    const std::string title = "Plan shipped: " + plan.title;
                    // The result is needed (memory_id feeds add_work_links
                    // right below, and the response's decisionMemoryId) —
                    // release dispatch_mutex_ around JUST the wait.
                    std::expected<Storage::RememberResult, Error> remembered;
                    {
                        UnlockForSlowIo unlocked(deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms);
                        remembered = deps.write_queue
                                         .submit([&title, &body, &provenance](Storage::Database& db) {
                                             return Storage::remember(db, "decision", "", title, body, "work", {}, std::nullopt, provenance,
                                                 /*importance=*/2);
                                         })
                                         .get();
                    }
                    if (!remembered)
                    {
                        return std::unexpected(remembered.error());
                    }
                    // add_work_links
                    // is an RW-hybrid — wrap the one call in a
                    // single submit() job.
                    //
                    // The result IS needed here, unlike
                    // link_questions_raised_by's own best-effort post()
                    // above in this file — a failed link here fails
                    // write_decision, which write_decision's own caller
                    // (below) reads to decide whether decisionMemoryId
                    // populates the response at all; converting this to
                    // post() would silently change that observable
                    // behavior (decisionMemoryId would always show up
                    // regardless of whether the link actually landed).
                    // Release dispatch_mutex_ around JUST the wait instead.
                    std::expected<void, Error> linked;
                    {
                        UnlockForSlowIo unlocked(deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms);
                        linked = deps.write_queue
                                     .submit(
                                         [&](Storage::Database& db) {
                                         return Storage::add_work_links(
                                             db, "plan", *id,
                                             {Storage::WorkLink{.target_kind = "memory", .target_id = remembered->memory_id, .relation = "produced"}});
                                     })
                                     .get();
                    }
                    if (!linked)
                    {
                        return std::unexpected(linked.error());
                    }
                    if (deps.provider != nullptr)
                    {
                        if (auto embedded = Storage::embed_memories(
                                deps.db, *deps.provider, "code", 32, std::string_view(remembered->memory_id), deps.pool,
                                /*high_priority=*/true, &deps.write_queue);
                            !embedded)
                        {
                            std::cerr << "Kaarne: embedding plan-close decision failed (" << embedded.error().message << ")" << std::endl;
                        }
                    }
                    return remembered->memory_id;
                };
                if (auto written = write_decision(); written)
                {
                    decision_memory_id = *written;
                }
                else
                {
                    std::cerr << "Kaarne: plan-close decision write failed (" << written.error().message
                               << "); the plan is closed either way" << std::endl;
                }
            }

            nlohmann::json structured{{"planId", *id}, {"kind", "plan"}};
            std::string text =
                "plan " + *id + " updated" + (status || superseded_by ? " → " + (superseded_by ? std::string("superseded") : *status) : "") + "\n";
            if (decision_memory_id)
            {
                structured["decisionMemoryId"] = *decision_memory_id;
                text += "decision memory `" + *decision_memory_id + "` written (shipped plans surface in digest)\n";
            }
            return tool_result(std::move(text), std::move(structured));
        }

        // Note hygiene: a note over
        // kNoteSizeWarnBytes is stored verbatim by the body above, and the
        // response gains a non-blocking warnings[] entry asking for a delta
        // note. Wrapping here (not at each of the body's return sites)
        // covers every kind and the `updates`[] batch path, which calls
        // this per entry and keeps each entry's structuredContent.
        // ---- A task's deliverables.
        // `deliverables`=[{path, title?}] / `removeDeliverables`=[path] on a task update are parsed and every path
        // examined (filesystem, dispatch lock released) BEFORE anything is written; a relative or missing path, or a
        // removal the task does not carry, refuses the whole call naming each path and why. Written through the write
        // queue after the rest of the update lands (the `organisation` order).
        struct DeliverableUpdate
        {
            std::string task_id;
            Storage::TaskDeliverableChange change;
        };

        [[nodiscard]] std::string deliverable_actor(const ToolDeps& deps, const CallContext& context)
        {
            if (deps.own_agent_session_id)
            {
                return "session:" + *deps.own_agent_session_id;
            }
            if (context.principal)
            {
                return "principal:" + std::to_string(context.principal->principal_id);
            }
            return "operator";
        }

        [[nodiscard]] std::expected<std::optional<DeliverableUpdate>, Error> parse_deliverable_update(
            ToolDeps& deps, const nlohmann::json& arguments, const CallContext& context)
        {
            const bool declares = arguments.contains("deliverables");
            const bool removes = arguments.contains("removeDeliverables");
            if (!declares && !removes)
            {
                return std::optional<DeliverableUpdate>{};
            }
            const auto refuse = [](std::string message) {
                return std::unexpected(Error{.code = ErrorCode::InvalidParams, .message = "work: " + std::move(message)});
            };
            if (!arguments.contains("id") || !arguments.at("id").is_string())
            {
                return refuse("`deliverables` / `removeDeliverables` need a string `id` (a task id)");
            }
            std::string task_id = arguments.at("id").get<std::string>();
            auto kind = expand_work_id(deps.db, task_id);
            if (!kind)
            {
                return std::unexpected(kind.error());
            }
            if (!*kind || **kind != "task")
            {
                return refuse("`deliverables` / `removeDeliverables` apply to a task; `" + task_id + "` is " +
                              (*kind ? "a " + **kind : std::string("no plan, task, question, or goal")));
            }
            std::vector<DeliverableRequestItem> declared;
            std::vector<std::string> removed;
            if (declares)
            {
                const auto& list = arguments.at("deliverables");
                if (!list.is_array())
                {
                    return refuse("`deliverables` is an array of {path, title?}");
                }
                for (const auto& entry : list)
                {
                    if (!entry.is_object() || !entry.contains("path") || !entry.at("path").is_string())
                    {
                        return refuse("each `deliverables` entry is {path, title?} with a string `path` (absolute)");
                    }
                    for (const auto& [key, value] : entry.items())
                    {
                        (void)value;
                        if (key != "path" && key != "title")
                        {
                            return refuse("a `deliverables` entry takes `path` and `title`, not `" + key + "`");
                        }
                    }
                    DeliverableRequestItem item{.path = entry.at("path").get<std::string>(), .title = std::nullopt};
                    if (entry.contains("title"))
                    {
                        if (!entry.at("title").is_string())
                        {
                            return refuse("a deliverable's `title` is a string");
                        }
                        item.title = entry.at("title").get<std::string>();
                    }
                    declared.push_back(std::move(item));
                }
            }
            if (removes)
            {
                const auto& list = arguments.at("removeDeliverables");
                if (!list.is_array())
                {
                    return refuse("`removeDeliverables` is an array of absolute paths");
                }
                for (const auto& entry : list)
                {
                    if (!entry.is_string())
                    {
                        return refuse("each `removeDeliverables` entry is a path (a string)");
                    }
                    removed.push_back(entry.get<std::string>());
                }
            }
            if (declared.empty() && removed.empty())
            {
                return refuse("`deliverables` / `removeDeliverables` name no path");
            }
            auto snapshot = load_deliverable_snapshot(deps.db, task_id, /*for_declaring=*/true);
            if (!snapshot)
            {
                return std::unexpected(make_internal_error(snapshot.error().message));
            }
            // The same function the HTTP write route calls (TaskDeliverables): every path examined before anything is
            // written, the per-call and per-task caps, one refusal text for both doors.
            std::expected<Storage::TaskDeliverableChange, std::string> planned = std::unexpected(std::string());
            {
                UnlockForSlowIo unlocked(deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms);
                planned = plan_deliverable_change(
                    *snapshot, task_id, declared, removed, deliverable_actor(deps, context), deps.own_agent_session_id ? "declared" : "human");
            }
            if (!planned)
            {
                return refuse(std::move(planned).error());
            }
            return std::optional<DeliverableUpdate>(DeliverableUpdate{.task_id = task_id, .change = std::move(*planned)});
        }

        // The task's listed deliverables with their state now: rows read here (dispatch lock held), the files
        // measured with it released.
        [[nodiscard]] std::expected<nlohmann::json, Error> read_task_deliverables_json(ToolDeps& deps, std::string_view task_id)
        {
            auto snapshot = load_deliverable_snapshot(deps.db, task_id);
            if (!snapshot)
            {
                return std::unexpected(make_internal_error(snapshot.error().message));
            }
            if (snapshot->rows.empty())
            {
                return nlohmann::json::array();
            }
            UnlockForSlowIo unlocked(deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms);
            return deliverables_json(*snapshot);
        }

        [[nodiscard]] std::expected<nlohmann::json, Error> apply_deliverable_update(ToolDeps& deps, const DeliverableUpdate& update)
        {
            std::expected<void, Error> applied;
            {
                UnlockForSlowIo unlocked(deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms);
                applied = deps.write_queue
                              .submit([&](Storage::Database& db) { return Storage::apply_task_deliverable_change(db, update.task_id, update.change); })
                              .get();
            }
            if (!applied)
            {
                return std::unexpected(Error{.code = ErrorCode::InvalidParams, .message = "work: " + applied.error().message});
            }
            return read_task_deliverables_json(deps, update.task_id);
        }

        std::expected<nlohmann::json, Error> handle_work_update_one(
            ToolDeps& deps, const nlohmann::json& arguments, const CallContext& context)
        {
            auto deliverable_update = parse_deliverable_update(deps, arguments, context);
            if (!deliverable_update)
            {
                return std::unexpected(std::move(deliverable_update).error());
            }
            // `organisation` on a plan or a task is split off here, checked
            // (Maintainer + the chart exists) BEFORE anything is written, and applied after the rest of
            // the update lands; an organisation-only call skips the rest ("nothing to update").
            std::optional<std::string> organisation;
            std::string organisation_kind;
            std::string organisation_id;
            if (arguments.contains("organisation") && arguments.contains("id") && arguments.at("id").is_string())
            {
                organisation_id = arguments.at("id").get<std::string>();
                auto kind = expand_work_id(deps.db, organisation_id);
                if (!kind)
                {
                    return std::unexpected(kind.error());
                }
                if (!*kind || (**kind != "task" && **kind != "plan"))
                {
                    return std::unexpected(Error{.code = ErrorCode::InvalidParams,
                        .message = "work: `organisation` applies to a plan or a task; `" + organisation_id + "` is neither"});
                }
                organisation_kind = **kind;
                auto workspace_id = work_entity_workspace_id(deps.db, organisation_kind, organisation_id);
                if (!workspace_id)
                {
                    return std::unexpected(std::move(workspace_id).error());
                }
                auto parsed = parse_organisation_argument(deps, arguments, *workspace_id, context);
                if (!parsed)
                {
                    return std::unexpected(std::move(parsed).error());
                }
                organisation = std::move(*parsed);
            }
            nlohmann::json rest = arguments;
            rest.erase("organisation");
            rest.erase("deliverables");
            rest.erase("removeDeliverables");
            bool other_fields = false;
            for (const char* field : {"status", "note", "noteKind", "noteTitle", "priority", "links", "unlink", "goal", "stage", "plan", "title", "body",
                     "summary", "docPath", "supersededBy", "importance", "preferredVariant"})
            {
                other_fields = other_fields || rest.contains(field);
            }
            const bool split_off = organisation || deliverable_update->has_value();
            std::expected<nlohmann::json, Error> result =
                (split_off && !other_fields) ? std::expected<nlohmann::json, Error>(nlohmann::json::object())
                                             : handle_work_update_one_body(deps, split_off ? rest : arguments, context);
            if (result && organisation)
            {
                std::expected<void, Error> set;
                {
                    UnlockForSlowIo unlocked(deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms);
                    const auto author = context.principal ? std::optional<std::int64_t>(context.principal->principal_id) : std::nullopt;
                    set = deps.write_queue
                              .submit([&](Storage::Database& db) {
                                  return Storage::set_work_organisation(db, organisation_kind, organisation_id, *organisation, author);
                              })
                              .get();
                }
                if (!set)
                {
                    return std::unexpected(Error{.code = ErrorCode::InvalidParams, .message = "work: " + set.error().message});
                }
                if (!other_fields)
                {
                    result = tool_result(
                        organisation_kind + " " + organisation_id + " updated -> organisation " +
                            (organisation->empty() ? std::string("cleared") : "\"" + *organisation + "\"") + "\n",
                        nlohmann::json{{organisation_kind == "plan" ? "planId" : "taskId", organisation_id},
                            {"kind", organisation_kind}, {"organisation", *organisation}});
                }
            }
            if (result && deliverable_update->has_value())
            {
                const DeliverableUpdate& update = **deliverable_update;
                auto listed = apply_deliverable_update(deps, update);
                if (!listed)
                {
                    return std::unexpected(std::move(listed).error());
                }
                const std::string line = "deliverables: " + std::to_string(update.change.declare.size()) + " declared, " +
                                         std::to_string(update.change.remove.size()) + " removed, " + std::to_string(listed->size()) +
                                         " listed\n";
                if (!other_fields && !organisation)
                {
                    result = tool_result("task " + update.task_id + " updated -> " + line,
                        nlohmann::json{{"taskId", update.task_id}, {"kind", "task"}, {"deliverables", *listed}});
                }
                else
                {
                    if (!result->contains("structuredContent") || !result->at("structuredContent").is_object())
                    {
                        (*result)["structuredContent"] = nlohmann::json::object();
                    }
                    (*result)["structuredContent"]["deliverables"] = *listed;
                    if (result->contains("content") && result->at("content").is_array() && !result->at("content").empty() &&
                        result->at("content")[0].contains("text") && result->at("content")[0].at("text").is_string())
                    {
                        auto& text = (*result)["content"][0]["text"].get_ref<std::string&>();
                        if (!text.empty() && text.back() != '\n')
                        {
                            text += '\n';
                        }
                        text += line;
                    }
                }
            }
            if (result && arguments.contains("note") && arguments.at("note").is_string())
            {
                append_result_warning(*result, note_size_warning("note", arguments.at("note").get_ref<const std::string&>()));
            }
            // A task set 'blocked' with only a note (no blocks / question /
            // waits_on link, in this call or already on the task) gets one
            // warning line naming waits_on -- never a refusal.
            if (result && arguments.contains("status") && arguments.at("status").is_string() &&
                arguments.at("status").get<std::string>() == "blocked" && result->contains("structuredContent") &&
                result->at("structuredContent").is_object() && result->at("structuredContent").value("kind", std::string{}) == "task" &&
                result->at("structuredContent").contains("taskId") && result->at("structuredContent").at("taskId").is_string())
            {
                auto links = Storage::list_links(deps.db, "task", result->at("structuredContent").at("taskId").get<std::string>());
                if (links)
                {
                    const bool has_basis = std::any_of(links->begin(), links->end(), [](const Storage::WorkLink& link) {
                        return link.relation == "blocks" || link.relation == "waits_on" || link.target_kind == "question";
                    });
                    if (!has_basis)
                    {
                        append_result_warning(
                            *result,
                            "blocked with a note only: name what it waits on with a waits_on link (targetKind task|question|memory|change, "
                            "relation \"waits_on\") so the board can show it and tell when it resolves");
                    }
                }
            }
            return result;
        }

        [[nodiscard]] std::string join_strings(const std::vector<std::string>& items)
        {
            std::string out;
            for (std::size_t i = 0; i < items.size(); ++i)
            {
                if (i > 0)
                {
                    out += ", ";
                }
                out += items[i];
            }
            return out;
        }

        // A backfill once needed ~40
        // sequential update calls (14 closes + 11 supersessions + a dozen
        // transitions); an `updates`[] array (same shape as `tasks`[] on
        // create) would have made it 5. Runs each entry through
        // handle_work_update_one in order and stops at the FIRST failure
        // rather than continuing past it — each entry's own storage call
        // already commits independently (there's no batch-wide
        // transaction to roll back), so silently skipping a bad entry and
        // continuing would apply an incomplete batch without ever saying
        // so. The error names which index/id failed and lists every id
        // that DID apply before it, since a caller needs that to know
        // whether to retry the whole batch or just the tail.
        std::expected<nlohmann::json, Error> handle_work_update_batch(
            ToolDeps& deps, const nlohmann::json& updates, const CallContext& context)
        {
            if (!updates.is_array() || updates.empty())
            {
                return std::unexpected(Error{
                    .code = ErrorCode::InvalidParams,
                    .message = "work(action=\"update\"): `updates` must be a non-empty array, each entry the same shape as a single update call",
                });
            }
            std::string text;
            nlohmann::json results = nlohmann::json::array();
            std::vector<std::string> applied_ids;
            for (std::size_t i = 0; i < updates.size(); ++i)
            {
                const auto& item = updates[i];
                if (!item.is_object())
                {
                    return std::unexpected(Error{
                        .code = ErrorCode::InvalidParams,
                        .message = "work(action=\"update\"): updates[" + std::to_string(i) + "] must be an object; " +
                            std::to_string(applied_ids.size()) + " update(s) already applied: " + join_strings(applied_ids),
                    });
                }
                auto one = handle_work_update_one(deps, item, context);
                if (!one)
                {
                    return std::unexpected(Error{
                        .code = one.error().code,
                        .message = "work(action=\"update\"): updates[" + std::to_string(i) + "] failed (" + one.error().message +
                            "); " + std::to_string(applied_ids.size()) + " update(s) already applied: " + join_strings(applied_ids),
                    });
                }
                text += one->at("content")[0].at("text").get<std::string>();
                results.push_back(one->at("structuredContent"));
                applied_ids.push_back(item.value("id", std::string{}));
            }
            return tool_result(std::move(text), nlohmann::json{{"updated", results}, {"count", updates.size()}});
        }

        std::expected<nlohmann::json, Error> handle_work_update_action(
            ToolDeps& deps, const nlohmann::json& arguments, const CallContext& context)
        {
            auto updated = arguments.contains("updates") ? handle_work_update_batch(deps, arguments.at("updates"), context)
                                                         : handle_work_update_one(deps, arguments, context);
            // A successful
            // work update by an agent session acknowledges every wait-channel
            // message it was handed (WaitInbound.hpp), so its next wait
            // stops re-delivering them. Best-effort, logged; a no-op for a
            // caller with no own session.
            if (updated)
            {
                (void)ack_inbound_for_caller(deps, std::nullopt, "work-update");
            }
            return updated;
        }

        // An unfiltered work(list) can blow the
        // tool-result size cap (tens of thousands of characters from a
        // workspace with nothing narrowing the query). Caps
        // `items` down to `limit` entries IN PLACE, ahead of both the
        // text-summary and JSON-array build loops that read it, so a
        // capped call is cheaper end to end, not just a smaller response.
        // Each list shape's own existing ORDER BY decides what "first"
        // means (newest-updated for plans, front-of-queue for tasks) —
        // this never re-sorts, only cuts the tail. Returns whether
        // anything was actually cut, so the caller can flag it honestly
        // rather than let a narrower limit silently look like "that's
        // everything" (this project's own no-silent-truncation rule).
        template <typename T>
        [[nodiscard]] bool cap_to_limit(std::vector<T>& items, std::int64_t limit)
        {
            if (limit <= 0 || static_cast<std::int64_t>(items.size()) <= limit)
            {
                return false;
            }
            items.resize(static_cast<std::size_t>(limit));
            return true;
        }

        // `offset` support alongside
        // cap_to_limit's existing `limit`: drops the first `offset` items,
        // then applies the exact same cap_to_limit contract (including its
        // own truncated-flag meaning) to what's left. An offset at or past
        // the end is simply an empty page, not an error — the same "cut
        // the tail, never re-sort, never guess" discipline cap_to_limit
        // itself already documents.
        template <typename T>
        [[nodiscard]] bool page_items(std::vector<T>& items, std::int64_t limit, std::int64_t offset)
        {
            if (offset > 0)
            {
                if (offset >= static_cast<std::int64_t>(items.size()))
                {
                    items.clear();
                    return false;
                }
                items.erase(items.begin(), items.begin() + static_cast<std::ptrdiff_t>(offset));
            }
            return cap_to_limit(items, limit);
        }

        // projects each object in
        // `array_of_objects` down to just `fields`' own keys, in place. A
        // no-op when `fields` is empty (the "no projection requested"
        // case every call site below checks before calling this at all,
        // kept here too so this stays safe to call unconditionally).
        // Missing keys are silently skipped rather than written as null —
        // a caller asking for a field this row shape doesn't have gets a
        // narrower row, not a row full of nulls.
        void project_fields(nlohmann::json& array_of_objects, const std::vector<std::string>& fields)
        {
            if (fields.empty() || !array_of_objects.is_array())
            {
                return;
            }
            for (auto& item : array_of_objects)
            {
                if (!item.is_object())
                {
                    continue;
                }
                nlohmann::json projected = nlohmann::json::object();
                for (const auto& field : fields)
                {
                    if (item.contains(field))
                    {
                        projected[field] = item.at(field);
                    }
                }
                item = std::move(projected);
            }
        }

        // A result that exceeds the client's maximum allowed tokens cannot
        // be post-processed by the agent (no jq here). Same hard
        // byte-budget backstop as ToolsOrchestrator.cpp's
        // own copy (that file's own header comment on this exact pair has
        // the full design rationale) — deliberately duplicated here rather
        // than promoted to ToolHelpers.hpp/.cpp: this codebase's own
        // established precedent (see write_tools_log's
        // comment in ToolsOrchestrator.cpp) is a small per-file duplicate
        // over a new shared header for exactly this kind of thing.
        inline constexpr std::size_t kDefaultResultByteBudget = 24 * 1024; // 24 KB
        inline constexpr std::size_t kMaxResultByteBudget = 96 * 1024;     // 96 KB

        [[nodiscard]] std::expected<std::size_t, Error> resolve_result_byte_budget(const nlohmann::json& arguments)
        {
            if (!arguments.is_object() || !arguments.contains("maxChars"))
            {
                return kDefaultResultByteBudget;
            }
            auto max_chars = invalid_params(
                require_field<int>(arguments, "maxChars"), "`maxChars` must be an integer, in (0, " +
                    std::to_string(kMaxResultByteBudget) + "]");
            if (!max_chars)
            {
                return std::unexpected(std::move(max_chars).error());
            }
            if (*max_chars <= 0 || static_cast<std::size_t>(*max_chars) > kMaxResultByteBudget)
            {
                return std::unexpected(make_invalid_params(
                    "`maxChars` must be in (0, " + std::to_string(kMaxResultByteBudget) + "] (96 KB) — got " +
                    std::to_string(*max_chars)));
            }
            return static_cast<std::size_t>(*max_chars);
        }

        // `work get saveAttachments=true` on a
        // question: every image of the question (its own, its ruling's, each
        // proposal's) is written into the CALLING session's attachment folder by
        // Orchestrator::save_wait_attachments -- the one writer the wait delivery
        // uses (temp file + rename, all or nothing, the folder goes with the
        // session) -- and `path` is added to its item in `shaped`, which must be
        // question_json's output for the SAME row (the arrays line up by position).
        // Returns the text lines that name the files. The bytes are read on
        // deps.db; the files are written with dispatch_mutex_ released (plain file
        // I/O: WaitAttachments.hpp's own rule). Every call writes new files.
        [[nodiscard]] std::expected<std::string, Error> save_question_images(
            ToolDeps& deps, const Storage::QuestionRow& question, nlohmann::json& shaped)
        {
            std::vector<Storage::QuestionAttachmentRecord> records;
            std::vector<nlohmann::json*> items; // items[i] = the JSON item of records[i]
            const auto collect = [&](const std::vector<Storage::QuestionAttachmentRecord>& slot, nlohmann::json* array) {
                for (std::size_t i = 0; i < slot.size(); ++i)
                {
                    records.push_back(slot[i]);
                    items.push_back(array != nullptr && array->is_array() && i < array->size() ? &(*array)[i] : nullptr);
                }
            };
            collect(question.attachments, shaped.contains("attachments") ? &shaped["attachments"] : nullptr);
            collect(question.answer_attachments, shaped.contains("answerAttachments") ? &shaped["answerAttachments"] : nullptr);
            for (std::size_t p = 0; p < question.proposals.size(); ++p)
            {
                nlohmann::json* array = nullptr;
                if (shaped.contains("proposals") && p < shaped["proposals"].size() && shaped["proposals"][p].contains("attachments"))
                {
                    array = &shaped["proposals"][p]["attachments"];
                }
                collect(question.proposals[p].attachments, array);
            }
            if (records.empty())
            {
                return std::string("no images on this question -- nothing saved\n");
            }
            auto loaded = question_attachments::load_images(deps.db, records);
            if (!loaded)
            {
                return std::unexpected(make_internal_error(loaded.error().message));
            }
            std::expected<std::vector<Orchestrator::SavedWaitAttachment>, Error> saved;
            {
                UnlockForSlowIo unlocked(deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms);
                saved = Orchestrator::save_wait_attachments(
                    Orchestrator::wait_attachments_root(), *deps.own_agent_session_id, loaded->images);
            }
            if (!saved)
            {
                return std::unexpected(make_internal_error("work: the images could not be saved (" + saved.error().message + ")"));
            }
            for (std::size_t i = 0; i < saved->size() && i < loaded->record_of.size(); ++i)
            {
                if (nlohmann::json* item = items[loaded->record_of[i]]; item != nullptr)
                {
                    (*item)["path"] = (*saved)[i].path;
                }
            }
            std::string lines = Orchestrator::wait_attachment_lines(*saved);
            if (!lines.empty())
            {
                lines.erase(0, 1); // each line starts with '\n'
                lines += "\n";
            }
            if (saved->size() < records.size())
            {
                lines += std::to_string(records.size() - saved->size()) + " image(s) could not be read (removed meanwhile, or their bytes are gone)\n";
            }
            return lines;
        }

        void enforce_result_byte_budget(nlohmann::json& envelope, std::size_t budget_bytes, const std::string& hint)
        {
            auto total_size = [&]() { return envelope.dump().size(); };
            const std::size_t initial_size = total_size();
            if (initial_size <= budget_bytes)
            {
                return;
            }

            nlohmann::json* structured =
                envelope.contains("structuredContent") && envelope.at("structuredContent").is_object()
                ? &envelope.at("structuredContent")
                : nullptr;

            nlohmann::json dropped_counts = nlohmann::json::object();
            if (structured != nullptr)
            {
                // Linear replay of the old
                // drop-one-element-and-re-dump-everything loop (was
                // O(dropped x envelope bytes)). Same decisions, byte-identical result; see
                // ResultBudget.hpp. The marker is still written on every
                // drop in the old loop so its own bytes count toward the
                // budget check -- the helper keeps
                // that accounting and writes the final marker once.
                dropped_counts = detail::shrink_largest_arrays_to_budget(*structured, initial_size, budget_bytes, hint);
            }

            // Mirror the cut into the human-readable text too (best
            // effort — a text-only reader should still see it happened).
            const bool has_text_content = envelope.contains("content") && envelope.at("content").is_array() &&
                !envelope.at("content").empty() && envelope.at("content").at(0).contains("text");
            if (!dropped_counts.empty() && has_text_content)
            {
                envelope.at("content").at(0).at("text").get_ref<std::string&>() +=
                    "\n…truncated: " + dropped_counts.dump() + "; " + hint + "\n";
            }

            // FINAL safety clamp, unconditional; see
            // ToolsOrchestrator.cpp's own copy of this exact function for
            // the full reasoning (why this step, unlike the array-shrink
            // loop above, is guaranteed to converge, and why a post-loop-only
            // marker write isn't enough). Re-truncates from the ORIGINAL text
            // each pass so the marker itself is never sliced into.
            if (total_size() > budget_bytes && has_text_content)
            {
                const std::string original_text = envelope.at("content").at(0).at("text").get<std::string>();
                const std::string marker =
                    "\n…truncated: response exceeds " + std::to_string(budget_bytes) + " bytes; " + hint + "\n";
                std::string& text_ref = envelope.at("content").at(0).at("text").get_ref<std::string&>();
                std::size_t keep = original_text.size();
                int clamp_guard = 0;
                while (clamp_guard++ < 64)
                {
                    text_ref = (keep > 0 ? kaarne::truncate_utf8_safe(original_text, keep) : std::string()) + marker;
                    if (total_size() <= budget_bytes || keep == 0)
                    {
                        break;
                    }
                    const std::size_t overage = total_size() - budget_bytes;
                    keep = overage < keep ? keep - overage : 0;
                }
            }
        }

        // compact-by-default `work get`. Leads poll
        // this action hundreds of times in a run and a full shape
        // (body + closeNote duplicating lastNote + the whole editHistory +
        // links) is far too large for that. The default is
        // identity + status + lastNote/lastAttestation + counts (and, for
        // a plan, compact task rows); `includeBodies=true` restores the
        // previous full shape and `fields=[...]` returns exactly the named
        // fields on top of identity. Handler-argument-layer only: the
        // shared *_json builders (also used by other callers in this
        // file) are untouched.
        [[nodiscard]] std::expected<std::vector<std::string>, Error> normalize_get_fields(
            const std::vector<std::string>& requested, std::initializer_list<std::string_view> valid, std::string_view kind)
        {
            std::vector<std::string> out;
            const auto is_valid = [&](std::string_view name) {
                return std::find(valid.begin(), valid.end(), name) != valid.end();
            };
            for (const auto& raw : requested)
            {
                // `updates` is the edit trail's other name in this tool's
                // own vocabulary (work update's `updates` array).
                // `closeNote`: the old name of the newest note,
                // kept so an existing fields=["closeNote"] caller still gets
                // it — answered as `lastNote`, never as a duplicate key.
                const std::string name = raw == "updates" && is_valid("editHistory") ? std::string{"editHistory"}
                    : raw == "closeNote" && is_valid("lastNote")                   ? std::string{"lastNote"}
                                                                                   : raw;
                if (!is_valid(name))
                {
                    std::string listed;
                    for (const auto& valid_name : valid)
                    {
                        listed += (listed.empty() ? "" : ", ") + std::string(valid_name);
                    }
                    if (is_valid("editHistory"))
                    {
                        listed += ", updates (alias of editHistory)";
                    }
                    if (is_valid("lastNote"))
                    {
                        listed += ", closeNote (alias of lastNote)";
                    }
                    return std::unexpected(make_invalid_params(
                        "work(action=\"get\"): unknown field `" + raw + "` for a " + std::string(kind) + " — valid fields: " + listed +
                        " (identity is always included)"));
                }
                if (std::find(out.begin(), out.end(), name) == out.end())
                {
                    out.push_back(name);
                }
            }
            return out;
        }

        // `full`'s own keys, narrowed to `identity` plus `fields`. A field
        // this particular row simply doesn't carry (no note yet, no goal)
        // is skipped rather than written as null — the same convention
        // project_fields uses for list rows.
        [[nodiscard]] nlohmann::json pick_keys(
            const nlohmann::json& full, std::initializer_list<std::string_view> identity, const std::vector<std::string>& fields)
        {
            nlohmann::json out = nlohmann::json::object();
            for (const auto key : identity)
            {
                if (full.contains(std::string(key)))
                {
                    out[std::string(key)] = full.at(std::string(key));
                }
            }
            for (const auto& key : fields)
            {
                if (full.contains(key))
                {
                    out[key] = full.at(key);
                }
            }
            return out;
        }

        [[nodiscard]] nlohmann::json compact_task_row(const Storage::TaskOverview& task)
        {
            nlohmann::json row{{"taskId", task.task_id}, {"title", task.title}, {"status", task.status}};
            if (task.ordinal)
            {
                row["ordinal"] = *task.ordinal;
            }
            return row;
        }

        // One task's `work get` shape: default
        // compact, `full_shape` = includeBodies' whole record, or exactly
        // `fields` (+ identity). Cut (e2): `usage` (fields only, never in
        // the default or includeBodies shape) = the summed usage counters
        // of every session spawned from this task.
        // The default carries `notes` (newest `shape.notes`
        // page, clipped unless full=true), a one-line `lastAttestation`,
        // `lastVerdict` and `counts`; `lastNote` (alias closeNote) and the
        // `attestations` stream (limit/since) only when named.
        [[nodiscard]] std::expected<nlohmann::json, Error> task_get_json(
            Storage::Database& db, const Storage::TaskOverview& task, bool full_shape,
            const std::vector<std::string>& requested_fields, RecordShape shape)
        {
            auto fields = normalize_get_fields(
                requested_fields,
                {"planId", "ordinal", "priority", "body", "lastNote", "notes", "lastAttestation", "lastVerdict", "attestations",
                 "editHistory", "links", "closedAt", "closedBySessionId", "selfClosed", "goalId", "stageId", "counts", "usage",
                 "preferredVariant", "organisation", "deliverables"},
                "task");
            if (!fields)
            {
                return std::unexpected(std::move(fields).error());
            }
            const auto wants = [&](std::string_view name) { return std::find(fields->begin(), fields->end(), name) != fields->end(); };
            shape.with_edit_history = (full_shape && fields->empty()) || wants("editHistory");
            auto notes = load_notes(db, "task", task.task_id, shape.notes);
            if (!notes)
            {
                return std::unexpected(std::move(notes).error());
            }
            nlohmann::json full = task_json(task, *notes, shape);
            if (full_shape && fields->empty())
            {
                return full;
            }
            if (wants("lastNote"))
            {
                auto newest = load_notes(db, "task", task.task_id, StreamQuery{.limit = 1});
                if (!newest)
                {
                    return std::unexpected(std::move(newest).error());
                }
                if (!newest->entries.empty())
                {
                    auto [text, clipped_from] =
                        clip_note_text(newest->entries.front().reason.value_or(std::string{}), kNoteListingClipBytes, shape.full_text);
                    full["lastNote"] = std::move(text);
                    if (clipped_from)
                    {
                        full["lastNoteBytes"] = *clipped_from;
                    }
                }
            }
            if (wants("attestations"))
            {
                auto stream = load_stream(db, "task", task.task_id, Storage::kAttestationField, shape.attestations);
                if (!stream)
                {
                    return std::unexpected(std::move(stream).error());
                }
                nlohmann::json attestations = nlohmann::json::array();
                for (const auto& entry : stream->entries)
                {
                    attestations.push_back(nlohmann::json{{"line", entry.reason.value_or(std::string{})}, {"editedAt", entry.edited_at}});
                }
                full["attestations"] = std::move(attestations);
            }
            if (wants("usage"))
            {
                auto rollup = Storage::sum_agent_session_usage_for_origin(db, "task", task.task_id);
                if (!rollup)
                {
                    return std::unexpected(make_internal_error(rollup.error().message));
                }
                full["usage"] = nlohmann::json{
                    {"sessions", rollup->sessions},
                    {"turns", rollup->usage.turns},
                    {"inputTokens", rollup->usage.input_tokens},
                    {"cacheCreationTokens", rollup->usage.cache_creation_tokens},
                    {"cacheReadTokens", rollup->usage.cache_read_tokens},
                    {"outputTokens", rollup->usage.output_tokens},
                };
            }
            if (!fields->empty())
            {
                auto out = pick_keys(full, {"taskId", "title", "status"}, *fields);
                if (wants("lastNote") && full.contains("lastNoteBytes"))
                {
                    out["lastNoteBytes"] = full.at("lastNoteBytes");
                }
                return out;
            }
            return pick_keys(
                full, {"taskId", "title", "status", "priority", "planId", "ordinal", "notes", "lastAttestation", "lastVerdict",
                       "closedAt", "closedBySessionId", "selfClosed", "goalId", "stageId", "counts", "preferredVariant", "organisation"},
                {});
        }

        // "work rows only resolve via work(action=\"list\",
        // plan=<full hex>)" (true only for PLANS; task/question/goal had no
        // exact-id fetch path at all outside a plan's own detail listing).
        // A mention marker is only agent-consumable with a real
        // get-by-id path — this is that path for work. Deliberately no
        // ordinal resolution here (unlike `plan` elsewhere in this tool):
        // a mention needs a STABLE id, not a fuzzy title-prefix match.
        // Reuses resolve_work_id (already proven in handle_work_update_one)
        // to detect kind, then each kind's own existing get_*/list_* +
        // *_json pair — no new row shape invented, no drift risk from a
        // second serialization of the same data.
        std::expected<nlohmann::json, Error> handle_work_get_action(
            ToolDeps& deps, const nlohmann::json& arguments, const CallContext& /*context*/)
        {
            auto id = invalid_params(require_field<std::string>(arguments, "id"), "work(action=\"get\") requires a string `id`");
            if (!id)
            {
                return std::unexpected(std::move(id).error());
            }

            // parsed up front so a bad
            // `maxChars`/`includeBodies` value is refused before any DB
            // work runs. `respond` wraps every success return below with
            // the same hard byte-budget backstop `list` gets.
            auto result_byte_budget = resolve_result_byte_budget(arguments);
            if (!result_byte_budget)
            {
                return std::unexpected(std::move(result_byte_budget).error());
            }
            auto include_bodies = invalid_params(optional_field<bool>(arguments, "includeBodies", false));
            if (!include_bodies)
            {
                return std::unexpected(std::move(include_bodies).error());
            }
            auto fields_arg = invalid_params(optional_field<std::vector<std::string>>(arguments, "fields", {}));
            if (!fields_arg)
            {
                return std::unexpected(std::move(fields_arg).error());
            }
            // `compact` stays an accepted (validated) boolean — compact IS
            // the default now, so it changes nothing here.
            if (auto compact_arg = invalid_params(optional_field<bool>(arguments, "compact", true)); !compact_arg)
            {
                return std::unexpected(std::move(compact_arg).error());
            }
            // notes=N / notesSince / full /
            // limit+since (attestations) -- validated up front too.
            auto record_shape = parse_record_shape(arguments, "get");
            if (!record_shape)
            {
                return std::unexpected(std::move(record_shape).error());
            }
            const std::vector<std::string>& requested_fields = *fields_arg;
            auto respond = [&](std::string text, nlohmann::json structured) -> nlohmann::json {
                auto result = tool_result(std::move(text), std::move(structured));
                enforce_result_byte_budget(
                    result, *result_byte_budget,
                    "the default is already compact — use fields=[...] to name exactly what you need, or maxChars=<up to " +
                        std::to_string(kMaxResultByteBudget) + "> for more room");
                return result;
            };
            // `saveAttachments` writes a question's images
            // (its own, its ruling's, each proposal's) into the CALLER's attachment folder and
            // adds `path` to each listed item. A question id only, and only for a calling agent
            // session: the folder is that session's (<attachments root>/<session id>).
            auto save_attachments = invalid_params(optional_field<bool>(arguments, "saveAttachments", false));
            if (!save_attachments)
            {
                return std::unexpected(std::move(save_attachments).error());
            }
            const auto refuse_save_for = [&](std::string_view kind_name) -> std::optional<Error> {
                if (!*save_attachments || kind_name == "question")
                {
                    return std::nullopt;
                }
                return Error{.code = ErrorCode::InvalidParams,
                    .message = "work: `saveAttachments` applies to a question id (`" + *id + "` is a " + std::string(kind_name) + ")"};
            };
            if (*save_attachments && !deps.own_agent_session_id)
            {
                return std::unexpected(Error{.code = ErrorCode::InvalidParams,
                    .message = "work: `saveAttachments` needs a calling agent session -- the files go into that session's own attachment "
                               "folder; without one, read the images on the dashboard"});
            }

            // A change id (`ch_...`) -- the change
            // joined with its task title, plan, resolved goal + stage, the
            // attestation one-liner and the build job id.
            if (id->rfind("ch_", 0) == 0)
            {
                if (auto refused = refuse_save_for("change"); refused)
                {
                    return std::unexpected(std::move(*refused));
                }
                auto changes = read_changes(deps.db, ChangeFilter{.change_id = *id}, 1, 0);
                if (!changes)
                {
                    return std::unexpected(make_internal_error(changes.error().message));
                }
                if (changes->empty())
                {
                    return std::unexpected(Error{.code = ErrorCode::InvalidParams, .message = "work: no change with id `" + *id + "`"});
                }
                const nlohmann::json& change = changes->front();
                std::string text = "change [" + change.at("status").get<std::string>() + "] " + change.at("headSha").get<std::string>().substr(0, 12) + " (" + *id + ")";
                if (change.contains("task"))
                {
                    text += " — " + change.at("task").at("title").get<std::string>();
                }
                text += "\n";
                return respond(std::move(text), nlohmann::json{{"kind", "change"}, {"change", change}});
            }

            auto kind = expand_work_id(deps.db, *id);
            if (!kind)
            {
                return std::unexpected(kind.error());
            }
            if (!*kind)
            {
                return std::unexpected(Error{
                    .code = ErrorCode::InvalidParams, .message = "work: no plan, task, question, or goal with id `" + *id + "`"});
            }
            if (auto refused = refuse_save_for(**kind); refused)
            {
                return std::unexpected(std::move(*refused));
            }

            if (**kind == "plan")
            {
                auto detail = Storage::get_plan(deps.db, *id);
                if (!detail)
                {
                    return std::unexpected(make_internal_error(detail.error().message));
                }
                // resolve_work_id already proved this id exists as a plan
                // — the same row can't vanish between these two calls
                // within one synchronous handler, so *detail is never
                // null here in practice; still checked rather than
                // dereferencing blind.
                if (!*detail)
                {
                    return std::unexpected(Error{.code = ErrorCode::InvalidParams, .message = "work: no plan with id `" + *id + "`"});
                }
                // Storage::get_plan
                // already fetches this plan's own tasks/questions (they're
                // part of PlanDetail); they are surfaced here so a caller
                // with a plan id need not fall back to work(list, plan=<id>)
                // just to see its tasks — a call whose response is huge
                // (every task's full body/links/editHistory, unbounded).
                // Compact
                // ({taskId,status,priority,title}) by default; full
                // task_json (body included) only with `includeBodies=true`.
                auto plan_fields = normalize_get_fields(
                    requested_fields,
                    {"summary", "docPath", "supersededBy", "goalId", "stageId", "importance", "updatedAt", "taskTotal", "taskDone",
                     "taskCancelled", "taskDeferred", "lastNote", "notes", "editHistory", "counts", "links", "tasks", "questions", "organisation"},
                    "plan");
                if (!plan_fields)
                {
                    return std::unexpected(std::move(plan_fields).error());
                }
                const auto wants = [&](std::string_view name) {
                    return std::find(plan_fields->begin(), plan_fields->end(), name) != plan_fields->end();
                };
                const bool full_shape = *include_bodies && plan_fields->empty();
                // Compact rows {taskId, ordinal, title, status} by default;
                // task_json (body included) only with includeBodies=true --
                // each nested task partitioned too (newest note, one-line
                // attestation, field-edit trail).
                RecordShape nested_shape{.full_text = record_shape->full_text, .with_edit_history = true};
                nlohmann::json tasks_json_array = nlohmann::json::array();
                for (const auto& task : (*detail)->tasks)
                {
                    if (!*include_bodies)
                    {
                        tasks_json_array.push_back(compact_task_row(task));
                        continue;
                    }
                    auto task_notes = load_notes(deps.db, "task", task.task_id, nested_shape.notes);
                    if (!task_notes)
                    {
                        return std::unexpected(std::move(task_notes).error());
                    }
                    tasks_json_array.push_back(task_json(task, *task_notes, nested_shape));
                }
                RecordShape plan_shape = *record_shape;
                plan_shape.with_edit_history = full_shape || wants("editHistory");
                auto plan_notes = load_notes(deps.db, "plan", (*detail)->plan.plan_id, plan_shape.notes);
                if (!plan_notes)
                {
                    return std::unexpected(std::move(plan_notes).error());
                }
                std::int64_t open_questions = 0;
                nlohmann::json questions_json_array = nlohmann::json::array();
                for (const auto& question : (*detail)->questions)
                {
                    if (question.status == "open")
                    {
                        ++open_questions;
                    }
                    if (full_shape || wants("questions"))
                    {
                        questions_json_array.push_back(question_json(question));
                    }
                }
                if (full_shape)
                {
                    return respond(
                        plan_line((*detail)->plan),
                        nlohmann::json{
                            {"kind", "plan"},
                            {"plan", plan_json((*detail)->plan, *plan_notes, plan_shape)},
                            {"links", links_json((*detail)->links)},
                            {"tasks", std::move(tasks_json_array)},
                            {"questions", std::move(questions_json_array)},
                        });
                }
                nlohmann::json plan_full = plan_json((*detail)->plan, *plan_notes, plan_shape);
                if (wants("lastNote"))
                {
                    // The newest note alone, clipped unless
                    // full=true (a separate newest-1 read, so notes=0 or a
                    // notesSince window never hides it).
                    auto newest = load_notes(deps.db, "plan", (*detail)->plan.plan_id, StreamQuery{.limit = 1});
                    if (!newest)
                    {
                        return std::unexpected(std::move(newest).error());
                    }
                    if (!newest->entries.empty())
                    {
                        auto [text, clipped_from] = clip_note_text(
                            newest->entries.front().reason.value_or(std::string{}), kNoteListingClipBytes, plan_shape.full_text);
                        plan_full["lastNote"] = std::move(text);
                        if (clipped_from)
                        {
                            plan_full["lastNoteBytes"] = *clipped_from;
                        }
                    }
                }
                plan_full["counts"] = nlohmann::json{
                    {"links", (*detail)->links.size()},
                    {"notes", plan_notes->total},
                    {"editHistory", field_edits_only((*detail)->plan.edit_history).size()},
                    {"tasks", (*detail)->tasks.size()},
                    {"questions", (*detail)->questions.size()},
                    {"openQuestions", open_questions},
                };
                nlohmann::json structured{{"kind", "plan"}};
                if (plan_fields->empty())
                {
                    structured["plan"] = pick_keys(
                        plan_full, {"planId", "title", "status", "taskTotal", "taskDone", "taskCancelled", "taskDeferred", "updatedAt", "importance",
                                    "goalId", "stageId", "supersededBy", "docPath", "notes", "counts", "organisation"},
                        {});
                    structured["tasks"] = std::move(tasks_json_array);
                }
                else
                {
                    structured["plan"] = pick_keys(plan_full, {"planId", "title", "status"}, *plan_fields);
                    if (wants("lastNote") && plan_full.contains("lastNoteBytes"))
                    {
                        structured["plan"]["lastNoteBytes"] = plan_full.at("lastNoteBytes");
                    }
                    if (wants("links"))
                    {
                        structured["links"] = links_json((*detail)->links);
                    }
                    if (wants("tasks"))
                    {
                        structured["tasks"] = std::move(tasks_json_array);
                    }
                    if (wants("questions"))
                    {
                        structured["questions"] = std::move(questions_json_array);
                    }
                }
                return respond(plan_line((*detail)->plan), std::move(structured));
            }
            if (**kind == "task")
            {
                auto task = Storage::get_task(deps.db, *id);
                if (!task)
                {
                    return std::unexpected(make_internal_error(task.error().message));
                }
                if (!*task)
                {
                    return std::unexpected(Error{.code = ErrorCode::InvalidParams, .message = "work: no task with id `" + *id + "`"});
                }
                auto shaped = task_get_json(deps.db, **task, *include_bodies, requested_fields, *record_shape);
                if (!shaped)
                {
                    return std::unexpected(std::move(shaped).error());
                }
                // The task's deliverables with their state now (present | changed |
                // missing), in the default shape when it has any, or when `fields` names them.
                if (requested_fields.empty() ||
                    std::find(requested_fields.begin(), requested_fields.end(), "deliverables") != requested_fields.end())
                {
                    auto listed = read_task_deliverables_json(deps, (*task)->task_id);
                    if (!listed)
                    {
                        return std::unexpected(std::move(listed).error());
                    }
                    if (!listed->empty() || !requested_fields.empty())
                    {
                        (*shaped)["deliverables"] = std::move(*listed);
                    }
                }
                // The one-line text carries the last note (task_line);
                // an explicit `fields` request that names neither note
                // gets the bare identity line instead, so "only what I
                // asked for" holds for the text too.
                const bool wants_note = requested_fields.empty() ||
                    std::find(requested_fields.begin(), requested_fields.end(), "lastNote") != requested_fields.end() ||
                    std::find(requested_fields.begin(), requested_fields.end(), "closeNote") != requested_fields.end() ||
                    std::find(requested_fields.begin(), requested_fields.end(), "notes") != requested_fields.end();
                std::string text = wants_note
                    ? task_line(**task, /*clip_note=*/!record_shape->full_text)
                    : "[" + (*task)->status + "] " + (*task)->title + " (" + (*task)->task_id.substr(0, 8) + "…)\n";
                return respond(std::move(text), nlohmann::json{{"kind", "task"}, {"task", std::move(*shaped)}});
            }
            if (**kind == "question")
            {
                auto question = Storage::get_question(deps.db, *id);
                if (!question)
                {
                    return std::unexpected(make_internal_error(question.error().message));
                }
                if (!*question)
                {
                    return std::unexpected(Error{.code = ErrorCode::InvalidParams, .message = "work: no question with id `" + *id + "`"});
                }
                auto question_fields = normalize_get_fields(
                    requested_fields,
                    {"priority", "links", "proposals", "acceptedProposalId", "planId", "body", "options", "anchor", "answer",
                     "chosenOption", "answeredAt", "editHistory", "tier", "tierSource", "ruledBy", "attachments", "answerAttachments"},
                    "question");
                if (!question_fields)
                {
                    return std::unexpected(std::move(question_fields).error());
                }
                nlohmann::json question_shaped = question_json(**question);
                std::string text = "? [" + (*question)->status + "] " + (*question)->title + " (" + *id + ")\n";
                // The images are listed as metadata
                // (question_json); the text says how many there are and how to open them.
                std::size_t proposal_images = 0;
                for (const auto& proposal : (*question)->proposals)
                {
                    proposal_images += proposal.attachments.size();
                }
                const std::size_t image_total = (*question)->attachments.size() + (*question)->answer_attachments.size() + proposal_images;
                if (*save_attachments)
                {
                    auto saved = save_question_images(deps, **question, question_shaped);
                    if (!saved)
                    {
                        return std::unexpected(std::move(saved).error());
                    }
                    text += *saved;
                    // The paths are what the caller asked for: a `fields` list keeps them.
                    if (!question_fields->empty())
                    {
                        for (const char* key : {"attachments", "answerAttachments", "proposals"})
                        {
                            if (std::find(question_fields->begin(), question_fields->end(), key) == question_fields->end())
                            {
                                question_fields->push_back(key);
                            }
                        }
                    }
                }
                else if (image_total > 0)
                {
                    text += "images: " + std::to_string((*question)->attachments.size()) + " on the question, " +
                        std::to_string((*question)->answer_attachments.size()) + " on the ruling, " + std::to_string(proposal_images) +
                        " on proposals -- saveAttachments=true writes them to your attachment folder and adds `path`\n";
                }
                if (!question_fields->empty())
                {
                    question_shaped = pick_keys(question_shaped, {"questionId", "title", "status"}, *question_fields);
                }
                return respond(std::move(text), nlohmann::json{{"kind", "question"}, {"question", std::move(question_shaped)}});
            }
            if (**kind == "stage")
            {
                auto stage = Storage::get_goal_stage(deps.db, *id);
                if (!stage)
                {
                    return std::unexpected(make_internal_error(stage.error().message));
                }
                if (!*stage)
                {
                    return std::unexpected(Error{.code = ErrorCode::InvalidParams, .message = "work: no goal stage with id `" + *id + "`"});
                }
                auto stage_fields = normalize_get_fields(
                    requested_fields,
                    {"goalId", "ordinal", "closeNote", "openedAt", "passedAt", "body", "gates", "review", "plans", "landed", "redAfterPass",
                     "landedChanges", "changes"},
                    "stage");
                if (!stage_fields)
                {
                    return std::unexpected(std::move(stage_fields).error());
                }
                // A stage reads its gate rows, review,
                // plans and the newest landed changes; fields=["changes"]
                // is every change that resolves to the stage.
                nlohmann::json stage_shaped = stage_json(deps.db, **stage, /*detail=*/true);
                {
                    auto landed = read_changes(deps.db, ChangeFilter{.stage_id = *id, .status = "landed"}, kLandedChangesInline, 0);
                    if (!landed)
                    {
                        return std::unexpected(make_internal_error(landed.error().message));
                    }
                    stage_shaped["landedChanges"] = std::move(*landed);
                    if (std::find(stage_fields->begin(), stage_fields->end(), "changes") != stage_fields->end())
                    {
                        auto every = read_changes(deps.db, ChangeFilter{.stage_id = *id}, 100000, 0);
                        if (!every)
                        {
                            return std::unexpected(make_internal_error(every.error().message));
                        }
                        stage_shaped["changes"] = std::move(*every);
                    }
                }
                if (!stage_fields->empty())
                {
                    stage_shaped = pick_keys(stage_shaped, {"stageId", "title", "status"}, *stage_fields);
                }
                return respond(
                    "[" + (*stage)->status + "] " + (*stage)->title + " (" + *id + ")\n",
                    nlohmann::json{{"kind", "stage"}, {"stage", std::move(stage_shaped)}});
            }
            // Goal: no dedicated single-row fetch exists (list_goals
            // returns everything in a workspace) — fine, same
            // N+1-is-cheap-at-dogfood-scale a workspace's goal count
            // already gets elsewhere in this file, and this path only
            // runs once per get(), not per list-page render.
            // Prepared+bound in WorkStore.
            auto workspace_stmt = Storage::prepare_goal_workspace_query(deps.db, *id);
            if (!workspace_stmt)
            {
                return std::unexpected(make_internal_error(workspace_stmt.error().message));
            }
            auto workspace_row = workspace_stmt->step();
            if (!workspace_row)
            {
                return std::unexpected(make_internal_error(workspace_row.error().message));
            }
            if (!*workspace_row)
            {
                return std::unexpected(Error{.code = ErrorCode::InvalidParams, .message = "work: no goal with id `" + *id + "`"});
            }
            // read_goals releases dispatch_mutex_ around the release-tip git:
            // copy the id and reset the statement first, so no stepped read
            // cursor stays open on the shared connection across the unlock.
            const std::int64_t goal_workspace_id = workspace_stmt->column_int64(0);
            if (auto r = workspace_stmt->reset(); !r)
            {
                return std::unexpected(make_internal_error(r.error().message));
            }
            auto goals_read = read_goals(deps, goal_workspace_id);
            if (!goals_read)
            {
                return std::unexpected(make_internal_error(goals_read.error().message));
            }
            for (const auto& goal : goals_read->goals)
            {
                if (goal.goal_id == *id)
                {
                    auto goal_fields = normalize_get_fields(
                        requested_fields,
                        {"planTotal", "planDone", "updatedAt", "looseTaskTotal", "looseTaskDone", "summary", "ordinal", "closeNote",
                         "stages", "lifecycle", "tag", "frozenAt", "releasedSha", "gate", "openStage", "releaseNote", "gates",
                         "stagePassed", "reviews", "reviewSummary", "changeCounts", "landedChanges", "changes", "tipNote"},
                        "goal");
                    if (!goal_fields)
                    {
                        return std::unexpected(std::move(goal_fields).error());
                    }
                    // The release page -- tag,
                    // lifecycle label, release note, release gate rows, the
                    // synthesized stage-passed roll-up, five stages each with
                    // its gate summary / review / plans / landed count, the
                    // reviews, the change counts and the newest landed
                    // changes (fields=["changes"] for the full list).
                    nlohmann::json goal_shaped = goal_json(deps.db, goal, /*detail=*/true);
                    {
                        auto landed = read_changes(deps.db, ChangeFilter{.goal_id = *id, .status = "landed"}, kLandedChangesInline, 0);
                        if (!landed)
                        {
                            return std::unexpected(make_internal_error(landed.error().message));
                        }
                        goal_shaped["landedChanges"] = std::move(*landed);
                        if (std::find(goal_fields->begin(), goal_fields->end(), "changes") != goal_fields->end())
                        {
                            auto every = read_changes(deps.db, ChangeFilter{.goal_id = *id}, 100000, 0);
                            if (!every)
                            {
                                return std::unexpected(make_internal_error(every.error().message));
                            }
                            goal_shaped["changes"] = std::move(*every);
                        }
                        if (!goals_read->tip_note.empty())
                        {
                            goal_shaped["tipNote"] = goals_read->tip_note;
                        }
                    }
                    if (!goal_fields->empty())
                    {
                        goal_shaped = pick_keys(goal_shaped, {"goalId", "title", "status"}, *goal_fields);
                    }
                    return respond(
                        "goal [" + goal.status + "] " + goal.title + " (" + *id + ")\n",
                        nlohmann::json{{"kind", "goal"}, {"goal", std::move(goal_shaped)}});
                }
            }
            // Existence was just proven by resolve_work_id and the
            // workspace lookup above — reaching here would mean the row
            // vanished between those calls and this loop, not a normal
            // caller-facing outcome.
            return std::unexpected(Error{.code = ErrorCode::InvalidParams, .message = "work: no goal with id `" + *id + "`"});
        }

        std::expected<nlohmann::json, Error> handle_work_list_action(
            ToolDeps& deps, const nlohmann::json& arguments, const CallContext& context)
        {
            // parsed up front, shared
            // by every branch below (the single-plan detail branch
            // included): `maxChars` (the hard byte-budget override),
            // `includeBodies` (single-plan branch only — full task_json,
            // body included, instead of the compact default), `fields`
            // (generic column projection) and `compact` (a per-array-kind
            // fixed projection used when no explicit `fields` was given,
            // defaulting to true for an agent caller — KAARNE_AGENT_
            // SESSION_ID set, deps.own_agent_session_id).
            auto result_byte_budget = resolve_result_byte_budget(arguments);
            if (!result_byte_budget)
            {
                return std::unexpected(std::move(result_byte_budget).error());
            }
            auto include_bodies = invalid_params(optional_field<bool>(arguments, "includeBodies", false));
            if (!include_bodies)
            {
                return std::unexpected(std::move(include_bodies).error());
            }
            auto fields_arg = invalid_params(optional_field<std::vector<std::string>>(arguments, "fields", {}));
            if (!fields_arg)
            {
                return std::unexpected(std::move(fields_arg).error());
            }
            auto compact_arg =
                invalid_params(optional_field<bool>(arguments, "compact", deps.own_agent_session_id.has_value()));
            if (!compact_arg)
            {
                return std::unexpected(std::move(compact_arg).error());
            }
            const bool compact = *compact_arg;
            const std::vector<std::string>& explicit_fields = *fields_arg;
            // notes=N / notesSince / full apply
            // to the plan (plan=) and to full board rows; a compact board
            // with no explicit fields never shows notes, so reads none.
            // `since` on the board is a UTC instant filter.
            // Parsed strictly HERE, before parse_record_shape: that one
            // validates the same argument with the looser attestation-stream
            // rule and would refuse first with a less useful message.
            std::optional<std::string> board_since;
            if (arguments.contains("since"))
            {
                auto parsed_since = parse_board_since(arguments.at("since"));
                if (!parsed_since)
                {
                    return std::unexpected(std::move(parsed_since).error());
                }
                board_since = std::move(*parsed_since);
            }
            auto record_shape = parse_record_shape(arguments, "list");
            if (!record_shape)
            {
                return std::unexpected(std::move(record_shape).error());
            }
            const bool rows_show_notes = !compact || !explicit_fields.empty();
            auto row_notes = [&](std::string_view kind, const std::string& id) -> std::expected<Storage::EditHistoryFieldPage, Error> {
                if (!rows_show_notes)
                {
                    return Storage::EditHistoryFieldPage{};
                }
                return load_notes(deps.db, kind, id, StreamQuery{.limit = 1});
            };
            const RecordShape row_shape{.full_text = record_shape->full_text};
            // Applies `explicit_fields` when given, else `compact`'s own
            // fixed per-kind projection, else leaves `array_json` alone —
            // called once per populated array in every board-level result
            // below (goals/plans/tasks), never on `questions` (already
            // small: open-only in practice) or the single-plan detail
            // branch's own `links`.
            auto apply_projection = [&](nlohmann::json& array_json, std::initializer_list<std::string> compact_default) {
                if (!explicit_fields.empty())
                {
                    project_fields(array_json, explicit_fields);
                }
                else if (compact)
                {
                    project_fields(array_json, std::vector<std::string>(compact_default));
                }
            };
            auto respond = [&](std::string text, nlohmann::json structured) -> nlohmann::json {
                auto result = tool_result(std::move(text), std::move(structured));
                enforce_result_byte_budget(
                    result, *result_byte_budget,
                    "use limit=/offset= to page, fields=/compact=true to narrow columns, or maxChars=<up to " +
                        std::to_string(kMaxResultByteBudget) + "> for more room");
                return result;
            };

            auto plan = optional_field<std::string>(arguments, "plan", std::string{}).value_or(std::string{});

            // target="changes" takes
            // `plan` as a FILTER, so it must not fall into the single-plan
            // lookup below.
            const bool changes_target = arguments.contains("target") && arguments.at("target").is_string() &&
                arguments.at("target").get<std::string>() == "changes";

            // `since` is a BOARD filter (its combinations are
            // checked just below, once plan= and target= are known).
            if (board_since && (!plan.empty() || changes_target))
            {
                return std::unexpected(make_invalid_params(
                    "work(action=\"list\"): `since` filters board listings; it does not combine with plan= or "
                    "target=\"changes\" -- drop one of them"));
            }

            // A plan id already names its workspace — only the board
            // queries need the scope argument.
            if (!plan.empty() && !changes_target)
            {
                auto resolved_plan = resolve_plan_argument(deps, plan);
                if (!resolved_plan)
                {
                    return std::unexpected(std::move(resolved_plan).error());
                }
                plan = std::move(*resolved_plan);
                auto detail = Storage::get_plan(deps.db, plan);
                if (!detail)
                {
                    return std::unexpected(make_internal_error(detail.error().message));
                }
                if (!*detail)
                {
                    return std::unexpected(Error{.code = ErrorCode::InvalidParams, .message = "work: no plan with id `" + plan + "`"});
                }
                // This call's response can be huge:
                // every one of a busy plan's tasks, full body/
                // links/editHistory included, unbounded. Compact
                // ({taskId,status,priority,title}) by default now; full
                // task_json only with `includeBodies=true`.
                std::string text = plan_line((*detail)->plan);
                nlohmann::json tasks = nlohmann::json::array();
                // includeBodies rows are the
                // partitioned task_json (newest note clipped, one-line
                // attestation, field-edit trail) -- never the attestation
                // stream or the whole notes log.
                const RecordShape nested_shape{.full_text = record_shape->full_text, .with_edit_history = true};
                for (const auto& task : (*detail)->tasks)
                {
                    text += "  " + task_line(task, /*clip_note=*/!record_shape->full_text);
                    if (!*include_bodies)
                    {
                        tasks.push_back(nlohmann::json{
                            {"taskId", task.task_id},
                            {"status", task.status},
                            {"priority", priority_word(task.priority)},
                            {"title", task.title},
                        });
                        continue;
                    }
                    auto task_notes = load_notes(deps.db, "task", task.task_id, nested_shape.notes);
                    if (!task_notes)
                    {
                        return std::unexpected(std::move(task_notes).error());
                    }
                    tasks.push_back(task_json(task, *task_notes, nested_shape));
                }
                // The plan itself: newest notes page (notes=N/notesSince),
                // counts; its field-edit trail only with includeBodies=true
                // (plan editHistory/notes are not inlined on work list plan=).
                RecordShape plan_shape = *record_shape;
                plan_shape.with_edit_history = *include_bodies;
                auto plan_notes = load_notes(deps.db, "plan", (*detail)->plan.plan_id, plan_shape.notes);
                if (!plan_notes)
                {
                    return std::unexpected(std::move(plan_notes).error());
                }
                nlohmann::json plan_out = plan_json((*detail)->plan, *plan_notes, plan_shape);
                plan_out["counts"] = nlohmann::json{
                    {"notes", plan_notes->total},
                    {"editHistory", field_edits_only((*detail)->plan.edit_history).size()},
                };
                nlohmann::json questions = nlohmann::json::array();
                for (const auto& question : (*detail)->questions)
                {
                    if (question.status == "open")
                    {
                        text += "  ? [" + question.status + "] " + question.title + " (" + question.question_id + ")\n";
                    }
                    questions.push_back(question_json(question));
                }
                return respond(
                    std::move(text),
                    nlohmann::json{
                        {"plan", std::move(plan_out)},
                        {"links", links_json((*detail)->links)},
                        {"tasks", tasks},
                        {"questions", questions}});
            }

            auto provenance = resolve_work_scope(deps, arguments, context, /*require_workspace=*/true);
            if (!provenance)
            {
                return std::unexpected(std::move(provenance).error());
            }

            std::optional<std::string> status;
            if (arguments.contains("status") && arguments.at("status").is_string() && !arguments.at("status").get<std::string>().empty())
            {
                status = arguments.at("status").get<std::string>();
            }
            std::optional<std::string> target;
            if (arguments.contains("target") && arguments.at("target").is_string() && !arguments.at("target").get<std::string>().empty())
            {
                target = arguments.at("target").get<std::string>();
            }
            // Previously read nowhere in this action at
            // all: every board-level shape below silently ignored a
            // `goal` argument regardless of what else was passed
            // alongside it (status filtered tasks/plans correctly on its
            // own, but any goal narrowing was dropped on the floor).
            // Named goal_filter, not goal — a `goal` loop variable
            // already shadows that name further down this function.
            std::optional<std::string> goal_filter;
            if (arguments.contains("goal") && arguments.at("goal").is_string() && !arguments.at("goal").get<std::string>().empty())
            {
                goal_filter = arguments.at("goal").get<std::string>();
            }
            // defaults to a generous cap rather than
            // requiring every caller to pass one explicitly, same
            // "default-limit, opt into more" convention search() already
            // uses. Applies to every board-level shape below (goal list,
            // task board, plans overview) — NOT the single-plan detail
            // branch above, whose own tasks/questions are already bounded
            // by that one plan's own size.
            std::int64_t limit = 50;
            if (arguments.contains("limit") && arguments.at("limit").is_number_integer())
            {
                limit = std::max<std::int64_t>(1, arguments.at("limit").get<std::int64_t>());
            }
            // pages past the first N
            // of whichever board-level array `limit` above already bounds;
            // see page_items' own comment.
            std::int64_t offset = 0;
            if (arguments.contains("offset") && arguments.at("offset").is_number_integer())
            {
                offset = std::max<std::int64_t>(0, arguments.at("offset").get<std::int64_t>());
            }

            // "target" doubles as two different things: a
            // work_link target_id filter for the task board (its original
            // meaning, e.g. target="<file_id>") and, from here on, an
            // entity-kind selector for listing goals specifically, since
            // goal rows had no list path of their own at all —
            // work(list, target="goal") used to fall straight into the
            // task-filter branch below and come back {"tasks":[]}, the
            // wrong shape entirely, not just an empty result. A literal
            // "goal"/"goals" value is recognized before it ever reaches
            // list_tasks's target_id filter — no real target_id will ever
            // collide with that literal, so this is unambiguous.
            if (target && (*target == "goal" || *target == "goals"))
            {
                auto goals_read = read_goals(deps, provenance->workspace_id);
                if (!goals_read)
                {
                    return std::unexpected(make_internal_error(goals_read.error().message));
                }
                keep_updated_since(goals_read->goals, board_since);
                auto goals = &goals_read->goals;
                const std::int64_t goal_total = static_cast<std::int64_t>(goals->size());
                const bool goals_truncated = page_items(*goals, limit, offset);
                std::string text;
                nlohmann::json goals_json_array = nlohmann::json::array();
                for (const auto& goal : *goals)
                {
                    auto row = goal_json(deps.db, goal);
                    text += goal_line(goal, row);
                    goals_json_array.push_back(std::move(row));
                }
                if (text.empty())
                {
                    text = "no goals in this workspace yet — create one with work(action=\"goal\")\n";
                }
                apply_projection(goals_json_array, kGoalCompactFields);
                // One canonical envelope always, empty
                // arrays included — this used to answer {"goals":[...]}
                // alone, a different shape from every other board-level
                // query, so an empty match here was indistinguishable
                // from "target isn't a real filter at all" without
                // inspecting which keys came back.
                nlohmann::json result{
                    {"goals", goals_json_array}, {"plans", nlohmann::json::array()},
                    {"tasks", nlohmann::json::array()}, {"questions", nlohmann::json::array()}};
                if (goals_truncated)
                {
                    result["truncated"] = true;
                    result["total"] = goal_total;
                }
                return respond(std::move(text), std::move(result));
            }

            // target="changes" lists
            // the thin change rows (born gated from an attestation, landed by
            // the guarded ff-only merge), newest first, each joined with its
            // task title, plan, resolved goal + stage, the attestation
            // one-liner and the build job id. Filters: `goal`, `stage`,
            // `plan` (an id or a doc-number ordinal), `status` gated|landed.
            if (changes_target)
            {
                ChangeFilter filter;
                filter.workspace_id = provenance->workspace_id;
                filter.goal_id = goal_filter.value_or("");
                filter.status = status.value_or("");
                if (!filter.status.empty() && filter.status != "gated" && filter.status != "landed")
                {
                    return std::unexpected(Error{
                        .code = ErrorCode::InvalidParams,
                        .message = "work(action=\"list\", target=\"changes\"): `status` is gated | landed -- got `" + filter.status + "`",
                    });
                }
                filter.stage_id = optional_field<std::string>(arguments, "stage", std::string{}).value_or(std::string{});
                if (!plan.empty())
                {
                    auto resolved_plan = resolve_plan_argument(deps, plan);
                    if (!resolved_plan)
                    {
                        return std::unexpected(std::move(resolved_plan).error());
                    }
                    filter.plan_id = *resolved_plan;
                }
                std::int64_t change_total = 0;
                auto changes = read_changes(deps.db, filter, limit + 1, offset, &change_total);
                if (!changes)
                {
                    return std::unexpected(make_internal_error(changes.error().message));
                }
                const bool changes_truncated = static_cast<std::int64_t>(changes->size()) > limit;
                if (changes_truncated)
                {
                    changes->resize(static_cast<std::size_t>(limit));
                }
                std::string text;
                nlohmann::json changes_json_array = nlohmann::json::array();
                for (auto& change : *changes)
                {
                    text += "change [" + change.at("status").get<std::string>() + "] " + change.at("headSha").get<std::string>().substr(0, 12) +
                        " (" + change.at("changeId").get<std::string>() + ")";
                    if (change.contains("task"))
                    {
                        text += " — " + change.at("task").at("title").get<std::string>();
                    }
                    text += "\n";
                    changes_json_array.push_back(std::move(change));
                }
                if (text.empty())
                {
                    text = "no changes match\n";
                }
                nlohmann::json result{
                    {"goals", nlohmann::json::array()}, {"plans", nlohmann::json::array()},
                    {"tasks", nlohmann::json::array()}, {"questions", nlohmann::json::array()},
                    {"changes", std::move(changes_json_array)}};
                if (changes_truncated)
                {
                    result["truncated"] = true;
                    result["total"] = change_total;
                }
                return respond(std::move(text), std::move(result));
            }

            // `status` alone used to always mean "the task
            // board" regardless of the actual value, which is why
            // status="active" (or any other plan-only status word) came
            // back completely empty even with active plans sitting right
            // there: it was querying TASKS for a status no task can ever
            // hold, on the wrong query variant entirely. draft/active/
            // superseded/abandoned only ever describe a PLAN's status
            // (task.status's own vocabulary is pending/in_progress/
            // blocked/done/cancelled/deferred) — recognized here the same way
            // target="goal" is recognized as an entity-kind selector
            // above, so a plan-shaped status routes to the PLANS board
            // even with no explicit target. `target="plan"/"plans"` says
            // so explicitly too (symmetric with target="goal"), which
            // also disambiguates the one status word ("done") shared by
            // both vocabularies.
            const bool explicit_plan_target = target && (*target == "plan" || *target == "plans");
            const bool plan_only_status =
                status && (*status == "draft" || *status == "active" || *status == "superseded" || *status == "abandoned");
            if (explicit_plan_target || (plan_only_status && !target))
            {
                auto plans = Storage::list_plans(
                    deps.db, provenance->workspace_id, status.value_or(""), goal_filter.value_or(""));
                if (!plans)
                {
                    return std::unexpected(make_internal_error(plans.error().message));
                }
                keep_updated_since(*plans, board_since);
                const std::int64_t plan_total = static_cast<std::int64_t>(plans->size());
                const bool plans_truncated = page_items(*plans, limit, offset);
                std::string text;
                nlohmann::json plans_json_array = nlohmann::json::array();
                for (const auto& overview : *plans)
                {
                    text += plan_line(overview);
                    auto notes = row_notes("plan", overview.plan_id);
                    if (!notes)
                    {
                        return std::unexpected(std::move(notes).error());
                    }
                    plans_json_array.push_back(plan_json(overview, *notes, row_shape));
                }
                if (text.empty())
                {
                    text = "no matching plans\n";
                }
                apply_projection(plans_json_array, {"planId", "title", "status", "taskTotal", "taskDone", "updatedAt"});
                // Same canonical envelope as every other
                // board-level branch here.
                nlohmann::json result{
                    {"goals", nlohmann::json::array()}, {"plans", plans_json_array},
                    {"tasks", nlohmann::json::array()}, {"questions", nlohmann::json::array()}};
                if (plans_truncated)
                {
                    result["truncated"] = true;
                    result["total"] = plan_total;
                }
                return respond(std::move(text), std::move(result));
            }

            // status/target queries are TASK boards ("everything blocked",
            // "everything touching this file"); with neither, the board is
            // the PLANS overview.
            if (status || target)
            {
                auto tasks = Storage::list_tasks(
                    deps.db, provenance->workspace_id,
                    Storage::TaskFilter{
                        .plan_id = std::nullopt, .status = status, .target_id = target, .goal_id = goal_filter});
                if (!tasks)
                {
                    return std::unexpected(make_internal_error(tasks.error().message));
                }
                // work list status=done supports
                // a self-closed filter/badge. The badge half is
                // task_json's own selfClosed field, on every task
                // unconditionally; this is the filter half, an explicit
                // opt-in narrowing (e.g. work(list, status="done",
                // selfClosed=true) — the ledger review query).
                // Applied BEFORE cap_to_limit below so `total`/`truncated`
                // describe the FILTERED set, not the whole board.
                if (arguments.contains("selfClosed") && arguments.at("selfClosed").is_boolean())
                {
                    const bool want_self_closed = arguments.at("selfClosed").get<bool>();
                    std::erase_if(*tasks, [want_self_closed](const Storage::TaskOverview& task) {
                        auto closed_by = closed_by_session_id(task.links);
                        const bool self_closed = closed_by.has_value() && is_self_closed(task.links, *closed_by);
                        return self_closed != want_self_closed;
                    });
                }
                keep_updated_since(*tasks, board_since);
                const std::int64_t task_total = static_cast<std::int64_t>(tasks->size());
                const bool tasks_truncated = page_items(*tasks, limit, offset);
                std::string text;
                nlohmann::json tasks_json_array = nlohmann::json::array();
                for (const auto& task : *tasks)
                {
                    text += task_line(task, /*clip_note=*/!record_shape->full_text);
                    auto notes = row_notes("task", task.task_id);
                    if (!notes)
                    {
                        return std::unexpected(std::move(notes).error());
                    }
                    tasks_json_array.push_back(task_json(task, *notes, row_shape));
                }
                if (text.empty())
                {
                    text = "no matching tasks\n";
                }
                apply_projection(tasks_json_array, {"taskId", "title", "status", "priority", "updatedAt"});
                // Same canonical envelope as the goal-list
                // branch above — dropping status/target for the plans
                // overview must not return a COMPLETELY different shape
                // ({goals,plans} vs {tasks}), or "empty because nothing
                // matched" and "empty because the filter combo landed on
                // a different branch" would be indistinguishable from the
                // response shape alone.
                nlohmann::json result{
                    {"goals", nlohmann::json::array()}, {"plans", nlohmann::json::array()},
                    {"tasks", tasks_json_array}, {"questions", nlohmann::json::array()}};
                if (tasks_truncated)
                {
                    result["truncated"] = true;
                    result["total"] = task_total;
                }
                return respond(std::move(text), std::move(result));
            }

            // Threading goal_filter here too means a bare
            // `goal=<id>` (no status, no target) actually narrows the
            // overview's plans array as its own doc always claimed it
            // did, rather than being silently accepted and ignored.
            auto plans = Storage::list_plans(deps.db, provenance->workspace_id, "", goal_filter.value_or(""));
            if (!plans)
            {
                return std::unexpected(make_internal_error(plans.error().message));
            }
            // The plans `goal` holds, captured BEFORE the
            // `since` window drops any: a question's goal membership is its
            // plan's, not whether that plan itself changed recently.
            std::vector<std::string> goal_plan_ids;
            for (const auto& overview : *plans)
            {
                goal_plan_ids.push_back(overview.plan_id);
            }
            keep_updated_since(*plans, board_since);
            // questions have no board of their own, so the
            // bare overview under `since` is the one place they appear: the
            // questions changed in the window, narrowed by `goal` to the
            // plans that goal holds (loose questions drop out with it).
            std::vector<Storage::QuestionRow> changed_questions;
            if (board_since)
            {
                auto questions = Storage::list_questions(deps.db, provenance->workspace_id, Storage::QuestionFilter{});
                if (!questions)
                {
                    return std::unexpected(make_internal_error(questions.error().message));
                }
                changed_questions = std::move(*questions);
                keep_updated_since(changed_questions, board_since);
                if (goal_filter)
                {
                    std::erase_if(changed_questions, [&](const Storage::QuestionRow& question) {
                        return std::find(goal_plan_ids.begin(), goal_plan_ids.end(), question.plan_id) == goal_plan_ids.end();
                    });
                }
            }
            const std::int64_t plan_total = static_cast<std::int64_t>(plans->size());
            const bool plans_truncated = page_items(*plans, limit, offset);
            const bool questions_truncated = page_items(changed_questions, limit, offset);
            // The overview board leads with the goal tier — the
            // milestone context the plans live inside. Not capped by the
            // same `limit` in practice (a workspace's goal count stays
            // small — it's the milestone header, not the primary payload
            // targets), but cap_to_limit is a no-op below
            // its threshold anyway, so this costs nothing to leave honest
            // for the pathological case too.
            auto goals_read = read_goals(deps, provenance->workspace_id);
            if (!goals_read)
            {
                return std::unexpected(make_internal_error(goals_read.error().message));
            }
            keep_updated_since(goals_read->goals, board_since);
            auto goals = &goals_read->goals;
            const bool goals_truncated = cap_to_limit(*goals, limit);
            std::string text;
            nlohmann::json goals_json_array = nlohmann::json::array();
            for (const auto& goal : *goals)
            {
                auto row = goal_json(deps.db, goal);
                if (goal.status == "planned" || goal.status == "current" || goal.status == "frozen")
                {
                    text += goal_line(goal, row);
                }
                goals_json_array.push_back(std::move(row));
            }
            nlohmann::json plans_json_array = nlohmann::json::array();
            for (const auto& overview : *plans)
            {
                text += plan_line(overview);
                auto notes = row_notes("plan", overview.plan_id);
                if (!notes)
                {
                    return std::unexpected(std::move(notes).error());
                }
                plans_json_array.push_back(plan_json(overview, *notes, row_shape));
            }
            nlohmann::json questions_json_array = nlohmann::json::array();
            for (const auto& question : changed_questions)
            {
                text += "? [" + question.status + "] " + question.title + " (" + question.question_id + ")\n";
                questions_json_array.push_back(question_json(question));
            }
            if (text.empty())
            {
                text = "no plans in this workspace yet — create one with work(action=\"plan\")\n";
            }
            apply_projection(goals_json_array, kGoalCompactFields);
            apply_projection(plans_json_array, {"planId", "title", "status", "taskTotal", "taskDone", "updatedAt"});
            // Same canonical envelope as the other two
            // board-level branches above.
            nlohmann::json result{
                {"plans", plans_json_array}, {"goals", goals_json_array},
                {"tasks", nlohmann::json::array()}, {"questions", questions_json_array}};
            if (plans_truncated || goals_truncated || questions_truncated)
            {
                result["truncated"] = true;
                result["total"] = plan_total;
            }
            return respond(std::move(text), std::move(result));
        }

        // The Status Ledger successor as markdown — one aggregation, two
        // renderings: this text IS the dashboard page's content and
        // the optional generated vault file, byte-identical.
        // The releases strip: one line
        // per goal, read from the same goal / stage / gate rows `list
        // target=goals` shows (no storage of its own). Placed BEFORE the plan
        // sections. Empty string when the workspace has no goal.
        //   - <title> · <tag|untagged> · <lifecycle> · stages P/N passed · gates G/T green · plans D/T done
        // `gates` counts the release-scope gates plus one synthesized
        // 'stage passed' roll-up per stage (the figure the release page shows).
        [[nodiscard]] std::string render_releases_strip(const GoalsRead& read)
        {
            if (read.goals.empty())
            {
                return {};
            }
            std::string out = "## Releases\n";
            for (const auto& goal : read.goals)
            {
                std::int64_t stages_passed = 0;
                for (const auto& stage : goal.stages)
                {
                    if (stage.status == "passed")
                    {
                        ++stages_passed;
                    }
                }
                std::int64_t gates_green = 0;
                for (const auto& gate : goal.gates)
                {
                    if (Storage::gate_state_passes(gate.state))
                    {
                        ++gates_green;
                    }
                }
                for (const auto& passed : goal.stage_passed)
                {
                    if (passed.state == "green")
                    {
                        ++gates_green;
                    }
                }
                const auto gates_total = static_cast<std::int64_t>(goal.gates.size() + goal.stage_passed.size());
                out += "- " + goal.title + " · " + (goal.tag.empty() ? std::string("untagged") : goal.tag) + " · " +
                       lifecycle_label(goal.status) + " · stages " + std::to_string(stages_passed) + "/" +
                       std::to_string(goal.stages.size()) + " passed · gates " + std::to_string(gates_green) + "/" +
                       std::to_string(gates_total) + " green · plans " + std::to_string(goal.plan_done) + "/" +
                       std::to_string(goal.plan_total) + " done\n";
            }
            if (!read.tip_note.empty())
            {
                out += "> release tip unresolved (tip gates read unknown): " + read.tip_note + "\n";
            }
            out += "\n";
            return out;
        }

        [[nodiscard]] std::string render_ledger_markdown(const Storage::Ledger& ledger, const std::string& releases_strip = {})
        {
            std::string out = "# Status Ledger (generated)\n\n"
                              "> GENERATED by Kaarne `work(action=\"ledger\")` — do not hand-edit; regenerate instead.\n\n";
            out += releases_strip;
            for (const auto& entry : ledger.plans)
            {
                out += "## " + entry.plan.title + " — " + entry.plan.status;
                if (entry.plan.task_total > 0)
                {
                    out += " (" + std::to_string(entry.plan.task_done) + "/" + std::to_string(entry.plan.task_total) + ")";
                }
                out += "\n";
                if (!entry.plan.doc_path.empty())
                {
                    out += "doc: " + entry.plan.doc_path + "\n";
                }
                if (!entry.plan.superseded_by.empty())
                {
                    out += "superseded by: " + entry.plan.superseded_by + "\n";
                }
                for (const auto& task : entry.open_tasks)
                {
                    out += "- " + task_line(task);
                }
                // Unruled questions sit right under their plan's
                // open tasks — the ledger is where the human looks, and
                // an open question is precisely a "needs the human" row.
                for (const auto& question : entry.open_questions)
                {
                    out += "- ? " + question.title + " (" + question.question_id.substr(0, 8) + "…, awaiting ruling)\n";
                }
                out += "\n";
            }
            if (!ledger.open_todos.empty())
            {
                out += "## Loose todos\n";
                for (const auto& task : ledger.open_todos)
                {
                    out += "- " + task_line(task);
                }
            }
            if (!ledger.open_loose_questions.empty())
            {
                out += "## Open questions to the team\n";
                for (const auto& question : ledger.open_loose_questions)
                {
                    out += "- ? " + question.title + " (" + question.question_id.substr(0, 8) + "…, awaiting ruling)\n";
                }
            }
            return out;
        }

        std::expected<nlohmann::json, Error> handle_work_ledger_action(
            ToolDeps& deps, const nlohmann::json& arguments, const CallContext& context)
        {
            // The ledger is the whole workspace's generated
            // status document with no date window. It used to ignore `since`
            // silently; refused until a since-filtered ledger is designed.
            if (arguments.contains("since"))
            {
                return std::unexpected(make_invalid_params(
                    "work(action=\"ledger\") does not take `since` -- the ledger is always the whole workspace; for what "
                    "changed in a window use work(action=\"list\", since=...)"));
            }
            auto provenance = resolve_work_scope(deps, arguments, context, /*require_workspace=*/true);
            if (!provenance)
            {
                return std::unexpected(std::move(provenance).error());
            }

            auto ledger = Storage::work_ledger(deps.db, provenance->workspace_id);
            if (!ledger)
            {
                return std::unexpected(make_internal_error(ledger.error().message));
            }
            // A workspace with no goal never resolves the release tip (no git spawn).
            auto any_goal = Storage::list_goals(deps.db, provenance->workspace_id);
            if (!any_goal)
            {
                return std::unexpected(make_internal_error(any_goal.error().message));
            }
            std::string releases_strip;
            if (!any_goal->empty())
            {
                auto goals = read_goals(deps, provenance->workspace_id);
                if (!goals)
                {
                    return std::unexpected(std::move(goals).error());
                }
                releases_strip = render_releases_strip(*goals);
            }
            std::string markdown = render_ledger_markdown(*ledger, releases_strip);

            const auto write_to = optional_field<std::string>(arguments, "writeTo", std::string{}).value_or(std::string{});
            bool written = false;
            if (!write_to.empty())
            {
                // The transport rule, in-handler because only
                // THIS argument touches the local filesystem — the action
                // itself stays transport-agnostic.
                if (context.transport == CallContext::Transport::Http)
                {
                    return std::unexpected(Error{
                        .code = ErrorCode::InvalidParams,
                        .message = "work: `writeTo` writes the operator's local filesystem, so it is stdio-only — call without "
                                   "`writeTo` and write the returned markdown yourself",
                    });
                }
                const auto path = path_from_utf8(write_to);
                // Kaarne never writes into a human-authored doc (a hard
                // rule): an existing target must already be
                // a generated ledger before it is overwritten.
                std::error_code exists_ec;
                if (std::filesystem::exists(path, exists_ec))
                {
                    std::ifstream existing(path, std::ios::binary);
                    std::string first_lines(512, '\0');
                    existing.read(first_lines.data(), static_cast<std::streamsize>(first_lines.size()));
                    first_lines.resize(static_cast<std::size_t>(existing.gcount()));
                    // The marker render_ledger_markdown writes; a file without
                    // it is refused like a human-authored doc.
                    if (first_lines.find("GENERATED by Kaarne") == std::string::npos)
                    {
                        return std::unexpected(Error{
                            .code = ErrorCode::InvalidParams,
                            .message = "work: refusing to overwrite `" + write_to +
                                       "` — it exists and is not a Kaarne-generated ledger (Kaarne never writes into a "
                                       "human-authored doc)",
                        });
                    }
                }
                std::ofstream file(path, std::ios::binary | std::ios::trunc);
                if (!file)
                {
                    return std::unexpected(make_internal_error("work: could not open `" + write_to + "` for writing"));
                }
                file << markdown;
                if (!file.good())
                {
                    return std::unexpected(make_internal_error("work: writing `" + write_to + "` failed"));
                }
                written = true;
            }

            nlohmann::json structured{{"written", written}};
            if (written)
            {
                structured["writeTo"] = write_to;
            }
            return tool_result(std::move(markdown), std::move(structured));
        }
    } // namespace

    void set_release_tip_test_hooks_for_test(std::optional<ReleaseTipTestHooks> hooks)
    {
        std::lock_guard lock(g_release_tip_hooks_mutex);
        g_release_tip_hooks = std::move(hooks);
    }

    // The body of
    // the tool's `ask` from "parse the drafts" to "route the questions", moved here
    // unchanged so POST /api/work/questions poses a question through the same code.
    std::expected<std::vector<AskedQuestion>, Error> ask_questions(
        ToolDeps& deps, const nlohmann::json& arguments, const AskQuestionsTarget& target)
    {
        std::vector<DraftAttachmentReport> attachment_reports;
        auto questions = parse_question_drafts(arguments, deps.own_agent_session_id.has_value(), target.attachment_paths, attachment_reports);
        if (!questions)
        {
            return std::unexpected(std::move(questions).error());
        }
        if (questions->empty())
        {
            return std::unexpected(Error{
                .code = ErrorCode::InvalidParams,
                .message = "work(action=\"ask\") requires a non-empty `questions` array (each entry: title, body?, options?, anchor?, priority?, links?)",
            });
        }
        const std::string& plan = target.plan_id;
        const Storage::WorkProvenance provenance{
            .workspace_id = target.workspace_id, .author_id = target.principal_id, .repo_id = target.repo_id};
        // Each question's tier is the asker's
        // proposal (default 1 for an agent session, 2 for a human/operator) raised, never lowered, by the daemon rule -- the governing
        // chart's questionClasses[].matches, or the default list when no chart governs --
        // and ruled_by_node is the chart node whose rules[] cover the final tier (the user
        // when no node does, at tier 3, and with no chart).
        std::int64_t question_workspace_id = provenance.workspace_id;
        if (!plan.empty())
        {
            auto plan_workspace = work_entity_workspace_id(deps.db, "plan", plan);
            if (!plan_workspace)
            {
                return std::unexpected(std::move(plan_workspace).error());
            }
            question_workspace_id = *plan_workspace;
        }
        std::vector<QuestionRoute> routes = tier_question_drafts(*questions, question_workspace_id, [&](const Storage::QuestionDraft& draft) {
            return governing_chart_for_question(deps, question_workspace_id, plan, draft.links);
        });
        // After tiering (parse_question_drafts's own comment).
        fold_dropped_attachment_lines(*questions, attachment_reports);
        // create_questions
        // is a plain W site (already Transaction::begin-wrapped
        // internally) — wrap the one call in a single submit() job.
        //
        // The
        // result IS needed (question ids feed the response below) —
        // release dispatch_mutex_ around JUST the wait, same
        // safe-minimum fix as every other real .get() in this file.
        std::expected<std::vector<std::string>, Error> result;
        {
            UnlockForSlowIo unlocked(deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms);
            result = deps.write_queue
                         .submit([&](Storage::Database& db) {
                             return Storage::create_questions(
                                 db, plan.empty() ? std::nullopt : std::optional<std::string_view>(plan), *questions, provenance);
                         })
                         .get();
        }
        if (!result)
        {
            return std::unexpected(Error{.code = ErrorCode::InvalidParams, .message = "work: " + result.error().message});
        }
        embed_new_work(deps);
        link_questions_raised_by(deps, *result);
        std::vector<AskedQuestion> asked;
        asked.reserve(result->size());
        for (std::size_t i = 0; i < result->size(); ++i)
        {
            routes[i].question_id = (*result)[i];
            AskedQuestion question;
            question.question_id = (*result)[i];
            question.tier = routes[i].tier;
            question.tier_source = routes[i].tier_source;
            question.ruled_by_node = routes[i].node;
            if (i < attachment_reports.size())
            {
                question.attachments_given = attachment_reports[i].given;
                question.dropped_attachments = std::move(attachment_reports[i].dropped);
            }
            asked.push_back(std::move(question));
        }
        route_questions(deps, routes);
        return asked;
    }

    std::expected<RetierQuestionResult, Error> retier_question(
        ToolDeps& deps, std::string_view question_id, int tier, std::optional<std::int64_t> principal_id)
    {
        if (tier < 1 || tier > 3)
        {
            return std::unexpected(Error{.code = ErrorCode::InvalidParams, .message = "work: `tier` is the integer 1, 2 or 3"});
        }
        const std::string id(question_id);
        auto current = Storage::get_question(deps.db, id);
        if (!current)
        {
            return std::unexpected(make_internal_error(current.error().message));
        }
        if (!*current)
        {
            return std::unexpected(Error{.code = ErrorCode::InvalidParams, .message = "work: no question with id `" + id + "`"});
        }
        // The new ruling node comes from the governing chart (the user when none, at tier 3, or when no node's
        // rules cover it), after the class of the new tier that matches the question's own text (ruledBy, tell).
        auto governing = governing_chart_for_question(deps, (*current)->workspace_id, (*current)->plan_id, (*current)->links);
        const Storage::OrgChart* chart = governing ? &governing->chart : nullptr;
        const auto ruler =
            Storage::org_question_ruler(chart, tier, (*current)->title, (*current)->body, link_texts_for_tier_rule((*current)->links));
        std::expected<void, Error> retiered;
        {
            UnlockForSlowIo unlocked(deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms);
            retiered = deps.write_queue
                           .submit([&](Storage::Database& db) { return Storage::update_question_tier(db, id, tier, ruler.node, principal_id); })
                           .get();
        }
        if (!retiered)
        {
            return std::unexpected(Error{.code = ErrorCode::InvalidParams, .message = "work: " + retiered.error().message});
        }
        QuestionRoute route;
        route.question_id = id;
        route.workspace_id = (*current)->workspace_id;
        route.title = (*current)->title;
        route.tier = tier;
        route.tier_source = "human";
        route.reason = "Re-tiered to tier " + std::to_string(tier) + " by a human";
        route.node = ruler.node;
        route.chart_id = governing ? governing->row.chart_id : 0;
        route.tell_nodes = ruler.tell_nodes;
        route_questions(deps, {route});
        return RetierQuestionResult{.tier = tier, .ruled_by_node = ruler.node};
    }

    std::expected<RuleQuestionResult, Error> rule_question(
        ToolDeps& deps,
        std::string_view question_id,
        const std::string& answer_text,
        std::optional<std::int64_t> chosen_option,
        std::optional<std::int64_t> principal_id,
        std::optional<std::string> chosen_proposal_id,
        const std::string& ruling_note,
        const RulingAttachments& attachments)
    {
        std::string id(question_id);
        auto kind = expand_work_id(deps.db, id, "question");
        if (!kind) { return std::unexpected(kind.error()); }
        auto existing = Storage::get_question(deps.db, id);
        if (!existing)
        {
            return std::unexpected(make_internal_error(existing.error().message));
        }
        if (!*existing)
        {
            return std::unexpected(Error{.code = ErrorCode::InvalidParams, .message = "work: no question with id `" + id + "`"});
        }

        std::string chosen_label;
        if (chosen_option)
        {
            // Bounds against the stored options — the tool owns the JSON
            // shape storage deliberately doesn't parse.
            auto options = nlohmann::json::parse(
                (*existing)->options_json.empty() ? "[]" : (*existing)->options_json, nullptr, false);
            if (options.is_discarded() || !options.is_array() || *chosen_option < 0 ||
                *chosen_option >= static_cast<std::int64_t>(options.size()))
            {
                return std::unexpected(Error{
                    .code = ErrorCode::InvalidParams,
                    .message = "work: chosenOption " + std::to_string(*chosen_option) + " is out of range for this question's options",
                });
            }
            chosen_label = options[static_cast<std::size_t>(*chosen_option)].value("label", "");
        }

        // Accepting a proposal — found among the question's OWN
        // proposals (get_question already fetched them, so no extra
        // query). Storage re-validates the ownership FK-style; this lookup
        // is what lets the tool resolve the accept-as-is answer text and
        // narrate attribution in the decision memory below.
        std::string chosen_proposal_body;
        std::optional<std::int64_t> chosen_proposal_author;
        std::size_t chosen_proposal_images = 0; // They show with the ruling, on the proposal
        if (chosen_proposal_id && !chosen_proposal_id->empty())
        {
            auto found = std::find_if(
                (*existing)->proposals.begin(), (*existing)->proposals.end(),
                [&](const Storage::ProposalRow& p) { return p.proposal_id == *chosen_proposal_id; });
            if (found == (*existing)->proposals.end())
            {
                return std::unexpected(Error{
                    .code = ErrorCode::InvalidParams,
                    .message = "work: no proposal `" + *chosen_proposal_id + "` on question `" + id + "`",
                });
            }
            chosen_proposal_body = found->body;
            chosen_proposal_author = found->author_id;
            chosen_proposal_images = found->attachments.size();
        }
        // Accept-as-is: no free-text answer given, so the proposal's own
        // body becomes the ruling verbatim. Any answer_text always wins —
        // the admin's synthesis, whether or not it drew on the proposal.
        std::string final_answer = answer_text.empty() && !chosen_proposal_body.empty() ? chosen_proposal_body : answer_text;
        // A refused image is one visible
        // "[attachment not delivered: ...]" line on the stored answer, so the
        // reader of the ruling knows a picture was meant to be there. Folded
        // AFTER the accept-as-is choice (a marker must never count as the
        // admin's own text and displace the proposal's), and never onto a
        // ruling that has no substance of its own: an empty answer with no
        // chosen option stays empty, so the store's refusal stands.
        //
        // Folded inside the write job below, because which
        // entries are refused is only known there -- a file over the slot's
        // cap is one of them. `dropped` = the caller's entries, then those.
        const bool answer_takes_markers = !final_answer.empty() || chosen_option;
        std::vector<channel_attachments::DroppedChannelAttachment> dropped; // set by the job when the ruling is written

        // answer_question is an
        // RW-hybrid — wrap the one call in a single submit()
        // job.
        //
        // The result
        // is needed for the response — release dispatch_mutex_ around JUST
        // the wait.
        {
            std::expected<void, Error> ruled;
            {
                UnlockForSlowIo unlocked(deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms);
                ruled = deps.write_queue
                            .submit([&](Storage::Database& db) -> std::expected<void, Error> {
                                // The ruling and its images are ONE write:
                                // the new files appended, the removed n dropped, or nothing.
                                //
                                // A re-answer keeps the ruling's images, so the 6 of
                                // the cap are the ones that STAY (every stored n not in `remove`)
                                // plus the new ones; a file past that is dropped with its line.
                                // Counted here, on the writer's connection inside the ruling's own
                                // transaction (BEGIN IMMEDIATE), not from `existing` above: that
                                // was read before the dispatch lock was released for this wait, and
                                // two re-answers that each saw room would both append. Everything
                                // is worked out in locals and handed out only on success -- a BUSY
                                // retry runs this job again.
                                std::vector<channel_attachments::DroppedChannelAttachment> refused = attachments.dropped;
                                std::vector<Storage::ChannelAttachmentInput> fitting; // filled only when the cap cuts
                                const std::vector<Storage::ChannelAttachmentInput>* files = &attachments.files;
                                std::optional<Storage::Transaction> own_transaction;
                                if (!attachments.files.empty())
                                {
                                    if (!db.in_transaction())
                                    {
                                        auto begun = Storage::Transaction::begin(db);
                                        if (!begun)
                                        {
                                            return std::unexpected(begun.error());
                                        }
                                        own_transaction.emplace(std::move(*begun));
                                    }
                                    auto stored = Storage::list_question_attachments(db, id);
                                    if (!stored)
                                    {
                                        return std::unexpected(stored.error());
                                    }
                                    const std::size_t room = question_attachments::slot_room(
                                        *stored, Storage::QuestionAttachmentSlot::Ruling, std::string_view{}, attachments.remove);
                                    if (room < attachments.files.size())
                                    {
                                        for (auto& entry : question_attachments::over_cap(attachments.files, room))
                                        {
                                            refused.push_back(std::move(entry));
                                        }
                                        fitting.reserve(room);
                                        for (std::size_t i = 0; i < room; ++i)
                                        {
                                            fitting.push_back(attachments.files[i]);
                                        }
                                        files = &fitting;
                                    }
                                }
                                std::string stored_answer = answer_takes_markers
                                    ? channel_attachments::fold_dropped_markers(final_answer, refused)
                                    : final_answer;
                                if (auto written = Storage::answer_question(
                                        db, id, stored_answer, chosen_option, principal_id,
                                        chosen_proposal_id ? std::optional<std::string_view>(*chosen_proposal_id) : std::nullopt,
                                        *files, attachments.remove);
                                    !written)
                                {
                                    return written;
                                }
                                if (own_transaction)
                                {
                                    if (auto committed = own_transaction->commit(); !committed)
                                    {
                                        return committed;
                                    }
                                }
                                final_answer = std::move(stored_answer);
                                dropped = std::move(refused);
                                return {};
                            })
                            .get();
            }
            if (!ruled)
            {
                return std::unexpected(Error{.code = ErrorCode::InvalidParams, .message = "work: " + ruled.error().message});
            }
        }

        // The ruling's images as they stand after the
        // write -- a re-answer keeps the earlier ones, so "none sent now" does
        // not mean "none". One read of the question, and only when the ruling
        // can have any (sent now, or there before).
        std::vector<Storage::QuestionAttachmentRecord> ruling_images;
        if (!attachments.files.empty() || !(*existing)->answer_attachments.empty())
        {
            if (auto after = Storage::get_question(deps.db, id); after && *after)
            {
                ruling_images = (*after)->answer_attachments;
            }
            else
            {
                std::cerr << "Kaarne: ruling image read-back failed for question " << id << "; the answer stands either way" << std::endl;
            }
        }
        const std::size_t question_images = (*existing)->attachments.size();

        // The auto-decision (the third trigger) with
        // supersession on re-answer: the question's previous
        // non-superseded `produced` decision, if any, is what this
        // ruling replaces. Best-effort after the answer is durable —
        // the standing don't-fail-the-write-over-a-side-effect rule.
        RuleQuestionResult result{.title = (*existing)->title, .decision_memory_id = std::nullopt};
        result.answer_attachments = ruling_images;
        result.dropped_attachments = std::move(dropped);
        const auto write_decision = [&]() -> std::expected<std::string, Error> {
            std::optional<std::string> supersedes;
            // Prepared+bound in
            // WorkStore. Read into `supersedes` and the
            // statement finalized at the end of this block -- a re-ruling's
            // lookup returns a row, and that stepped cursor's WAL read
            // snapshot on deps.db must not survive into the remember() and
            // embed_memories() below.
            {
                auto prior = Storage::prepare_question_prior_decision_query(deps.db, id);
                if (!prior)
                {
                    return std::unexpected(prior.error());
                }
                auto prior_row = prior->step();
                if (!prior_row)
                {
                    return std::unexpected(prior_row.error());
                }
                if (*prior_row)
                {
                    supersedes = prior->column_text(0);
                }
            }

            std::string body = final_answer;
            if (!chosen_label.empty())
            {
                body += (body.empty() ? "" : "\n") + std::string("chosen: ") + chosen_label;
            }
            // The attribution a bare accepted_proposal_id column
            // can't narrate on its own — who proposed the text this ruling
            // accepted (verbatim or as a starting point).
            if (chosen_proposal_id && !chosen_proposal_id->empty())
            {
                body += (body.empty() ? "" : "\n") + std::string("accepted proposal ") + *chosen_proposal_id +
                    (chosen_proposal_author ? " (proposed by principal " + std::to_string(*chosen_proposal_author) + ")" : "");
            }
            // An agent ruling cites the node and the chart revision that allowed it.
            if (!ruling_note.empty())
            {
                body += (body.empty() ? "" : "\n") + ruling_note;
            }
            if (!(*existing)->plan_id.empty())
            {
                auto plan = Storage::get_plan(deps.db, (*existing)->plan_id);
                if (plan && *plan)
                {
                    body += (body.empty() ? "" : "\n") + std::string("plan: ") + (*plan)->plan.title;
                }
            }
            // A memory holds no picture, so
            // it says there are some and where: one line, only when the ruling,
            // the question or the accepted proposal carries an image.
            if (!ruling_images.empty() || question_images > 0 || chosen_proposal_images > 0)
            {
                body += (body.empty() ? "" : "\n") + std::string("images: ") + std::to_string(ruling_images.size()) + " on the ruling, " +
                    std::to_string(question_images) + " on the question" +
                    (chosen_proposal_images > 0 ? ", " + std::to_string(chosen_proposal_images) + " on the accepted proposal" : std::string{}) +
                    " (question " + id + ")";
            }
            Storage::MemoryProvenance provenance;
            provenance.workspace_id = (*existing)->workspace_id;
            provenance.author_id = principal_id;
            // Routed through the
            // WriteQueue — mechanical shape change, same behavior. `title`
            // materialized into a named local first, same reasoning as the
            // other Storage::remember call sites in this file.
            const std::string title = "Ruled: " + (*existing)->title;
            // The result is needed (memory_id feeds add_work_links right below,
            // and the response's decisionMemoryId) — release
            // dispatch_mutex_ around JUST the wait.
            std::expected<Storage::RememberResult, Error> remembered;
            {
                UnlockForSlowIo unlocked(deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms);
                remembered = deps.write_queue
                                 .submit([&title, &body, &supersedes, &provenance](Storage::Database& db) {
                                     return Storage::remember(
                                         db, "decision", "", title, body, "work", {},
                                         supersedes ? std::optional<std::string_view>(*supersedes) : std::nullopt, provenance,
                                         /*importance=*/2);
                                 })
                                 .get();
            }
            if (!remembered)
            {
                return std::unexpected(remembered.error());
            }
            // add_work_links is
            // an RW-hybrid — wrap the one call in a single
            // submit() job.
            //
            // The result IS needed — same "gates whether decisionMemoryId
            // populates the response" reasoning as the plan-close site
            // above (handle_work_update_one's own write_decision).
            // Release dispatch_mutex_ around JUST the wait.
            std::expected<void, Error> linked;
            {
                UnlockForSlowIo unlocked(deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms);
                linked = deps.write_queue
                             .submit(
                                 [&](Storage::Database& db) {
                                 return Storage::add_work_links(
                                     db, "question", id,
                                     {Storage::WorkLink{.target_kind = "memory", .target_id = remembered->memory_id, .relation = "produced"}});
                             })
                             .get();
            }
            if (!linked)
            {
                return std::unexpected(linked.error());
            }
            if (deps.provider != nullptr)
            {
                if (auto embedded = Storage::embed_memories(
                        deps.db, *deps.provider, "code", 32, std::string_view(remembered->memory_id), deps.pool, true, &deps.write_queue);
                    !embedded)
                {
                    std::cerr << "Kaarne: embedding ruling decision failed (" << embedded.error().message << ")" << std::endl;
                }
            }
            return remembered->memory_id;
        };
        if (auto written = write_decision(); written)
        {
            result.decision_memory_id = *written;
        }
        else
        {
            std::cerr << "Kaarne: ruling decision write failed (" << written.error().message << "); the answer stands either way" << std::endl;
        }
        // The ruling reaches the
        // session(s) that asked and their leads as a user message (wakes a
        // wait with reason="message"), instead of staying invisible until
        // someone polls work get. Best-effort after the answer is durable,
        // same don't-fail-the-ruling-over-a-side-effect rule as above.
        //
        // The ruling's images ride along
        // (read here, on the connection this function already reads the
        // question through; a read failure delivers the text alone). The
        // accepted proposal's images are not copied onto the ruling, so the
        // message names them instead.
        std::vector<Orchestrator::UserImageAttachment> delivered_images;
        const bool has_asker = std::any_of((*existing)->links.begin(), (*existing)->links.end(), [](const Storage::WorkLink& link) {
            return link.target_kind == "session" && link.relation == "raised_by" && !link.target_id.empty();
        });
        if (has_asker && !ruling_images.empty())
        {
            if (auto loaded = question_attachments::load_images(deps.db, ruling_images); loaded)
            {
                delivered_images = std::move(loaded->images);
            }
            else
            {
                std::cerr << "Kaarne: ruling images could not be read for delivery (" << loaded.error().message << "); the text is delivered"
                          << std::endl;
            }
        }
        const std::string images_note = chosen_proposal_images == 0
            ? std::string{}
            : "images: " + std::to_string(chosen_proposal_images) + " on the accepted proposal -- work(action=\"get\", id=\"" + id +
                "\", saveAttachments=true) writes them to your attachment folder";
        const auto delivery = deliver_question_ruling(
            deps, id, (*existing)->title, (*existing)->links, final_answer, chosen_label, delivered_images, ruling_images.size(), images_note);
        result.notified_sessions = delivery.notified;
        result.skipped_sessions = delivery.skipped;
        // The ruling wakes the asker (its question was ruled) and the asker's lead.
        // Best-effort, after the answer is durable; one `question` event per subject (the question id).
        for (const auto& link : (*existing)->links)
        {
            if (link.target_kind != "session" || link.relation != "raised_by" || link.target_id.empty())
            {
                continue;
            }
            const std::string asker = rotation_head_of(deps.db, link.target_id).value_or(link.target_id);
            const std::string line = "ruling on question " + id + " (asked by " + link.target_id + ")";
            UnlockForSlowIo unlocked(deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms);
            (void)deps.write_queue
                .submit([&](Storage::Database& db) {
                    Storage::wake_session(db, asker, "question", id, line);
                    Storage::wake_lead(db, asker, "question", id, line);
                    return std::expected<void, Error>{};
                })
                .get();
        }
        return result;
    }

    void register_work_tools(std::vector<Server::Tool>& tools)
    {
        // Plan/add/update at Contributor (writes),
        // list/ledger at the Viewer floor (reads). No stdio_only action —
        // ledger's `writeTo` is the one filesystem toucher and it's
        // guarded in-handler so the read stays transport-agnostic.
        // ask/goal at Contributor (posing and
        // milestone-keeping are agent work), answer at MAINTAINER — the
        // one asymmetric gate in the tool (agents pose, humans rule; an
        // agent scribing a chat ruling authenticates as one).
        // propose joins ask/goal at Contributor — any team member's turn
        // to weigh in, the same floor as posing the question in the first
        // place.
        std::vector<Server::ToolAction> work_actions{
            Server::ToolAction{.name = "plan", .min_role = Storage::Role::Contributor, .handler = handle_work_plan_action},
            Server::ToolAction{.name = "add", .min_role = Storage::Role::Contributor, .handler = handle_work_add_action},
            Server::ToolAction{.name = "update", .min_role = Storage::Role::Contributor, .handler = handle_work_update_action},
            Server::ToolAction{.name = "ask", .min_role = Storage::Role::Contributor, .handler = handle_work_ask_action},
            Server::ToolAction{.name = "propose", .min_role = Storage::Role::Contributor, .handler = handle_work_propose_action},
            Server::ToolAction{.name = "answer", .min_role = Storage::Role::Maintainer, .handler = handle_work_answer_action},
            Server::ToolAction{.name = "goal", .min_role = Storage::Role::Contributor, .handler = handle_work_goal_action},
            // stage joins goal at Contributor — organizing a
            // goal's own internal phases/lanes is the same milestone-
            // keeping work as creating the goal itself.
            Server::ToolAction{.name = "stage", .min_role = Storage::Role::Contributor, .handler = handle_work_stage_action},
            // gate creation and an
            // agent's task verdict are Contributor acts; ticking a manual
            // gate and any human verdict check Maintainer inside the handler.
            Server::ToolAction{.name = "gate", .min_role = Storage::Role::Contributor, .handler = handle_work_gate_action},
            Server::ToolAction{.name = "review", .min_role = Storage::Role::Contributor, .handler = handle_work_review_action},
            Server::ToolAction{.name = "list", .handler = handle_work_list_action},
            // Same Viewer floor as list/ledger, no
            // override: a single-row read, no less accessible than the
            // board views that already expose the same data embedded.
            Server::ToolAction{.name = "get", .handler = handle_work_get_action},
            Server::ToolAction{.name = "ledger", .handler = handle_work_ledger_action},
        };

        tools.push_back(Server::Tool{
            .name = "work",
            .description = "Kaarne's work tracking — goals (milestones), plans (containers; reasoning stays in a vault doc they reference), tasks (atoms; a task with no plan is a todo), and questions (agents pose, humans rule), dispatched by `action`. Everywhere `plan` is taken below (list/add/ask, and update's task- and question-move field), it accepts either a real plan id OR the plan's short doc-number ordinal (e.g. \"44\") — resolved by matching the start of the plan's own title, refused if more than one plan's title starts with it (pass the full id instead). action=\"plan\": creates a plan WITH its task list in one call (`title`, `summary`?, `docPath`?, `status`? draft|active, `tasks`?[] of {title, body?, priority?, links?, goal?, stage?}, `questions`?[] of {title, body?, options?[{label, body?, recommended?}], anchor?, priority?, links?, attachments?}, `goal`? (a goal id to be born into), `stage`? (this plan's own default stage within that goal — must belong to the SAME `goal`), `importance`?, `links`?[]) — decompose up front, don't trickle steps. A task's own `goal` overrides the plan's default for that one task, letting a plan be born already split across goals; unset inherits the plan's goal live. A task's own `stage` works the same way one tier down — validated against that task's OWN resolved goal (its own `goal` if set, else the plan's), letting a split task diverge to a different stage within the same goal, or a loose todo (no plan) get organized into a stage directly. action=\"add\": appends `tasks`[] (same per-task `goal`?/`stage`?) to `plan`, or creates parentless todos when `plan` is omitted (a parentless todo's own `goal`/`stage` is its only path to a milestone/stage — no plan to inherit from). For a SINGLE task, a top-level `title` (with the same optional `body`/`priority`/`goal`/`stage`/`links` a `tasks`[] entry takes) works too — no need to wrap one task in an array; `tasks` wins if both are given. action=\"ask\": poses `questions`[] on `plan`, or loose to the team when `plan` is omitted; `tier` (1|2|3; also per question) is the asker's proposed tier -- with none given an AGENT session's question is born at tier 1 (response tierSource \"default\"; an explicit tier is honoured) and a human/operator's at tier 2: the daemon raises it, never lowers it, when the governing org chart's questionClasses[].matches (the default list \"deploy, delete, force-push, migrate, money, external service, credential, org chart\" when no chart governs) match the title, body or links, and the question is ruled by the chart node whose rules[] cover its tier (the user at tier 3, with no chart, or when no node covers it); a matching class's `ruledBy` (a node whose rules[] cover the tier, or the user) overrides the cheapest covering node, and its `tell[]` nodes are woken (the user is never sent an Inbox thread for a question: an open question reaches the person through Needs you, the Questions page and the push relay); questions[] born with action=\"plan\" are tiered the same way (the response carries `tiers`); a Maintainer re-tiers an open question with action=\"update\" `tier`, recorded in its editHistory; a Maintainer moves a question (any status) with action=\"update\" `plan` = a plan id or ordinal, or \"\" to make it loose -- only its plan changes (old plan in editHistory, field plan; answer, options, proposals, tier and ruling untouched, no re-routing, no notice); an agent session may `answer` only a tier its node's rules[] cover, tier 3 never. action=\"propose\": any Contributor proposes an answer to question `id` with `proposal` text — accumulates on the question (visible via its `proposals[]`, oldest first) ahead of the ruling; refused once the question has left 'open'. action=\"answer\": rules on question `id` with `answer` text and/or `chosenOption` (0-based index into its options) and/or `chosenProposal` (a proposal id to accept — with `answer` given too, the admin's text wins as a synthesis; with `answer` omitted, the accepted proposal's own body becomes the ruling verbatim, credited back to its author in the auto-written decision) — auto-writes a decision memory; re-answering supersedes the earlier one — for a human/operator caller; an agent session's re-answer of an already-answered question is refused unless it passes `supersede`=true. QUESTION IMAGES: a question about something visible carries the picture — a screenshot, a crop or a drawing says what words get wrong. `attachments` is taken on each entry of `questions`[] (action=\"ask\" and action=\"plan\") and, top-level, on action=\"propose\" and action=\"answer\": at most 6 items per question / proposal / ruling, each {mediaType, data (base64), name?}, 7 MB of base64 each, images only (image/png, image/jpeg, image/gif, image/webp — checked against the file's first bytes; the stored type is the one the bytes say). A malformed list or item refuses the call. An entry that is too large, not valid base64 or not one of the four image formats is DROPPED, never silently: the stored question body / proposal / answer gains one line \"[attachment not delivered: <name> (<reason>)]\" and the reply lists it in `droppedAttachments` [{name, mediaType, reason}] (ask/plan: top-level with its questionId, and on that question's own `tiers[]` entry). Instead of base64 an AGENT SESSION of this machine may send an item {path, name?} and Kaarne reads the file — one line instead of the whole encoding: an absolute path to a png/jpeg/gif/webp file of at most ~5.2 MB that lies under your own worktree, your own attachment folder (where a wait saved an image for you), an evidence folder named after a task of your workspace, the build-log root (job logs and their screenshot folders) or the checkout of a repo visible from your workspace. Anything else — a relative or `..` path, a UNC path, a link/junction, a hidden (dot) folder, another session's folder, a repo you cannot see, a missing file — is dropped the same visible way (reason \"not a readable file under your worktree, your attachment folder or a content root\"; an over-size file \"too large\"), never read. From any other caller (HTTP, a principal token, the operator) a `path` item refuses the call, and so does an item with both `path` and `data`. The reply lists what was stored as [{n, name, mediaType, bytes}]: ask/plan as `attachments` on the question's `tiers[]` entry, propose as `attachments`, answer as `answerAttachments` (every image on the ruling after the call). A re-answer KEEPS the ruling's images; `removeAttachments`:[n] (answer only) drops the named ones, and an n that is not on the ruling refuses the whole call. An accepted proposal's images stay on that proposal. The ruling's images reach the asker and its lead with the ruling message — inside a wait as files, their paths in that same wait result — and the auto-written decision memory says how many images the ruling and the question carry. action=\"get\" on a question lists `attachments`, `answerAttachments` and each proposal's `attachments` as metadata, never bytes; `saveAttachments`=true (a question id, from an agent session) writes every one of them into your own attachment folder and adds `path` to each item — open it with your Read tool. action=\"goal\": creates a goal (`title`, `summary`?, `status`? planned|current, `ordinal`?). action=\"stage\": creates a stage under `goal` (`title`, `ordinal`?, `status`? planned|open) — a goal's own internal phase/lane, strictly scoped to that one goal; `ordinal` orders phases (1, 2, 3...) or is left unset/shared across stages to read as an unordered lane group instead, one mechanism for both. A stage passes (update `status`=passed) only with every stage gate green/ticked AND a Maintainer approval; stages roll up into the goal's release. action=\"gate\" (Contributor): creates a gate row on `goal` (a release gate) or, with `stage` (a stage id of that goal), a stage gate — `kind` manual (default)|members_done|questions_closed|tip_attested_full|tip_attested_web|last_landed_attested (the tip kinds are release-only, last_landed_attested stage-only; one computed row per kind per scope), `title`, `ordinal`?; with `id`=<gg_ gate id> plus `ticked` true|false and a `note` it ticks/unticks a MANUAL row (Maintainer; a computed kind refuses). action=\"review\": files a verdict (`verdict` approve|request_changes, `note`?) on `id` = a goal, stage or task (kind auto-detected) — Maintainer for a human verdict; an agent session may file one only on a TASK it verified, with an `attestationId` it owns. action=\"update\": one `id` (goal, plan, task, question, or a goal stage — auto-detected) — or, for several updates in one call (an import/backfill's own use case), a top-level `updates`[] array where each entry is this same shape (its own `id` + whatever fields that id's kind accepts); applied in order, stopping at the first failure rather than silently skipping it, since each entry commits independently and there's no batch-wide rollback — the error names which entry failed and lists every id that already applied before it. Per-id fields below; tasks take `status` (pending|in_progress|blocked|done|cancelled|deferred), `note` (NOTE HYGIENE: a note over 2048 bytes is still stored verbatim, but the response carries `warnings`:[\"note is N bytes (> 2 KB): write the delta since the last note, evidence by path\"] — keep notes to what changed since the last one, evidence by path, never a restatement of the task history), `priority`, `links`, `goal` (overrides which goal this ONE task resolves to, independent of its plan's own goal — empty string unbinds back to inheriting the plan's; a plan with any overriding task contributes to every goal it touches, counted per-goal over that goal's own task subset), `stage` (overrides which STAGE this one task resolves to, validated against its own resolved goal — empty string unbinds back to inheriting the plan's stage, or to nothing if the plan has none), `plan` (moves the task between plans — the SAME argument `plan` scopes create/add/ask/list with, reused here as a field once `id` has resolved to a task: empty string detaches it into a standalone loose task, ordinal cleared; non-empty reassigns it to that plan, validated to exist, ordinal appended after the target plan's own current maximum; goal attribution, inherited or overridden, rides along untouched either way), "
                "and now `title`/`body` to correct its own wording; plans take `status` (draft|active|done|superseded|abandoned — 'done' is refused while questions are open), `supersededBy`, `goal` (bind; empty string unbinds), `stage` (this plan's own default stage, validated against the SAME goal this plan resolves to; empty string unbinds), `importance`, `links`, `title`/`summary`/`docPath` (was write-once — attaching or changing a plan's doc after the fact, e.g. a design session that writes its vault doc only once the plan row already exists, is exactly what `docPath` here now covers), and `note` — each call appends ANOTHER notes-log row (work_edit_history field \"note\", the text riding in that row's own `reason`; since v83 a task's `note` does exactly the same, its close_note column kept only as the newest-note mirror the dashboard reads), so `work(get)` pages every dated note back newest first in `notes[]` — never part of `editHistory[]`, which is the field-edit trail only; an empty `note` is refused (a blank status note says nothing); `noteKind` (landing|ruling|blocked|handoff|status) and `noteTitle` (one line, <= 120 characters), valid only with a plan or task `note`, give that note its kind and a headline so the History shows them instead of guessing from the wording; and a note-only call (no `status`) is allowed, same Contributor floor as everything else in this action, no Maintainer gate; goals (releases) take `status` (planned|current|frozen|reached|dropped — current→frozen any time (no new members bind to a frozen release), frozen→current needs a `note`; 'reached' needs every member plan done (an unsplit member plan open OR a split plan with open tasks staged in it refuses), every stage passed, every release gate passing against the primary tip, and a Maintainer approval, and the refusal lists them all; it auto-writes a critical decision carrying the release note; 'dropped' needs a `note`), `ordinal`, `note`, `tag` (optional release tag; \"\" clears) and `releaseNote` (markdown; \"\" clears); questions take status \"withdrawn\" with a `note` (answering is action=\"answer\"), or `title`/`body` to correct their own wording — orthogonal to the status transition, both may not ride the same call; goal stages take `status` open|passed (planned→open needs the goal open/frozen and, for an ordered stage, every lower ordinal passed and none other open; open→passed needs every stage gate green/ticked + a Maintainer approve, and a refusal lists every red gate; passed→open needs a `note`), `title` and `body` (the stage's scope text, markdown, \"\" clears; both Maintainer, like content edits below); `ordinal` (an integer, or null = a lane; only while the stage is planned — the store's refusal, e.g. a number another stage holds, is returned as-is); status, title, body and ordinal changes land in the edit trail. Setting a task 'blocked' requires a `blocks` link, a question link, a `waits_on` link, or a `note`. WAITS_ON: a task names what IT waits on with a link of relation \"waits_on\" on its OWN links (`links`:[{targetKind: task|question|memory|change, targetId, relation:\"waits_on\"}]; use it for a hold by a ruling — targetKind memory — or a wait on a question/change/task, instead of 'BLOCKED on …' in the title); the target must exist and be visible, else the write is refused with the reason; a blocked task with a waits_on link needs no note. A task's served links[] carry `targetResolved` on each waits_on entry: task done|cancelled, question answered|withdrawn, change landed → true; a memory ruling is always false, since it holds until the link is removed. UNLINK: `unlink`:[{targetKind, targetId}] on a task update removes exactly those waits_on links (relation defaults to \"waits_on\"; any other relation is refused — every other link stays append-only); applied before `status`/`links` in the same all-or-nothing call, so a removed link no longer satisfies 'blocked' and a wrong link can be replaced in one call; a link the task does not carry is refused, each removal lands in the task's edit trail (field waits_on_removed), and the task's status is left as it is. DELIVERABLES: a task update takes `deliverables`:[{path, title?}] -- what the task hands over, each path absolute and existing (a relative or missing path refuses the whole call with the reason); the daemon stores the repo + relative path when a registered repo holds it, the size and SHA-256 of a file (up to 25 MB; above, size and time only) or a folder's entry count, who declared it and when, and marks a path outside every content root 'path only: Kaarne cannot open it'; declaring a listed path again refreshes its measures -- and `removeDeliverables`:[path] removes entries (a path the task does not list refuses the call). Declare what a task hands over before you report done: the daemon also lists the paths the task's sessions wrote outside their own worktree that you did not declare (GET /api/work/tasks/:id/deliverable-candidates), and an outcome=\"done\" report names up to 10 of them in `warnings` (a warning, never a refusal). action=\"get\" on a task returns `deliverables`[] (when it has any, or when `fields` names it) with `state` present|changed|missing (size and time compared; a file is hashed again only when they differ). A task set 'blocked' with only a note (no blocks/question/waits_on link) gets a one-line warning in the response suggesting waits_on — a warning, never a refusal. Setting a task 'deferred' (parked on purpose; RESOLVED like cancelled for every plan/stage/release count and gate, yet not dead: it stays listed and re-opens to pending/in_progress) requires a `note` — the reason and what un-parks it — and is allowed only from an open task (not from done|cancelled). Editing `title`/`summary`/`docPath`/`body` on an already-created plan/task/question needs Maintainer in that workspace (a curator's act, matching memory(action=\"update\")'s own precedent — one tier above this action's own Contributor floor; stdio/the operator is exempt, same as every role gate in this tool) and records the OLD value to a queryable edit trail (`editHistory[]` on the read shape: {field, oldValue, editedBy?, editedAt}) rather than silently overwriting it; the search index is kept in sync so search finds the row by its NEW content. action=\"list\": `plan` for one plan's tasks+questions (each question carries its `proposals[]` and `editHistory[]`); `target`=\"goal\"/\"goals\" for the goal tier alone (with `stages[]`, `tag`, `lifecycle`, a gate summary {green,total} and the `openStage`); `target`=\"changes\" lists the change rows newest first — filters `goal`, `stage`, `plan`, `status` gated|landed — each joined with its task title, plan, resolved goal + stage, the attestation one-liner and the build job id; `target`=\"plan\"/\"plans\" forces the PLANS board explicitly, filterable by `status` (draft|active|done|superseded|abandoned) and/or `goal`; without an explicit `target`, `status` alone routes to the PLANS board when it's a plan-only word (draft/active/superseded/abandoned — no task ever holds one) and to the TASK board otherwise (pending|in_progress|blocked|done|cancelled|deferred, or the shared \"done\"), also filterable by `goal` and/or `target` (any other value — matches link targets, glob-aware) and/or `selfClosed` (true|false — a done task whose closer's own session origin IS that task, vs. not; every task board row carries this as a `selfClosed` badge alongside `closedBySessionId` regardless of whether the filter is given); `goal` alone (no status/target) narrows the overview's own `plans` array to that goal; neither at all is the full overview (goals + plans, plan_counts split-aware, plus each goal's own loose-task count for parentless todos bound directly to it, and now each goal's own `stages[]`, ordinal-ordered). A task's own `goal` filter matches its EFFECTIVE goal (its own override if set, else its plan's). `since` (action=\"list\" boards only) keeps only rows whose updatedAt is strictly after that UTC instant (the same boundary as notesSince): YYYY-MM-DD (strictly after 00:00:00 that day), YYYY-MM-DD HH:MM:SS, or ISO YYYY-MM-DDTHH:MM:SSZ (fractional seconds and +00:00 accepted; other offsets, invalid calendar values and anything else refused). It filters goals, plans, tasks and — on the bare overview, the only shape that carries them — questions; a row with no recorded updatedAt is dropped; it does not combine with plan= or target=\"changes\", and action=\"ledger\" refuses it. Every board-level shape above (not the single-plan `plan` lookup) is capped by `limit` (default 50) — a capped response carries `truncated:true` and `total` so a narrow limit is never mistaken for the complete set. `offset`? (integer, default 0) pages past the first `limit` rows of whichever array that is; `fields`? (string array) projects every populated board-level array (goals/plans/tasks) down to just the named keys; `compact`? (boolean, defaults to true when the CALLER is itself an agent session — KAARNE_AGENT_SESSION_ID set — false otherwise) applies a small per-kind fixed projection when no explicit `fields` was given; `maxChars`? (integer, default 24 KB, up to 96 KB) raises the hard response-size budget every action here enforces — a response that still doesn't fit carries a `truncated` object naming what was cut and how to page for the rest (use limit=/offset=/fields=, never re-parse a saved oversized result with jq/node/python). The single-plan `plan` lookup's own `tasks[]` (and action=\"get\" on a plan id, which now ALSO carries `tasks[]`/`questions[]` the same way) is compact "
                "({taskId,status,priority,title}) by default too — `includeBodies`? (boolean) opts into the full per-task shape (body/links/field-edit editHistory, newest note, one-line lastAttestation — never the attestation stream) plus the plan's own field-edit editHistory, the fix for a single busy plan's own `list(plan=...)` call measured at 137 KB with every task's full body inlined. Every board-level call ALWAYS answers with all four keys — `goals`, `plans`, `tasks`, `questions` — empty arrays for whichever ones that filter combo didn't populate, so an empty result and a filter combo that landed somewhere else entirely are never indistinguishable from the response shape alone (the single-plan `plan` lookup keeps its own distinct `{plan, links, tasks, questions}` shape — a genuinely different kind of response, not a board listing). action=\"get\": exact-id fetch for one goal/plan/task/question/stage/change — `id` only, kind auto-detected same as action=\"update\" (a `ch_` id is a change). A goal answers its release page: {tag, lifecycle (planned|open|frozen|released beside the stored status), releaseNote, gates[] (release rows), stagePassed[] (synthesized roll-up), stages[] each {stageId, title, ordinal, status, openedAt, passedAt, gates{green,total,rows[]}, review{approved,by,at}, plans{done,total}, landed}, reviews[], changeCounts, landedChanges (newest 5; fields=[\"changes\"] for every change)}; a stage answers its gate rows, review, plans and landed changes. No ordinal resolution here (unlike `plan` elsewhere in this tool) — this needs a stable id, not a fuzzy title-prefix match. Refuses honestly if nothing has that id. COMPACT BY DEFAULT (cut d + USAGE-CUT-F, the record partition): a task answers {taskId,title,status,priority,planId,ordinal,notes:[newest 1],lastAttestation,lastVerdict,closedAt,goalId,stageId,counts:{links,notes,attestations,editHistory}} and a plan answers {plan:{planId,title,status,taskTotal,taskDone,updatedAt,notes:[newest 1],counts:{links,notes,editHistory,tasks,questions,openQuestions},...},tasks:[{taskId,ordinal,title,status}]} — NO body, NO closeNote/lastNote, NO editHistory, NO attestation rows, NO links array. NOTES LOG: each `notes[]` entry is {note, editedAt, editedBy?} clipped to 600 bytes with `truncated:true, noteBytes` when longer; `notes=N` (0..200) returns the newest N, `notesSince=<ts>` only notes after that timestamp (\"2026-09-30 12:00:00\" or ISO \"2026-09-30T12:00:00Z\"; up to 50 unless `notes` is also given), `full=true` returns every note (and lastNote) unclipped. ATTESTATION STREAM (the build tool's per-job lines) is never inlined: `lastAttestation` is a one-line <=100-byte summary (log path dropped) and `lastVerdict` its verdict word; `fields=[\"attestations\"]` returns the stream newest first as {line, editedAt} (`limit` default 10, max 50; `since`=<ts>). `includeBodies=true` returns the whole record (body, links, notes page, lastAttestation, field-edit editHistory, counts) — still no attestation rows or note duplicate; `fields=[...]` returns exactly the named fields plus identity (task: planId|ordinal|priority|body|lastNote (alias closeNote: the newest note alone, clipped unless full=true, `lastNoteBytes` when clipped)|notes|lastAttestation|lastVerdict|attestations|editHistory (alias updates; field edits only)|links|closedAt|closedBySessionId|selfClosed|goalId|stageId|counts|usage (summed model usage {sessions,turns,inputTokens,cacheCreationTokens,cacheReadTokens,outputTokens} over every session spawned from the task — only via fields, never in the default or includeBodies shape); plan: summary|docPath|supersededBy|goalId|stageId|importance|updatedAt|taskTotal|taskDone|taskCancelled|lastNote|notes|editHistory|counts|links|tasks|questions; question/stage/goal have their own lists) — an unknown field name is refused with the valid list, never silently ignored. `compact=true` is accepted (it is the default). action=\"ledger\": the generated Status Ledger successor as markdown, opening with a Releases strip (one line per goal: title · tag · lifecycle · stages passed x/y · gates green/total · plans done/total, read from the goal/stage/gate rows) before the per-plan sections; `writeTo`? saves it to a local path (stdio-only; refuses to overwrite anything not Kaarne-generated). Priorities/importance are the words: low|normal|high|critical. Links use {targetKind: file|symbol|memory|session|commit|task|plan|question|journal_entry|change|path|url, targetId, relation?} — `path` is an absolute path on the machine Kaarne runs on (opens in the dashboard's viewer when it is under the evidence, build-log or a visible repo root), `url` an http(s) address (opens in a new tab), `change` a change id (the waits_on target kind); any other kind is refused — relation \"blocks\" (task→task) and \"shared_gap\" (task→plan) carry semantics; a journal_entry target is an opaque reference (its content only ever reads back through `journal`'s own action=\"read\"). Work items are workspace-scoped: pass `workspace`, or `repo` (canonical \"workspace_slug/repo_key\") to imply one — needed for plan/goal/ask-loose/add-without-plan/list-boards/ledger. Roles: plan/add/update/ask/propose/goal/stage/gate/review need Contributor (ticking a gate and any human review check Maintainer inside) (update's own title/summary/docPath/body sub-case needs Maintainer, see above); answer needs Maintainer (humans rule; a scribing agent authenticates as one); list/get/ledger need Viewer.",
            .input_schema = nlohmann::json{
                {"type", "object"},
                {"properties", nlohmann::json{
                    {"action", nlohmann::json{{"type", "string"}, {"enum", nlohmann::json::array({"plan", "add", "update", "ask", "propose", "answer", "goal", "stage", "gate", "review", "list", "get", "ledger"})}}},
                    {"title", nlohmann::json{{"type", "string"}}},
                    {"summary", nlohmann::json{{"type", "string"}}},
                    {"docPath", nlohmann::json{{"type", "string"}}},
                    // task/question content edits via action="update"
                    // (a plan's body-equivalent field is `summary` above).
                    {"body", nlohmann::json{{"type", "string"}}},
                    {"status", nlohmann::json{{"type", "string"}}},
                    {"tasks", nlohmann::json{{"type", "array"}, {"items", nlohmann::json{{"type", "object"}}}}},
                    // Also accepts a JSON-encoded string of
                    // the same array — tolerance for a session-pinned MCP
                    // client whose cached tool schema predates this param
                    // (parse_question_drafts's own comment has the full
                    // story); a real array is still the normal shape.
                    {"questions", nlohmann::json{{"type", nlohmann::json::array({"array", "string"})}, {"items", nlohmann::json{{"type", "object"}}}}},
                    // action="update" only: each entry is
                    // the same shape a single update call's own arguments
                    // take (id + whatever fields that id's kind accepts).
                    // Present at all (even empty) means batch mode.
                    {"updates", nlohmann::json{{"type", "array"}, {"items", nlohmann::json{{"type", "object"}}}}},
                    {"links", nlohmann::json{{"type", "array"}, {"items", nlohmann::json{{"type", "object"}}}}},
                    // F-B3a -- action="update" on a task only: the waits_on
                    // links to remove, each {targetKind, targetId}.
                    {"unlink", nlohmann::json{{"type", "array"}, {"items", nlohmann::json{{"type", "object"}}}}},
                    {"deliverables", nlohmann::json{{"type", "array"}, {"items", nlohmann::json{{"type", "object"}}}}},
                    {"removeDeliverables", nlohmann::json{{"type", "array"}, {"items", nlohmann::json{{"type", "string"}}}}},
                    {"goal", nlohmann::json{{"type", "string"}}},
                    // action="update" (plan)
                    // only: the reason recorded on a `goal` rebind/unbind's
                    // own work_edit_history row. Ignored without `goal` in
                    // the same call.
                    {"goalReason", nlohmann::json{{"type", "string"}}},
                    // A stage id — this plan's own default
                    // stage on action="plan"/"update", or (with action=
                    // "stage") the goal's title/status/ordinal fields
                    // above name the STAGE being created, not the goal.
                    {"stage", nlohmann::json{{"type", "string"}}},
                    // release fields
                    // on a goal update, the gate action's kind / tick, the
                    // review action's verdict and attestation.
                    {"tag", nlohmann::json{{"type", "string"}}},
                    {"releaseNote", nlohmann::json{{"type", "string"}}},
                    {"kind", nlohmann::json{{"type", "string"}}},
                    {"ticked", nlohmann::json{{"type", "boolean"}}},
                    {"verdict", nlohmann::json{{"type", "string"}, {"enum", nlohmann::json::array({"approve", "request_changes"})}}},
                    {"attestationId", nlohmann::json{{"type", "string"}}},
                    // A task's preferred execution
                    // variant key (update only; "" clears).
                    {"preferredVariant", nlohmann::json{{"type", "string"}}},
                    // The org chart a plan or task names, by chart name
                    // (plan, add and update; Maintainer to set; "" clears).
                    {"organisation", nlohmann::json{{"type", "string"}}},
                    {"importance", nlohmann::json{{"type", "string"}, {"enum", nlohmann::json::array({"low", "normal", "high", "critical"})}}},
                    {"ordinal", nlohmann::json{{"type", nlohmann::json::array({"integer", "null"})}}},
                    {"proposal", nlohmann::json{{"type", "string"}}},
                    {"answer", nlohmann::json{{"type", "string"}}},
                    {"tier", nlohmann::json{{"type", "integer"}, {"minimum", 1}, {"maximum", 3}}},
                    {"chosenOption", nlohmann::json{{"type", "integer"}}},
                    {"chosenProposal", nlohmann::json{{"type", "string"}}},
                    {"supersede", nlohmann::json{{"type", "boolean"}}},
                    // propose / answer take
                    // `attachments` top-level ([{mediaType, data, name?}]; ask and
                    // plan take it per `questions` entry); answer `removeAttachments`
                    // (the n of ruling images to drop); get `saveAttachments`.
                    {"attachments", nlohmann::json{{"type", "array"}, {"items", nlohmann::json{{"type", "object"}}}}},
                    {"removeAttachments", nlohmann::json{{"type", "array"}, {"items", nlohmann::json{{"type", "integer"}}}}},
                    {"saveAttachments", nlohmann::json{{"type", "boolean"}}},
                    {"id",nlohmann::json{{"type", "string"}}},
                    {"plan", nlohmann::json{{"type", "string"}}},
                    {"note", nlohmann::json{{"type", "string"}}},
                    {"noteKind", nlohmann::json{{"type", "string"}, {"enum", {"landing", "ruling", "blocked", "handoff", "status"}}}},
                    {"noteTitle", nlohmann::json{{"type", "string"}}},
                    {"priority", nlohmann::json{{"type", "string"}, {"enum", nlohmann::json::array({"low", "normal", "high", "critical"})}}},
                    {"supersededBy", nlohmann::json{{"type", "string"}}},
                    {"target", nlohmann::json{{"type", "string"}}},
                    // action="list" (task board only) narrows to tasks
                    // whose closedBySessionId's own session is this SAME
                    // task's `spawned`/`worked_in` origin (true) or isn't
                    // (false); every task in the board carries the
                    // unfiltered selfClosed badge regardless of whether
                    // this filter is given.
                    {"selfClosed", nlohmann::json{{"type", "boolean"}}},
                    // Caps how many rows action="list"'s
                    // board-level shapes (goal list, task board, plans
                    // overview) return; defaults to 50 when omitted rather
                    // than requiring every caller to pass one. A capped
                    // response carries truncated:true + total so a narrow
                    // limit is never mistaken for "that's everything."
                    {"limit", nlohmann::json{{"type", "integer"}}},
                    {"writeTo", nlohmann::json{{"type", "string"}}},
                    {"repo", nlohmann::json{{"type", "string"}}},
                    {"workspace", nlohmann::json{{"type", "string"}}},
                    // See this tool's
                    // own description and handle_work_list_action/
                    // handle_work_get_action's own comments.
                    {"offset", nlohmann::json{{"type", "integer"}}},
                    {"fields", nlohmann::json{{"type", "array"}, {"items", nlohmann::json{{"type", "string"}}}}},
                    {"compact", nlohmann::json{{"type", "boolean"}}},
                    // action="get"/"list" (plan=<id> only) — full task_json
                    // (body included) instead of the compact default; on
                    // "get" it restores the previous full shape.
                    {"includeBodies", nlohmann::json{{"type", "boolean"}}},
                    {"maxChars", nlohmann::json{{"type", "integer"}}},
                    // get / list plan=: the
                    // notes log page, the no-clipping switch, and the
                    // attestation stream's `since` (its page size is `limit`).
                    {"notes", nlohmann::json{{"type", "integer"}}},
                    {"notesSince", nlohmann::json{{"type", "string"}}},
                    {"since", nlohmann::json{{"type", "string"}}},
                    {"full", nlohmann::json{{"type", "boolean"}}},
                }},
                {"required", nlohmann::json::array({"action"})},
            },
            .handler = Server::make_action_dispatcher("work", work_actions),
            .min_role = Storage::Role::Viewer,
            .actions = std::move(work_actions),
        });
    }
} // namespace kaarne::Mcp::Tools
