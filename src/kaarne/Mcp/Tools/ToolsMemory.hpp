// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include "kaarne/Mcp/CallContext.hpp"
#include "kaarne/Mcp/Error.hpp"
#include "kaarne/Mcp/Server.hpp"
#include "kaarne/Mcp/ToolDeps.hpp"

#include <nlohmann/json.hpp>

#include <expected>
#include <string>
#include <string_view>
#include <vector>

namespace kaarne::Mcp::Tools
{
    // remember/memory.
    void register_memory_tools(std::vector<Server::Tool>& tools);

    // "where is this caller working?", answered as a workspace scope.
    // Shared by digest/recall/remember (ToolsMemory.cpp) and search
    // (ToolsSearch.cpp), and meant for the rescope tool too.
    struct CwdScope
    {
        enum class Source
        {
            None,    // nothing to resolve from: the tool keeps its own legacy default
            Cwd,     // an explicit `cwd` argument
            Session, // the calling session's last touched cwd
        };
        Source source = Source::None;
        std::string cwd;
        // true: `cwd` sits under a registered repo's local root (resolve_path_owner,
        // longest-root-wins); workspace_slug/repo_key name it. false with a
        // resolved source: global only (no workspace).
        bool registered = false;
        std::string workspace_slug;
        std::string repo_key;
        // True when
        // the workspace/repo came from the calling nested session's RECORDED
        // launch scope (agent_session.workspace_id + scope_repo_id), not from
        // resolving `cwd`. `cwd` still names the path the call carried.
        bool launch_scope = false;

        [[nodiscard]] bool resolved() const { return source != Source::None; }

        // The provenance stamp: "workspace=<slug> (from cwd)" /
        // "repo=global (cwd not registered)", "session cwd" for Source::Session,
        // "workspace=<slug> (from session launch scope)" for a launch scope.
        [[nodiscard]] std::string stamp() const;
    };

    // One path -> its workspace scope (Source::Cwd). Over HTTP a repo in a
    // workspace the caller has no standing in reads as unregistered, same as
    // session(action="whereami").
    //
    // On stdio, inside a nested per-session process
    // (ToolDeps::own_agent_session_id, the identity threaded
    // into the spawned session's MCP), the session's recorded launch scope is
    // consulted FIRST -- its workspace, plus its scope repo when one was
    // recorded -- and wins over resolving `cwd` (scope != cwd),
    // so a worktree under no registered root still serves
    // the launch workspace. Prioritised, not hard-walled: every caller checks
    // an explicit `repo`/`workspace` argument before calling this. A session
    // row not (yet) found falls back to the cwd resolution unchanged.
    [[nodiscard]] std::expected<CwdScope, Error> scope_for_cwd(ToolDeps& deps, const CallContext& context, std::string_view cwd);

    // The default scope of a call that passed neither `repo` nor `workspace`
    // (the caller checks that): first an explicit `cwd` argument; then, on
    // stdio only, the calling session's last touched cwd -- the
    // kind='session' memory row `touch` writes, found through the call's
    // `sessionId` argument, else the session id the last `touch` on this
    // stdio process carried, else this nested process's own agent session
    // (its harness session's row, else its recorded working_dir). Source::None
    // when none of those exists.
    [[nodiscard]] std::expected<CwdScope, Error> default_scope_for_call(
        ToolDeps& deps, const CallContext& context, const nlohmann::json& arguments);
} // namespace kaarne::Mcp::Tools
