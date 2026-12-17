// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// "Built-in restricted default: when role == 'Ask AI' has no
// profile row, the daemon applies the kaarne workspace's Ask AI grant set."
//
// ONE resolver for every Ask AI launch the HTTP launch route makes (the
// paired device's forced Ask AI body and the desktop right-rail quick-chat,
// both of which send role "Ask AI"):
//
//  - the workspace HAS a profile/policy answering to "Ask AI" (a live
//    variant labelled "Ask AI", or a policy keyed "Ask AI" -- exactly what
//    resolve_launch_binding looks up): that row wins, through the ordinary
//    resolver, refusals included (a disabled/unapproved Ask AI variant is
//    still refused -- the built-in default never bypasses a configured row);
//  - it has NONE: the built-in default binding below -- the same policy
//    and variant shape the kaarne workspace's live "Ask AI" row carries
//    (policy "ask-ai", category assistant, no delegation/notify/capability
//    bits, ceiling unrestricted; variant "claude" on claude_code,
//    claude-sonnet-5-5, contextMode compact at 150000 tokens), pinned here
//    as constants (no schema change, no roster row is written).
//
// A session launched on the built-in default stores role "Ask AI" with NO
// policy/variant ids (agent_session.policy_id NULL, like an ad-hoc launch).
// session_authority() (RoleBinding.cpp) recognises exactly that shape --
// role "Ask AI", no binding, no frozen legacy alias -- and resolves it to
// the same built-in rows, so Server::enforce_allowed_tools, respawn/resume
// and every other authority consumer see the default set (without this default
// such a row was Unresolved: every tool refused, not respawnable).
//
// Storage-only (no registry, no mailbox, no write queue), like RoleBinding.

#include "kaarne/Error.hpp"
#include "kaarne/Mcp/RoleBinding.hpp"
#include "kaarne/Storage/AgentSessionStore.hpp"
#include "kaarne/Storage/Database.hpp"
#include "kaarne/Storage/RolePolicyStore.hpp"

#include <cstdint>
#include <expected>
#include <optional>
#include <string_view>

namespace kaarne::Mcp
{
    // The role label both Ask AI launchers send (web/views/quickChatTenant.js
    // ASK_AI_ROLE; ApiRoutes.cpp's forced device body).
    inline constexpr std::string_view kAskAiRoleLabel = "Ask AI";

    // The kaarne workspace's live "Ask AI" row
    // (`kaarne --add-agent-profile kaarne "Ask AI" --role assistant
    // --allowed-tools "search,memory,remember,work,index,graph,git"`,
    // serialized by AdminCli.cpp as a JSON array in that order, carried into
    // its v98 policy revision unchanged: policy
    // ask-ai rev 1, variant claude rev 1). Asserted by a test.
    inline constexpr std::string_view kAskAiDefaultPolicyKey = "ask-ai";
    inline constexpr std::string_view kAskAiDefaultVariantKey = "claude";
    inline constexpr std::string_view kAskAiDefaultCategory = "assistant";
    inline constexpr std::string_view kAskAiDefaultAllowedToolsJson = R"(["search","memory","remember","work","index","graph","git"])";
    inline constexpr std::string_view kAskAiDefaultHarness = "claude_code";
    inline constexpr std::string_view kAskAiDefaultModel = "claude-sonnet-5-5";
    inline constexpr std::string_view kAskAiDefaultContextMode = Storage::kContextModeCompact;
    inline constexpr std::int64_t kAskAiDefaultContextThresholdTokens = 150000;

    // agent_session-facing / launch-response selectedBy for the default.
    inline constexpr std::string_view kSelectedByBuiltinAskAiDefault = "builtin_ask_ai_default";

    // The built-in rows (policy/variant ids empty, revisions 0).
    [[nodiscard]] Storage::ResolvedPolicyBinding builtin_ask_ai_rows(std::int64_t workspace_id);

    // True when `row` is a session launched on the built-in default: role
    // "Ask AI" and no recorded binding. (The caller still checks the frozen
    // legacy alias first -- a pre-v98 row with one keeps it.)
    [[nodiscard]] bool is_builtin_ask_ai_candidate(const Storage::AgentSessionRow& row);

    // The built-in default as a launch binding for `request` (its harness
    // and launch-time values validated like resolve_launch_binding does).
    // InvalidParams = the default cannot be built for this launch.
    [[nodiscard]] std::expected<LaunchBinding, Error> builtin_ask_ai_launch_binding(
        Storage::Database& db, const LaunchBindingRequest& request);

    struct AskAiResolution
    {
        std::optional<LaunchBinding> binding;
        bool default_applied = false; // the built-in default, not a workspace row
    };

    // THE resolver for the HTTP launch route: `request.role` == "Ask AI"
    // with no `variant` in a workspace that has no Ask AI profile -> the
    // built-in default; anything else -> resolve_launch_binding unchanged.
    [[nodiscard]] std::expected<AskAiResolution, Error> resolve_launch_binding_with_ask_ai_default(
        Storage::Database& db, const LaunchBindingRequest& request);
} // namespace kaarne::Mcp
