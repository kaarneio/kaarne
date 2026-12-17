// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// Prompt macros: the ONE place a launch turns its locals into macro values
// and expands its Kaarne-delivered text, shared by every site that builds a session's instructions:
//
//   1. orchestrator(action="launch")            Mcp/Tools/ToolsOrchestrator.cpp handle_orchestrator_launch_action
//      (handoff / fanout / vote / the context-rotation successor reuse that handler)
//   2. POST /api/agent-sessions                  Mcp/ApiRoutes.cpp
//   3. GET /api/workspaces/:slug/launch-payload  Mcp/ApiRoutes.cpp -> Orchestrator/LaunchPayload.cpp
//   4. respawn (interrupt-respawn, /resume)      Mcp/ApiRoutes.cpp resolve_respawn_instructions / expand_respawn_text
//   5. resume preflight (before the live process is killed)  Mcp/ApiRoutes.cpp
//   6. rotation successor                        Mcp/Tools/ToolsOrchestrator.cpp rotate_session -> site 1
//
// Each site: lint_launch_text (before any worktree or branch exists) -> build_macro_context (after the
// worktree and the origin are known) -> expand_launch_text per part -> resolve_launch_instructions (the join,
// LaunchInstructions.hpp, unchanged). tests/twin_sites_test.cpp greps the six sites for these calls.
//
// Raw text stays raw wherever it is stored (role revisions, launch_context on the row, brief files); only the
// spawned harness sees expanded bytes. A part without `{{` is returned byte-identical. The daemon token is never a
// value here -- daemon_url is the URL only.

#include "kaarne/Orchestrator/PromptMacros.hpp"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace kaarne::Storage
{
    class Database;
}

namespace kaarne::Orchestrator
{
    // What a launch site already holds when it builds a session's instructions. Empty strings / nullopt mean
    // "this launch has none" -- build_macro_context decides which of those become an absent (unavailable) macro
    // and which an empty one (parent_session/parent_role/depth are empty at the root).
    struct LaunchLocals
    {
        std::optional<std::int64_t> workspace_id; // -> workspace (slug), workspace_name (label, else slug)
        std::filesystem::path repo_root;          // canonical PRIMARY root; empty = none (-> repo, repo_root absent)
        std::string working_dir;
        std::optional<std::filesystem::path> worktree_path; // nullopt = no worktree (worktree/branch absent)
        std::string branch;
        std::string base_commit; // empty = unknown (absent)
        // The pre-worktree lint pass of a worktree:true launch: the worktree does not exist yet, so the
        // worktree/branch/base_commit/build_dir macros are AVAILABLE as placeholders (their values are
        // filled after create_worktree).
        bool worktree_pending = false;
        std::optional<std::string> role;       // the variant label the row stores; nullopt = no role
        std::optional<std::string> policy_key; // nullopt = no binding
        std::optional<std::string> variant;    // the variant key; nullopt = no binding
        std::string harness;
        std::string model;
        std::string instruction_mode; // replace | append
        std::string origin_kind;      // task | plan | question | ""
        std::string origin_id;
        std::string parent_session_id; // "" at the root
        std::string parent_role;
        int depth = 0;          // the new session's depth; 0 (the root) renders empty
        std::string daemon_url; // the URL handed to the child as KAARNE_DAEMON_URL; "" = none handed
        // Minted only once the process exists: absent while the SYSTEM text is built, present for the prompt
        // channel. A placeholder during the pre-worktree lint.
        std::string session_id;
        std::string date; // YYYY-MM-DD; empty = today (UTC)
    };

    // The value map for one launch: the locals above, the roots (RootsConfig), the host (kaarne_home, install_dir,
    // os) and ONE work-store lookup of the origin (task -> plan -> goal/stage ids, inherited live; titles one-lined
    // for the prompt channel). `referenced` (the macro names the launch's text uses, see referenced_macro_names)
    // limits the plan/goal/stage lookups to texts that need them; nullptr = look everything up. A failed lookup
    // leaves those macros absent, never fails the build.
    [[nodiscard]] PromptMacros::MacroContext build_macro_context(
        const LaunchLocals& locals, Storage::Database& db, const std::vector<std::string>* referenced = nullptr);

    // The five Kaarne-delivered parts of a launch, as stored (raw) or as handed to the harness (expanded).
    struct LaunchTextParts
    {
        std::string endpoint_prompt; // system channel
        std::string role_text;       // system channel (the bound policy revision's system_prompt_append)
        std::string launch_context;  // system channel (it joins the system/developer text)
        std::string prompt;          // prompt channel (the first user message's per-launch delta)
        std::string brief;           // prompt channel (the brief text appended after the prompt)
        std::string brief_ref;       // label only, for messages
    };

    enum class LaunchTextScope
    {
        system, // endpoint_prompt, role_text, launch_context
        prompt, // prompt, brief
        all,
    };

    struct ExpandedLaunchText
    {
        LaunchTextParts parts; // expanded where in scope; parts out of scope are copied raw
        // Empty when every part in scope expanded; otherwise the refusal text, naming each failing part and the
        // engine's reason (an unknown name lists the known names).
        std::string error;
        // "<name> (<part>)" for every `{{x?}}` / `{{x|d}}` that had no value and fell back -- information for
        // launch_warnings, never a refusal.
        std::vector<std::string> fell_back;

        [[nodiscard]] bool ok() const { return error.empty(); }
    };

    [[nodiscard]] ExpandedLaunchText expand_launch_text(
        const LaunchTextParts& raw, const PromptMacros::MacroContext& ctx, LaunchTextScope scope);

    // The pre-worktree pass: expands every part against PROVISIONAL contexts built from `provisional` (the caller
    // sets worktree_pending for a worktree:true launch) -- the system parts without a session id, the prompt parts
    // with a placeholder one, exactly as the real expansion will see them -- and returns the refusal text, or ""
    // when the launch may proceed. Catches unknown names (listing the known ones), malformed `{{`, channel misuse
    // and plain macros that cannot have a value (`{{task_id}}` with no origin task) before anything is created.
    [[nodiscard]] std::string lint_launch_text(const LaunchTextParts& raw, LaunchLocals provisional, Storage::Database& db);

    // The refusal sentence a site prefixes to lint/expansion errors.
    [[nodiscard]] std::string launch_text_refusal(std::string_view site, std::string_view error);

    // One launch_warnings line for the fell-back optional forms; "" when there are none.
    [[nodiscard]] std::string launch_text_warning(const std::vector<std::string>& fell_back);

    // True when any part contains `{{` -- the only case in which a site builds a context at all (a launch without
    // macros does no extra lookup and stays byte-identical).
    [[nodiscard]] bool launch_text_has_macros(const LaunchTextParts& raw);

    // Every known macro name the parts reference (any channel, any form), first-use order, no repeats.
    [[nodiscard]] std::vector<std::string> referenced_macro_names(const LaunchTextParts& raw);

    // Free text Kaarne composes into a prompt (a task body, a question, a transcript summary) is data, not a
    // template: every `{{` becomes `\{{`, which expand_prompt_macros renders back to the original bytes exactly.
    [[nodiscard]] std::string escape_prompt_macros(std::string_view text);
} // namespace kaarne::Orchestrator
