// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Orchestrator/CodexApprovalRequests.hpp"

#include "kaarne/TextUtils.hpp"

#include <algorithm>
#include <cctype>
#include <utility>
#include <vector>

namespace kaarne::Orchestrator
{
    namespace
    {
        [[nodiscard]] nlohmann::json text_or_null(const std::string& text)
        {
            return text.empty() ? nlohmann::json(nullptr) : nlohmann::json(text);
        }

        // One line: line breaks become spaces (the adapter already bounds and
        // redacts each piece; this only joins them).
        [[nodiscard]] std::string flatten(std::string text)
        {
            std::replace(text.begin(), text.end(), '\n', ' ');
            std::replace(text.begin(), text.end(), '\r', ' ');
            return text;
        }

        [[nodiscard]] std::string with_reason(std::string text, const std::string& reason)
        {
            if (!reason.empty())
            {
                text += " -- " + reason;
            }
            return text;
        }
        [[nodiscard]] std::string lower_slashes(std::string_view text)
        {
            std::string out;
            out.reserve(text.size());
            for (const char c : text)
            {
                out += c == '\\' ? '/' : static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            }
            return out;
        }

        [[nodiscard]] bool is_drive_root(const std::string& segment)
        {
            return segment == "/" || (segment.size() == 2 && segment[1] == ':');
        }

        [[nodiscard]] bool is_absolute(const std::string& path)
        {
            return (!path.empty() && path.front() == '/') ||
                   (path.size() >= 3 && std::isalpha(static_cast<unsigned char>(path[0])) != 0 && path[1] == ':' && path[2] == '/');
        }

        // Segments of a normalised path ("a//b/./c/.." -> a, b); the drive or
        // the leading slash is kept as the first segment of an absolute path.
        // nullopt: a ".." climbing above the start, or a drive-relative path.
        [[nodiscard]] std::optional<std::vector<std::string>> path_segments(const std::string& path)
        {
            std::vector<std::string> out;
            std::size_t i = 0;
            if (path.size() >= 2 && std::isalpha(static_cast<unsigned char>(path[0])) != 0 && path[1] == ':')
            {
                if (path.size() < 3 || path[2] != '/')
                {
                    return std::nullopt; // "C:foo": relative to a per-drive cwd, cannot be placed
                }
                out.push_back(path.substr(0, 2));
                i = 3;
            }
            else if (!path.empty() && path.front() == '/')
            {
                out.emplace_back("/");
                i = 1;
            }
            while (i <= path.size())
            {
                const auto slash = path.find('/', i);
                const auto end = slash == std::string::npos ? path.size() : slash;
                const auto part = path.substr(i, end - i);
                if (part == "..")
                {
                    if (out.empty() || (out.size() == 1 && is_drive_root(out.front())))
                    {
                        return std::nullopt;
                    }
                    out.pop_back();
                }
                else if (!part.empty() && part != ".")
                {
                    out.push_back(part);
                }
                if (slash == std::string::npos)
                {
                    break;
                }
                i = slash + 1;
            }
            return out;
        }

        // `raw_path` (absolute, or relative to the root) lies at or below the root.
        [[nodiscard]] bool inside_root(std::string_view raw_path, const std::string& root_norm, const std::vector<std::string>& root_segments)
        {
            const auto path = lower_slashes(raw_path);
            if (path.size() >= 2 && std::isalpha(static_cast<unsigned char>(path[0])) != 0 && path[1] == ':' && !is_absolute(path))
            {
                return false; // "C:foo": drive-relative, resolved against a per-drive cwd, never against the root
            }
            const auto segments = path_segments(is_absolute(path) ? path : root_norm + "/" + path);
            if (!segments || segments->size() < root_segments.size())
            {
                return false;
            }
            return std::equal(root_segments.begin(), root_segments.end(), segments->begin());
        }

        // The adapter clips a path at 500 bytes and lists at most 20: a path or
        // a list at (or past) those bounds may hide what it did not show.
        constexpr std::size_t kClippedPathBytes = 480;
        constexpr std::size_t kClippedPathCount = 20;
    } // namespace

    std::optional<std::string> codex_request_worktree_refusal(const CodexApprovalView& view, std::string_view worktree_root)
    {
        constexpr std::string_view kWhy = "a worktree-scoped lead may accept only a file change inside the child's own worktree: ";
        if (view.kind != "fileChange")
        {
            return std::string(kWhy) + "this is a " + view.kind + " request, which only the Chief (or the dashboard) may accept";
        }
        const auto root_norm = lower_slashes(worktree_root);
        const auto root_segments = is_absolute(root_norm) ? path_segments(root_norm) : std::nullopt;
        if (!root_segments || root_segments->empty())
        {
            return std::string(kWhy) + "the child has no recorded absolute worktree";
        }
        if (view.paths.empty())
        {
            return std::string(kWhy) + "the request lists no file paths to check";
        }
        if (view.paths.size() >= kClippedPathCount)
        {
            return std::string(kWhy) + "it touches " + std::to_string(view.paths.size()) + "+ files, more than are listed here";
        }
        for (const auto& path : view.paths)
        {
            if (path.size() >= kClippedPathBytes || !inside_root(path, root_norm, *root_segments))
            {
                return std::string(kWhy) + "\"" + path + "\" is not inside " + std::string(worktree_root);
            }
        }
        if (!view.grant_root.empty() && (view.grant_root.size() >= kClippedPathBytes || !inside_root(view.grant_root, root_norm, *root_segments)))
        {
            return std::string(kWhy) + "its grant root \"" + view.grant_root + "\" is not inside " + std::string(worktree_root);
        }
        return std::nullopt;
    }

    nlohmann::json codex_approval_request_json(const CodexApprovalView& view)
    {
        nlohmann::json item{{"requestId", view.request_id},
                            {"method", view.method},
                            {"kind", view.kind},
                            {"threadId", view.thread_id},
                            {"turnId", view.turn_id},
                            {"itemId", view.item_id},
                            {"approvalId", text_or_null(view.approval_id)},
                            {"reason", text_or_null(view.reason)},
                            {"startedAtMs", view.started_at_ms == 0 ? nlohmann::json(nullptr) : nlohmann::json(view.started_at_ms)},
                            {"decisions", view.decisions}};
        if (view.kind == "command")
        {
            item["command"] = text_or_null(view.command);
            item["cwd"] = text_or_null(view.cwd);
            item["commandKind"] = text_or_null(view.command_kind);
        }
        else if (view.kind == "fileChange")
        {
            item["paths"] = view.paths;
            item["grantRoot"] = text_or_null(view.grant_root);
        }
        else if (view.kind == "permissions")
        {
            // Each requested permission is one
            // selectable grant; a decision's `grant` lists keys.
            item["cwd"] = text_or_null(view.cwd);
            item["grants"] = nlohmann::json::array();
            for (const auto& grant : view.grants)
            {
                item["grants"].push_back({{"key", grant.key}, {"kind", grant.kind}, {"value", grant.value}});
            }
            item["scopes"] = nlohmann::json::array({"turn", "session"});
        }
        else if (view.kind == "elicitation")
        {
            item["mcpServer"] = text_or_null(view.server_name);
            item["mode"] = text_or_null(view.mode);
            item["message"] = text_or_null(view.message);
            item["fields"] = view.fields;
            item["url"] = text_or_null(view.url);
            item["elicitationId"] = text_or_null(view.elicitation_id);
            item["approvalKind"] = text_or_null(view.approval_kind);
            item["toolTitle"] = text_or_null(view.tool_title);
        }
        else if (view.kind == "userInput")
        {
            item["questions"] = nlohmann::json::array();
            for (const auto& question : view.questions)
            {
                nlohmann::json options = nlohmann::json::array();
                for (const auto& [label, description] : question.options)
                {
                    options.push_back({{"label", label}, {"description", description}});
                }
                item["questions"].push_back({{"id", question.id},
                                             {"header", question.header},
                                             {"question", question.question},
                                             {"isOther", question.is_other},
                                             {"isSecret", question.is_secret},
                                             {"options", std::move(options)}});
            }
        }
        return item;
    }

    std::string codex_approval_text(const CodexApprovalView& view)
    {
        std::string text;
        if (view.kind == "command")
        {
            text = "Run command: " + (view.command.empty() ? std::string("(not shown)") : view.command);
            if (!view.cwd.empty())
            {
                text += " (in " + view.cwd + ")";
            }
            text = with_reason(std::move(text), view.reason);
        }
        else if (view.kind == "fileChange")
        {
            text = "Apply file changes";
            if (!view.paths.empty())
            {
                text += ": " + view.paths.front();
                if (view.paths.size() > 1)
                {
                    text += " (+" + std::to_string(view.paths.size() - 1) + " more)";
                }
            }
            if (!view.grant_root.empty())
            {
                text += " (write root " + view.grant_root + ")";
            }
            text = with_reason(std::move(text), view.reason);
        }
        else if (view.kind == "permissions")
        {
            text = "Grant permissions:";
            for (std::size_t i = 0; i < view.grants.size(); ++i)
            {
                text += (i == 0 ? " " : "; ") + view.grants[i].kind + " " + view.grants[i].value;
            }
            text = with_reason(std::move(text), view.reason);
        }
        else if (view.kind == "elicitation")
        {
            text = "MCP server " + (view.server_name.empty() ? std::string("(unnamed)") : view.server_name) + " asks";
            if (!view.tool_title.empty())
            {
                text += " (" + view.tool_title + ")";
            }
            text += ": " + (view.message.empty() ? view.url : view.message);
        }
        else if (view.kind == "userInput")
        {
            text = "Question: " + (view.questions.empty() ? std::string("(none)") : view.questions.front().question);
            if (view.questions.size() > 1)
            {
                text += " (+" + std::to_string(view.questions.size() - 1) + " more)";
            }
        }
        else
        {
            text = with_reason(view.method, view.reason);
        }
        return kaarne::truncate_utf8_safe(flatten(std::move(text)), kCodexApprovalTextBytes);
    }

    nlohmann::json codex_pending_briefs_json(const CodexApprovalSnapshot& snapshot)
    {
        nlohmann::json briefs = nlohmann::json::array();
        for (const auto& view : snapshot.requests)
        {
            briefs.push_back({{"requestId", view.request_id},
                              {"kind", view.kind},
                              {"method", view.method},
                              {"text", codex_approval_text(view)},
                              {"decisions", view.decisions}});
        }
        return briefs;
    }

    nlohmann::json codex_pending_approval_field(const nlohmann::json& briefs)
    {
        if (!briefs.is_array() || briefs.empty())
        {
            return nullptr;
        }
        nlohmann::json listed = nlohmann::json::array();
        for (std::size_t i = 0; i < briefs.size() && i < kCodexApprovalListed; ++i)
        {
            listed.push_back(briefs.at(i));
        }
        return nlohmann::json{{"count", briefs.size()}, {"requests", std::move(listed)}};
    }

    std::expected<CodexLeadDecision, CodexDecisionFailure> decide_codex_request_for_lead(
        CodexSessionHarness& codex, std::string_view request_id, std::string_view decision, const CodexLeadScope& scope)
    {
        const auto invalid = [](std::string message) {
            return std::unexpected(CodexDecisionFailure{CodexDecisionFailure::Kind::InvalidDecision, std::move(message)});
        };
        const auto stale = [](std::string message) {
            return std::unexpected(CodexDecisionFailure{CodexDecisionFailure::Kind::Stale, std::move(message)});
        };
        if (decision != "allow_once" && decision != "deny")
        {
            return invalid("`decision` must be \"allow_once\" or \"deny\".");
        }
        const auto snapshot = codex.pending_approvals();
        if (!snapshot.live)
        {
            return stale("The Codex app-server process for this session is gone; nothing can be answered.");
        }
        if (snapshot.requests.empty())
        {
            return stale("This Codex session has no pending approval request.");
        }
        const CodexApprovalView* chosen = nullptr;
        if (request_id.empty())
        {
            if (snapshot.requests.size() > 1)
            {
                std::string ids;
                for (const auto& view : snapshot.requests)
                {
                    ids += (ids.empty() ? "" : ", ") + view.request_id;
                }
                return invalid(std::to_string(snapshot.requests.size()) + " approval requests are pending; pass `requestId` (one of " +
                               ids + ").");
            }
            chosen = &snapshot.requests.front();
        }
        else
        {
            const auto found = std::find_if(snapshot.requests.begin(), snapshot.requests.end(),
                [&](const CodexApprovalView& view) { return view.request_id == request_id; });
            if (found == snapshot.requests.end())
            {
                return stale("No such pending Codex request: it was already decided, or the turn ended, was interrupted or Codex "
                             "resolved it.");
            }
            chosen = &*found;
        }

        if (decision == "allow_once" && scope.worktree_root)
        {
            if (auto refusal = codex_request_worktree_refusal(*chosen, *scope.worktree_root))
            {
                return invalid(*refusal + " (answer it on the dashboard, or ask the Chief; deny is always open to you)");
            }
        }

        nlohmann::json body;
        if (decision == "deny")
        {
            body = {{"decision", "decline"}};
        }
        else if (chosen->kind == "userInput")
        {
            return invalid("A Codex user-input request needs answers only a human can give: answer it on the dashboard, or decide "
                           "\"deny\".");
        }
        else if (chosen->kind == "elicitation" && chosen->mode != "url" && !chosen->fields.empty())
        {
            return invalid("This MCP elicitation asks for form content only a human can give: answer it on the dashboard, or decide "
                           "\"deny\".");
        }
        else if (chosen->kind == "permissions")
        {
            nlohmann::json grant = nlohmann::json::array();
            for (const auto& item : chosen->grants)
            {
                grant.push_back(item.key);
            }
            body = {{"decision", "accept"}, {"grant", std::move(grant)}, {"scope", "turn"}};
        }
        else
        {
            body = {{"decision", "accept"}};
        }

        if (!scope.decided_by.empty())
        {
            body["decidedBy"] = scope.decided_by;
        }

        CodexLeadDecision out{.request_id = chosen->request_id,
            .kind = chosen->kind,
            .wire_decision = body.at("decision").get<std::string>(),
            .text = codex_approval_text(*chosen),
            .still_pending = 0};
        if (auto decided = codex.decide_request(snapshot.generation, chosen->request_id, body); !decided)
        {
            return std::unexpected(std::move(decided).error());
        }
        out.still_pending = codex.pending_approvals().requests.size();
        return out;
    }
} // namespace kaarne::Orchestrator
