// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Mcp/Tools/RepoTarget.hpp"

#include "kaarne/Mcp/ToolDeps.hpp"
#include "kaarne/Storage/JobStore.hpp"


namespace kaarne::Mcp::Tools
{
    std::expected<void, Error> authorize_repo_target(
        Storage::Database& db, std::string_view repo_root, const CallContext& context, Storage::Role min_role)
    {
        // Stdio/operator context: today's behavior stands (cwd default,
        // free-text repo matched against root_path); it is the
        // single-machine product and it works. No membership
        // concept applies to a caller who IS the machine's own operator.
        if (context.transport != CallContext::Transport::Http)
        {
            return {};
        }

        // context.principal is guaranteed non-nullopt here: every /mcp
        // request already passed the bearer-token check in
        // HttpServer.cpp before dispatch() ever runs.
        auto repo_id = Storage::find_repo_id(db, repo_root);
        if (!repo_id)
        {
            return std::unexpected(make_internal_error(repo_id.error().message));
        }
        if (!*repo_id)
        {
            return std::unexpected(Error{
                .code = ErrorCode::InvalidParams,
                .message = "\"" + std::string(repo_root) +
                    "\" has never been indexed — an operator must index it (stdio) and assign it to a workspace (--assign-repo) first; "
                    "HTTP callers cannot bootstrap a brand-new repo",
            });
        }

        auto workspace_id = Storage::repo_workspace_id(db, **repo_id);
        if (!workspace_id)
        {
            return std::unexpected(make_internal_error(workspace_id.error().message));
        }
        if (!*workspace_id)
        {
            return std::unexpected(make_forbidden(
                "\"" + std::string(repo_root) + "\" is not assigned to any workspace yet — ask an operator to run --assign-repo"));
        }

        auto role = Storage::membership_role(db, **workspace_id, context.principal->principal_id);
        if (!role)
        {
            return std::unexpected(make_internal_error(role.error().message));
        }
        if (!*role || **role < min_role)
        {
            return std::unexpected(make_forbidden("insufficient role in the workspace \"" + std::string(repo_root) + "\" is assigned to"));
        }
        return {};
    }

    std::expected<ResolvedRepoArgument, Error> resolve_repo_argument(
        Storage::Database& db, Storage::WriteQueue& write_queue, std::string_view repo_arg, const CallContext& context,
        Storage::Role min_role, std::string_view tool_name, std::mutex* dispatch_mutex_held_by_caller,
        std::function<void(std::chrono::milliseconds)> note_dispatch_unlocked_ms)
    {
        if (repo_arg.empty())
        {
            return std::unexpected(Error{
                .code = ErrorCode::InvalidParams,
                .message = std::string(tool_name) + ": `repo` is required — pass the canonical \"workspace_slug/repo_key\" this repo belongs to",
            });
        }

        auto parsed = Storage::parse_canonical_repo(repo_arg);
        if (!parsed)
        {
            return std::unexpected(Error{
                .code = ErrorCode::InvalidParams,
                .message = std::string(tool_name) + ": `repo` must be \"workspace_slug/repo_key\" (e.g. \"main/my-repo\"), got \"" +
                    std::string(repo_arg) + "\"",
            });
        }

        ResolvedRepoArgument out;
        out.root_path = std::string(repo_arg);
        out.live_name = std::string(repo_arg);

        // The name first goes through the one repo-name resolver
        // (read-only). A repo that answers to it keeps its own seed, workspace and key: nothing below
        // creates a workspace or re-binds it -- a stale name can no longer undo a move or a rename.
        auto resolved = Storage::resolve_repo_name(db, repo_arg);
        if (!resolved)
        {
            return std::unexpected(make_internal_error(resolved.error().message));
        }
        const bool unassigned_legacy =
            *resolved && !(*resolved)->workspace_id && (*resolved)->matched_by == Storage::RepoNameMatch::Legacy;
        if (*resolved)
        {
            out.existing = true;
            out.root_path = (*resolved)->root_path;
            out.live_name = (*resolved)->live_name;
            out.note = (*resolved)->note;
        }

        // Stdio/operator: the trusted, single-machine context may create
        // both the workspace and (via the caller's own subsequent
        // index_file/plan_directory_index call — this function never
        // writes a repo row itself) the repo. HTTP takes no action here;
        // authorize_repo_target below still requires both to already
        // exist. Only for a name no repo answers to, or a legacy
        // root_path whose repo was never bound to a workspace (the binding
        // the caller makes then moves nothing).
        if (context.transport != CallContext::Transport::Http && (!*resolved || unassigned_legacy))
        {
            // The slug half read live, then through rename_map. A renamed slug is refused with the
            // new one named: re-creating it would split the workspace in two.
            auto slug = Storage::resolve_workspace_slug(db, parsed->first);
            if (!slug)
            {
                return std::unexpected(make_internal_error(slug.error().message));
            }
            if (*slug && (*slug)->renamed)
            {
                return std::unexpected(Error{
                    .code = ErrorCode::InvalidParams,
                    .message = std::string(tool_name) + ": workspace " + (*slug)->note + " — pass \"" + (*slug)->slug + "/" + parsed->second +
                        "\"; nothing was created",
                });
            }
            if (!*slug)
            {
                // find_or_create_workspace
                // is an RW-hybrid — the whole find-then-maybe-create
                // logic stays inside Storage's own free function, so wrapping
                // this one call in a single submit() job is the whole
                // conversion (no TOCTOU risk introduced or removed either way).
                //
                // result needed (a failed create fails this resolve, which
                // every real caller propagates) — release
                // dispatch_mutex_held_by_caller (this function's own copy of
                // ToolDeps::dispatch_mutex_held_by_caller, see this function's
                // own header comment) around JUST the wait.
                std::expected<std::int64_t, Error> workspace_id;
                {
                    UnlockForSlowIo unlocked(dispatch_mutex_held_by_caller, note_dispatch_unlocked_ms);
                    workspace_id =
                        write_queue.submit([&](Storage::Database& wq_db) { return Storage::find_or_create_workspace(wq_db, parsed->first); }).get();
                }
                if (!workspace_id)
                {
                    return std::unexpected(make_internal_error(workspace_id.error().message));
                }
            }
            out.bind_workspace = parsed->first;
        }

        if (auto authorized = authorize_repo_target(db, out.root_path, context, min_role); !authorized)
        {
            return std::unexpected(std::move(authorized).error());
        }

        return out;
    }

    std::expected<std::optional<Storage::ResolvedRepoName>, Error> find_named_repo(
        Storage::Database& db, std::string_view repo_arg, const CallContext& context, Storage::Role min_role)
    {
        auto resolved = Storage::resolve_repo_name(db, repo_arg);
        if (!resolved)
        {
            return std::unexpected(make_internal_error(resolved.error().message));
        }
        if (!*resolved)
        {
            return std::optional<Storage::ResolvedRepoName>{};
        }
        if (auto authorized = authorize_repo_target(db, (*resolved)->root_path, context, min_role); !authorized)
        {
            return std::unexpected(std::move(authorized).error());
        }
        return std::move(*resolved);
    }

    std::expected<std::optional<std::string>, Error> find_job_holding_named_repo(
        Storage::Database& db, std::int64_t repo_id, std::string_view root_path, std::string_view live_name)
    {
        // The holding states find_job_holding_repo reads (JobStore.cpp), oldest first like it.
        auto rows = Storage::list_jobs(
            db, Storage::JobListFilter{.statuses = {"prepared", "running", "interrupted", "failed"}, .kind = "", .source = "runner", .limit = 500});
        if (!rows)
        {
            return std::unexpected(make_internal_error(rows.error().message));
        }
        for (auto row = rows->rbegin(); row != rows->rend(); ++row)
        {
            for (const auto& held : row->repos)
            {
                if (held == root_path || (!live_name.empty() && held == live_name))
                {
                    return std::optional<std::string>{row->job_id};
                }
                // An older name of this repo (a rename_workspace job lists "<from>/<key>"; once it applied,
                // that name answers through rename_map): the same repo row means the same hold.
                auto resolved = Storage::resolve_repo_name(db, held);
                if (!resolved)
                {
                    return std::unexpected(make_internal_error(resolved.error().message));
                }
                if (*resolved && (*resolved)->repo_id == repo_id)
                {
                    return std::optional<std::string>{row->job_id};
                }
            }
        }
        return std::optional<std::string>{};
    }

    // `workspace` given as a slug that rename_workspace renamed. The tool answered
    // through rename_map (find_workspace_id / resolve_workspace_slug); the answer gets ONE line naming the
    // new slug -- a text item after the tool's own and structuredContent.nameNote. A read error, a live slug
    // or no `workspace` argument leaves the result exactly as the tool made it.
    void note_renamed_workspace_argument(Storage::Database& db, const nlohmann::json& arguments, nlohmann::json& result)
    {
        if (!arguments.is_object() || !result.is_object())
        {
            return;
        }
        const auto found = arguments.find("workspace");
        if (found == arguments.end() || !found->is_string())
        {
            return;
        }
        auto resolved = Storage::resolve_workspace_slug(db, found->get<std::string>());
        if (!resolved || !*resolved || !(*resolved)->renamed)
        {
            return;
        }
        const std::string line = "workspace " + (*resolved)->note;
        if (auto content = result.find("content"); content != result.end() && content->is_array())
        {
            content->push_back(nlohmann::json{{"type", "text"}, {"text", "[NAME] " + line}});
        }
        if (auto structured = result.find("structuredContent"); structured != result.end() && structured->is_object())
        {
            (*structured)["nameNote"] = line;
        }
    }
} // namespace kaarne::Mcp::Tools
