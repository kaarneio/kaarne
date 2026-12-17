// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include "kaarne/Mcp/Server.hpp"

#include <optional>
#include <string>
#include <vector>

// Agent-facing worktree operations bind into a NEW `git` grouped tool
// rather than the orchestrator tool or a bolt-on to an existing one; the
// tool grows into a fuller git surface over time.
//
// It also carries the agent-facing read verbs (log/status/diff/show/rev_parse/branch_contains/
// rev_list_count) and write verbs (add/commit/rebase/cherry_pick in the
// caller's own worktree; merge --ff-only into the primary checkout),
// every write gated by RoleCapabilities.hpp — the same table the
// kaarne-guard-git Bash hooks enforce (ToolsGit.cpp's own comment block).
namespace kaarne::Mcp::Tools
{
    // worktree_create/worktree_list/worktree_remove plus the read/write
    // verbs above. Registered via KAARNE_TOOL_GROUPS.
    void register_git_tools(std::vector<Server::Tool>& tools);

    // The
    // git tool's own answer to "which checkout is the primary" for THIS
    // process (KAARNE_PROJECT_ROOT, then KAARNE_REPO_ROOT, then the
    // daemon-coords sidecar under `caller_working_dir`; an env value naming a
    // LINKED worktree resolves to that worktree's main checkout). Exposed for
    // tests and diagnostics; the tool's read/write classification uses the
    // same resolution.
    struct GitPrimaryCheckout
    {
        std::optional<std::string> path; // nullopt = unresolved (fail closed)
        std::string source;               // "KAARNE_PROJECT_ROOT" | "KAARNE_REPO_ROOT" | "daemon-coords sidecar"
        std::string linked_worktree;      // the env value that named a linked worktree, when mapped
        std::string description;          // the text the refusals print
    };
    [[nodiscard]] GitPrimaryCheckout resolve_git_primary_checkout(ToolDeps& deps, const std::string& caller_working_dir);
} // namespace kaarne::Mcp::Tools
