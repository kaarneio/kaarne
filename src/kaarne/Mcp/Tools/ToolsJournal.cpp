// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Mcp/Tools/ToolsJournal.hpp"

#include "kaarne/Json.hpp"
#include "kaarne/Mcp/ToolDeps.hpp"
#include "kaarne/Mcp/Tools/RepoTarget.hpp"
#include "kaarne/Mcp/Tools/ToolHelpers.hpp"
#include "kaarne/Mcp/Tools/IdPrefix.hpp"
#include "kaarne/TextUtils.hpp"
#include "kaarne/Storage/JournalStore.hpp"
#include "kaarne/Storage/SymbolStore.hpp"
#include "kaarne/Storage/WorkspaceStore.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <string>

namespace kaarne::Mcp::Tools
{
    namespace
    {
        // resolve_work_scope's own convention (ToolsWork.cpp), restated for
        // Journal: `repo` (canonical "workspace_slug/repo_key") or
        // `workspace` name the workspace a journal lives in — mutually
        // exclusive, and always required (there is no global journal, the
        // same reasoning create_plan/create_goal already follow — a
        // journal is a team object). `min_role` is the floor checked
        // against the NAMED repo's workspace when `repo` is given
        // (authorize_repo_target); a bare `workspace` argument is looked
        // up but not itself membership-checked here, matching
        // resolve_work_scope's own convention exactly — the tool-level
        // ToolAction::min_role is what actually gates the call.
        [[nodiscard]] std::expected<Storage::JournalProvenance, Error> resolve_journal_scope(
            ToolDeps& deps, const nlohmann::json& arguments, const CallContext& context, Storage::Role min_role)
        {
            Storage::JournalProvenance provenance;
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
                    .message = "journal: `repo` already implies a workspace — pass one or the other, not both",
                });
            }

            if (has_repo)
            {
                const auto repo_arg = arguments.at("repo").get<std::string>();
                // A name through the one resolver -- an old name of a
                // renamed or moved repo answers to its row, and the workspace below is the row's own.
                auto named = find_named_repo(deps.db, repo_arg, context, min_role);
                if (!named)
                {
                    return std::unexpected(std::move(named).error());
                }
                if (!*named)
                {
                    return std::unexpected(Error{
                        .code = ErrorCode::InvalidParams,
                        .message = "journal: \"" + repo_arg + "\" has never been indexed — index it first, or pass `workspace`",
                    });
                }
                const std::int64_t repo_id = (*named)->repo_id;
                auto workspace_id = Storage::repo_workspace_id(deps.db, repo_id);
                if (!workspace_id)
                {
                    return std::unexpected(make_internal_error(workspace_id.error().message));
                }
                if (!*workspace_id)
                {
                    return std::unexpected(Error{
                        .code = ErrorCode::InvalidParams,
                        .message = "journal: \"" + repo_arg + "\" belongs to no workspace — assign it first (--assign-repo), or pass `workspace`",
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
                        .message = "journal: no workspace \"" + workspace_arg + "\" — create it first (--add-workspace)",
                    });
                }
                provenance.workspace_id = **workspace_id;
                return provenance;
            }

            return std::unexpected(Error{
                .code = ErrorCode::InvalidParams,
                .message = "journal: journals are workspace-scoped (there is no global journal) — pass `workspace`, or `repo` to imply one",
            });
        }

        [[nodiscard]] nlohmann::json entry_json(const Storage::JournalEntryRow& entry)
        {
            nlohmann::json out{
                {"entryId", entry.entry_id},
                {"body", entry.body},
                {"createdAt", entry.created_at},
            };
            if (entry.author_id)
            {
                out["authorId"] = *entry.author_id;
            }
            return out;
        }

        // A short preview line, not the full body — the text summary is a
        // scan aid; structuredContent.entries carries every full body.
        [[nodiscard]] std::string entry_line(const Storage::JournalEntryRow& entry)
        {
            std::string preview = entry.body;
            constexpr std::size_t kPreviewChars = 200;
            if (preview.size() > kPreviewChars)
            {
                preview = truncate_utf8_safe(preview, kPreviewChars);
                preview += "…";
            }
            std::replace(preview.begin(), preview.end(), '\n', ' ');
            return "[" + entry.created_at + "] " + preview + "\n";
        }

        std::expected<nlohmann::json, Error> handle_journal_create_action(
            ToolDeps& deps, const nlohmann::json& arguments, const CallContext& context)
        {
            auto title = invalid_params(
                require_field<std::string>(arguments, "title"), "journal(action=\"create\") requires a string `title`");
            if (!title)
            {
                return std::unexpected(std::move(title).error());
            }
            auto provenance = resolve_journal_scope(deps, arguments, context, Storage::Role::Contributor);
            if (!provenance)
            {
                return std::unexpected(std::move(provenance).error());
            }

            // create_journal is
            // a W site — routed through the process's one WriteQueue
            // (inline mode today) instead of calling
            // Storage directly, same mechanical shape as every other
            // call site.
            //
            // A `.get()` reached
            // while this handler's own dispatch_mutex_ is held:
            // `journal append`'s sibling (handle_journal_append_action
            // below) is one of the nested 17s holders. Same "tool handler, safe minimum" treatment as every
            // other UnlockForSlowIo call site in this codebase (ToolsGit.cpp,
            // ToolsMemory.cpp, ToolsPermission.cpp): release dispatch_mutex_
            // around JUST this wait, not a redesign.
            std::expected<std::string, Error> journal_id;
            {
                UnlockForSlowIo unlocked(deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms);
                journal_id =
                    deps.write_queue.submit([&](Storage::Database& db) { return Storage::create_journal(db, *title, *provenance); }).get();
            }
            if (!journal_id)
            {
                return std::unexpected(Error{.code = ErrorCode::InvalidParams, .message = "journal: " + journal_id.error().message});
            }
            return tool_result(
                "journal " + *journal_id + " created: " + *title + "\n", nlohmann::json{{"journalId", *journal_id}, {"title", *title}});
        }

        std::expected<nlohmann::json, Error> handle_journal_append_action(
            ToolDeps& deps, const nlohmann::json& arguments, const CallContext& context)
        {
            auto journal_arg = invalid_params(
                require_field<std::string>(arguments, "journal"),
                "journal(action=\"append\") requires a string `journal` (an existing journal's id or title)");
            if (!journal_arg)
            {
                return std::unexpected(std::move(journal_arg).error());
            }
            auto body = invalid_params(
                require_field<std::string>(arguments, "body"), "journal(action=\"append\") requires a string `body`");
            if (!body)
            {
                return std::unexpected(std::move(body).error());
            }
            auto provenance = resolve_journal_scope(deps, arguments, context, Storage::Role::Contributor);
            if (!provenance)
            {
                return std::unexpected(std::move(provenance).error());
            }

            // append_entry is
            // an RW-hybrid — the whole read+write logic stays
            // inside Storage's own free function, so the mechanical
            // conversion is the same as a plain W site: wrap the ONE call
            // in a single submit() job.
            //
            // `journal append` is one of the
            // nested 17s dispatch_mutex_ holders (paired with `work update`
            // below, ToolsWork.cpp) — same safe-minimum
            // release-around-the-wait fix as create_journal above.
            std::expected<std::string, Error> entry_id;
            {
                UnlockForSlowIo unlocked(deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms);
                entry_id = deps.write_queue
                               .submit([&](Storage::Database& db) { return Storage::append_entry(db, *journal_arg, *body, *provenance); })
                               .get();
            }
            if (!entry_id)
            {
                return std::unexpected(Error{.code = ErrorCode::InvalidParams, .message = "journal: " + entry_id.error().message});
            }
            return tool_result(
                "entry " + *entry_id + " appended to `" + *journal_arg + "`\n",
                nlohmann::json{{"entryId", *entry_id}, {"journal", *journal_arg}});
        }

        std::expected<nlohmann::json, Error> handle_journal_read_action(
            ToolDeps& deps, const nlohmann::json& arguments, const CallContext& context)
        {
            auto journal_arg = invalid_params(
                require_field<std::string>(arguments, "journal"),
                "journal(action=\"read\") requires a string `journal` (an existing journal's id or title)");
            if (!journal_arg)
            {
                return std::unexpected(std::move(journal_arg).error());
            }
            auto provenance = resolve_journal_scope(deps, arguments, context, Storage::Role::Viewer);
            if (!provenance)
            {
                return std::unexpected(std::move(provenance).error());
            }

            if (is_id_prefix(*journal_arg))
            {
                auto journals = Storage::list_journals(deps.db, provenance->workspace_id);
                if (!journals) { return std::unexpected(make_internal_error(journals.error().message)); }
                std::vector<std::string> ids;
                for (const auto& row : *journals)
                {
                    if (row.journal_id.starts_with(*journal_arg)) { ids.push_back(row.journal_id); }
                }
                if (!ids.empty())
                {
                    auto chosen = choose_id_prefix(*journal_arg, ids, "journal");
                    if (!chosen) { return std::unexpected(chosen.error()); }
                    *journal_arg = *chosen;
                }
            }

            std::optional<int> page;
            if (arguments.contains("page") && arguments.at("page").is_number_integer())
            {
                page = arguments.at("page").get<int>();
            }
            std::optional<int> page_size;
            if (arguments.contains("pageSize") && arguments.at("pageSize").is_number_integer())
            {
                page_size = arguments.at("pageSize").get<int>();
            }
            const auto page_request = Storage::resolve_page_request(page, page_size);

            auto result = Storage::read_journal(deps.db, *journal_arg, provenance->workspace_id, page_request);
            if (!result)
            {
                return std::unexpected(make_internal_error(result.error().message));
            }
            if (!*result)
            {
                return std::unexpected(Error{
                    .code = ErrorCode::InvalidParams,
                    .message = "journal: no journal \"" + *journal_arg + "\" in this workspace",
                });
            }
            const auto& journal_page = **result;

            nlohmann::json entries_json = nlohmann::json::array();
            std::string text = "\"" + journal_page.title + "\" — " + std::to_string(journal_page.entries.size()) + " of " +
                std::to_string(journal_page.total) + " entr" + (journal_page.total == 1 ? "y" : "ies") + " (page " +
                std::to_string(journal_page.page) + ")\n";
            for (const auto& entry : journal_page.entries)
            {
                text += entry_line(entry);
                entries_json.push_back(entry_json(entry));
            }

            return tool_result(
                std::move(text),
                nlohmann::json{
                    {"journalId", journal_page.journal_id},
                    {"title", journal_page.title},
                    {"entries", entries_json},
                    {"page", journal_page.page},
                    {"pageSize", journal_page.page_size},
                    {"total", journal_page.total},
                });
        }

        [[nodiscard]] nlohmann::json journal_summary_json(const Storage::JournalSummary& summary)
        {
            nlohmann::json out{
                {"journalId", summary.journal_id},
                {"title", summary.title},
                {"entryCount", summary.entry_count},
                {"createdAt", summary.created_at},
            };
            if (summary.last_entry_at)
            {
                out["lastEntryAt"] = *summary.last_entry_at;
            }
            return out;
        }

        // Titles/counts ONLY — never entry content (that stays behind
        // action="read" alone). This is the dashboard's own discoverability
        // path: a human should be able to find what
        // journals exist without already knowing an id/title, same as
        // Sessions/Memories are browsable. Doesn't touch the digest/recall/
        // search invisibility guarantee — those are agent content paths;
        // this returns no `body` field for anything, ever.
        std::expected<nlohmann::json, Error> handle_journal_list_action(
            ToolDeps& deps, const nlohmann::json& arguments, const CallContext& context)
        {
            auto provenance = resolve_journal_scope(deps, arguments, context, Storage::Role::Viewer);
            if (!provenance)
            {
                return std::unexpected(std::move(provenance).error());
            }

            auto journals = Storage::list_journals(deps.db, provenance->workspace_id);
            if (!journals)
            {
                return std::unexpected(make_internal_error(journals.error().message));
            }

            nlohmann::json journals_json = nlohmann::json::array();
            std::string text = std::to_string(journals->size()) + " journal" + (journals->size() == 1 ? "" : "s") + "\n";
            for (const auto& summary : *journals)
            {
                text += "  " + summary.title + " (" + summary.journal_id + ") — " + std::to_string(summary.entry_count) +
                    " entr" + (summary.entry_count == 1 ? "y" : "ies") + "\n";
                journals_json.push_back(journal_summary_json(summary));
            }

            return tool_result(std::move(text), nlohmann::json{{"journals", journals_json}});
        }
    } // namespace

    void register_journal_tools(std::vector<Server::Tool>& tools)
    {
        // The role table: create/append are Contributor writes
        // (remember/work(action="ask")'s own floor); read is Viewer — the
        // tool's own min_role, so an unrecognized/missing `action` falls
        // back to that floor rather than the (higher) per-action ones.
        std::vector<Server::ToolAction> journal_actions{
            Server::ToolAction{.name = "create", .min_role = Storage::Role::Contributor, .handler = handle_journal_create_action},
            Server::ToolAction{.name = "append", .min_role = Storage::Role::Contributor, .handler = handle_journal_append_action},
            Server::ToolAction{.name = "read", .handler = handle_journal_read_action},
            Server::ToolAction{.name = "list", .handler = handle_journal_list_action},
        };

        tools.push_back(Server::Tool{
            .name = "journal",
            .description =
                "An append-only friction/usability log — deliberately invisible to ordinary tool use (never surfaced by "
                "`digest`, `recall`, or `search` in any mode; see this tool's own `read` action, the ONLY path to entry "
                "content). Use it only when deliberately doing bug/friction-focused investigation, not during normal work. "
                "A `journal` is a named subject (e.g. \"Tool Usability\", \"MCP friction\") that accumulates immutable, "
                "timestamped entries over time — unlike `memory` (one current version per topic, supersede-on-write) or "
                "`work` (real mutability with an edit trail), an entry is NEVER edited or superseded once written; there is "
                "no update/delete path for it anywhere. action=\"create\": starts a new journal (`title`). action=\"append\": "
                "adds one entry (`journal` — an existing journal's id or title, `body`) — refuses rather than silently "
                "creating one if nothing resolves, and errors if `journal` names more than one title (pass the id instead). "
                "action=\"read\": the only way to see entry content (`journal`, `page`?, `pageSize`?) — paginated, oldest "
                "entry first. action=\"list\": every journal in the workspace — title/id/entry count/timestamps ONLY, "
                "never entry content, so it doesn't reopen the digest/recall/search exclusion; this is what a dashboard "
                "listing or a human asking \"what journals exist\" wants. Journals are workspace-scoped: pass `workspace`, "
                "or `repo` (canonical \"workspace_slug/repo_key\") to imply one. Roles: create/append need Contributor; "
                "read/list need Viewer. A "
                "plan/task/question can link TO an entry it's tracking friction against via `work`'s own `links` field "
                "(targetKind=\"journal_entry\", targetId=<entryId>) — that link is an opaque reference only (an id, never "
                "the body), so it doesn't reopen the digest/recall/search exclusion above; this tool's `read` action is "
                "still the only way to see what it says.",
            .input_schema = nlohmann::json{
                {"type", "object"},
                {"properties", nlohmann::json{
                    {"action", nlohmann::json{{"type", "string"}, {"enum", nlohmann::json::array({"create", "append", "read", "list"})}}},
                    {"title", nlohmann::json{{"type", "string"}}},
                    {"journal", nlohmann::json{{"type", "string"}}},
                    {"body", nlohmann::json{{"type", "string"}}},
                    {"page", nlohmann::json{{"type", "integer"}}},
                    {"pageSize", nlohmann::json{{"type", "integer"}}},
                    {"repo", nlohmann::json{{"type", "string"}}},
                    {"workspace", nlohmann::json{{"type", "string"}}},
                }},
                {"required", nlohmann::json::array({"action"})},
            },
            .handler = Server::make_action_dispatcher("journal", journal_actions),
            .min_role = Storage::Role::Viewer,
            .actions = std::move(journal_actions),
        });
    }
} // namespace kaarne::Mcp::Tools
