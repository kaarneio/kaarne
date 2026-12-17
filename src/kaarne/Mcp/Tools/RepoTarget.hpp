// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include "kaarne/Mcp/CallContext.hpp"
#include "kaarne/Mcp/Error.hpp"
#include "kaarne/Storage/Database.hpp"
#include "kaarne/Storage/SymbolStore.hpp"
#include "kaarne/Storage/WorkspaceStore.hpp"
#include "kaarne/Storage/WriteQueue.hpp"

#include <nlohmann/json.hpp>

#include <chrono>
#include <expected>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>

// authorize_repo_target/resolve_repo_argument moved out of
// Server (they only ever read/wrote `db`, never anything Server-specific)
// into free functions here — shared by five tools (index, forget_file,
// index_directory, search, graph) *and* the two ingest handlers
// (negotiate, commit) in HttpServer.cpp/Server.cpp, none of which need to
// know Server exists to call them.
namespace kaarne::Mcp::Tools
{
    // The finer-grained authorization layer —
    // enforce_role (dispatch policy, stays with Server) is deliberately
    // workspace-agnostic; this one runs once `repo_root` is known and
    // checks the caller's role in THAT repo's specific workspace. A no-op
    // for stdio (`context.transport != Http`) — the operator context's
    // free-text/cwd-default convention stands
    // unchanged, the divergence being explicit in `CallContext::transport`
    // rather than inferred. Over HTTP: `repo_root` must name an existing,
    // indexed repo (InvalidParams otherwise — HTTP callers cannot
    // bootstrap a brand-new repo; that stays an operator/stdio action,
    // same as `--assign-repo` already requires the repo to exist first)
    // that is assigned to a workspace (Forbidden otherwise) the caller
    // holds at least `min_role` in (Forbidden otherwise).
    [[nodiscard]] std::expected<void, Error> authorize_repo_target(
        Storage::Database& db, std::string_view repo_root, const CallContext& context, Storage::Role min_role);

    // `repo` is a MANDATORY argument
    // for `index`/`index_directory`/`forget_file` on BOTH transports — no
    // stdio cwd-default, no HTTP-only enforcement. `repo_arg` must already
    // be the canonical `"workspace_slug/repo_key"` string;
    // `tool_name` is only used to word the InvalidParams
    // message. Behavior by transport, after validating the format itself:
    // stdio auto-creates the named WORKSPACE if it doesn't exist yet
    // (`find_or_create_workspace` — the repo row itself is created, if
    // new, by the caller's own subsequent index_file/plan_directory_index
    // call, same as always; this function does not write the repo) —
    // it is the local-on-PC version, so it may create a project and
    // workspace; HTTP still requires the
    // repo to already exist and be assigned (delegates to
    // authorize_repo_target unchanged). Returns the
    // validated `repo_arg` back as the `repo_root_path` string to use —
    // this function's whole job is "is this a legitimate target," not
    // choosing what to pass downstream.
    //
    // `write_queue` added —
    // the stdio auto-create branch below calls Storage::
    // find_or_create_workspace (an RW-hybrid), which is
    // routed through the process's one WriteQueue
    // instead of calling Storage directly. Every real caller already has
    // one available (ToolDeps::write_queue, wrapping the exact same `db`
    // passed here — never a second WriteQueue over the same connection).
    //
    // `dispatch_mutex_held_by_caller`/`note_dispatch_unlocked_ms` added —
    // this free function has no ToolDeps of its own to read
    // Mcp::UnlockForSlowIo's two constructor args from (it's called with
    // plain `db`/`write_queue` references, not a ToolDeps&), so every real
    // caller threads its OWN ToolDeps' two fields straight through instead
    // (ToolsIndex.cpp's three call sites all do). Both default to their
    // ToolDeps-default equivalents (nullptr / a no-op) so a direct-handler
    // test that doesn't pass them keeps behaving exactly as before this
    // task — same "nothing to unlock, nothing to report" no-op
    // UnlockForSlowIo's own header comment (ToolDeps.hpp) documents for a
    // null mutex.
    //
    // The argument is a NAME, read through
    // Storage::resolve_repo_name (live slug/key, then rename_map, then the legacy root_path). A name
    // that answers to a repo already bound to a workspace (or found through the map) creates nothing and
    // binds nothing: `root_path` is that repo's own id seed and every downstream call takes it. Only a
    // name nothing answers to (or a legacy root_path whose repo has no workspace yet) keeps the stdio
    // auto-create; its slug half is read live and then through the map, and a slug that was renamed is
    // refused naming the new one -- a stale slug never re-creates a workspace.
    struct ResolvedRepoArgument
    {
        std::string root_path;  // the repo's id seed (repo.root_path), or the argument itself for a new repo
        std::string live_name;  // the name the repo answers to now (the argument for a new repo)
        std::string note;       // "\"<arg>\" is now called \"<live>\"" when the argument is not the live name
        bool existing = false;  // a repo row already answers to the argument
        // Stdio only: the workspace slug the caller binds the repo to after its own index_file /
        // create_repo (a new repo, or a legacy row with no workspace). nullopt: bind nothing.
        std::optional<std::string> bind_workspace;
    };

    [[nodiscard]] std::expected<ResolvedRepoArgument, Error> resolve_repo_argument(
        Storage::Database& db, Storage::WriteQueue& write_queue, std::string_view repo_arg, const CallContext& context,
        Storage::Role min_role, std::string_view tool_name, std::mutex* dispatch_mutex_held_by_caller = nullptr,
        std::function<void(std::chrono::milliseconds)> note_dispatch_unlocked_ms = {});

    // The read-only form of resolve_repo_argument for a tool whose
    // `repo` argument only SELECTS an existing repo (search, graph, work, journal, remember, digest, recall,
    // memory rescope, HTTP ingest): the name goes through Storage::resolve_repo_name (live slug/key, then
    // rename_map, then the legacy root_path), so an old name of a renamed or moved repo answers to its one
    // row. nullopt: no repo answers (each caller keeps its own "never indexed" answer). Over HTTP the
    // caller's role is checked on the row's own seed (authorize_repo_target). Never creates or binds.
    [[nodiscard]] std::expected<std::optional<Storage::ResolvedRepoName>, Error> find_named_repo(
        Storage::Database& db, std::string_view repo_arg, const CallContext& context, Storage::Role min_role);

    // The runner job holding repo `repo_id` under ANY of its names. A
    // hold of record lists the names the job was given: move_repo / move_root / rename_path hold the id seed
    // (repo.root_path), rename_workspace holds the live names of the day ("<from>/<key>"), which differ from
    // the seed once a repo was moved and from today's live name once the rename applied. A held name matches
    // when it is `root_path` or `live_name`, or when Storage::resolve_repo_name takes it to `repo_id`.
    // Holding states and order as Storage::find_job_holding_repo (prepared, running, interrupted, failed;
    // oldest first), read through list_jobs (its 500-row cap bounds the scan). nullopt = none.
    [[nodiscard]] std::expected<std::optional<std::string>, Error> find_job_holding_named_repo(
        Storage::Database& db, std::int64_t repo_id, std::string_view root_path, std::string_view live_name);

    // A call whose `workspace` argument is a slug that
    // rename_workspace renamed worked through rename_map; its answer gets ONE line naming the new slug: a
    // text item "[NAME] workspace \"<old>\" is now called \"<new>\"" after the tool's own, and
    // structuredContent.nameNote. A live slug, no `workspace` string or a read error leaves `result` as it is.
    // Server::handle_tools_call calls it on every successful tool result.
    void note_renamed_workspace_argument(Storage::Database& db, const nlohmann::json& arguments, nlohmann::json& result);
} // namespace kaarne::Mcp::Tools
