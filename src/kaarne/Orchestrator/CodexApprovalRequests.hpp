// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// One place that turns
// a live Codex adapter's pending approval requests (CodexSessionHarness::
// pending_approvals) into the JSON every surface shows, and one place that
// turns a lead's "allow once" / "deny" into the body CodexSessionHarness::
// decide_request takes -- the SAME decision code path the dashboard's
// POST /api/agent-sessions/:id/codex-requests/:requestId/decide calls.
//
// Consumers:
//   - GET /api/agent-sessions/:id/codex-requests (the dashboard feed) --
//     codex_approval_request_json, its exact pre-existing item shape;
//   - GET /internal/agent-processes/:id/codex-requests (a nested kaarne.exe
//     reads the daemon's adapter) -- codex_pending_briefs_json;
//   - the session row (AgentSessionJson), orchestrator get/sessions/wait --
//     codex_pending_approval_field: needsInput + `pendingApproval`;
//   - orchestrator(action="decide") and POST /internal/agent-processes/:id/
//     codex-requests/decide -- decide_codex_request_for_lead.
//
// Every function here is a pure projection or a single call into the
// adapter's own leaf-mutex methods: no registry, queue or storage call.

#include "kaarne/Orchestrator/CodexSessionHarness.hpp"

#include <nlohmann/json.hpp>

#include <cstddef>
#include <expected>
#include <optional>
#include <string>
#include <string_view>

namespace kaarne::Orchestrator
{
    // Bounds of the lead-facing projection: the one-line text of a request,
    // and how many requests a row's `pendingApproval.requests` lists (the
    // count is always the real one).
    inline constexpr std::size_t kCodexApprovalTextBytes = 400;
    inline constexpr std::size_t kCodexApprovalListed = 5;

    // The dashboard feed's per-request object (GET /api/agent-sessions/:id/
    // codex-requests `requests[]`), unchanged.
    [[nodiscard]] nlohmann::json codex_approval_request_json(const CodexApprovalView& view);

    // One line saying what the request asks for ("Run command: git status
    // (in D:/x) -- needs to read the primary checkout"), redacted already
    // (the view's command/reason/message are redacted by the adapter) and
    // bounded to kCodexApprovalTextBytes.
    [[nodiscard]] std::string codex_approval_text(const CodexApprovalView& view);

    // {requestId, kind, method, text, decisions} per pending request, in the
    // adapter's (arrival) order.
    [[nodiscard]] nlohmann::json codex_pending_briefs_json(const CodexApprovalSnapshot& snapshot);

    // The row field from a briefs array: null when nothing is pending, else
    // {count, requests: the first kCodexApprovalListed briefs}. A non-null
    // value means the row's needsInput is true.
    [[nodiscard]] nlohmann::json codex_pending_approval_field(const nlohmann::json& briefs);

    // A lead's decision: `decision` is "allow_once" (accept; a permissions
    // request grants every permission it asked for, for this turn only) or
    // "deny" (decline). `request_id` empty = the only pending request (more
    // than one pending -> InvalidDecision naming them). A user-input request,
    // or an MCP elicitation form with fields, needs content only a human can
    // give: allow_once is refused for those (deny still works). The decision
    // goes through CodexSessionHarness::decide_request with the adapter's own
    // current generation, so a request that vanished in between is Stale.
    // Who decides and how far the
    // decider reaches. `decided_by` ("session:<id>", "operator") rides the
    // decision body as `decidedBy` into the transcript note and server.log.
    // `worktree_root` is set for a lead that holds no lineage authority (an
    // Overseer of ANY harness variant answering its direct child): allow_once
    // then needs a file-change request whose every path (and grant root) is
    // inside that root -- codex_request_worktree_refusal -- while deny is
    // always allowed. Unset = no path limit (the operator, the Chief, a caller
    // holding the interrupt-children capability, as before).
    struct CodexLeadScope
    {
        std::string decided_by;
        std::optional<std::string> worktree_root;
    };

    // nullopt = `view` is a file-change request whose every listed path (and
    // grant root, when set) lies inside `worktree_root`; else one sentence
    // saying why a worktree-scoped lead may not accept it. The comparison is
    // lexical (slashes either way, "." and ".." resolved, relative paths taken
    // from the root, case-insensitive): a symlink inside the worktree is NOT
    // followed. A view with no paths, a full path list or a path the adapter
    // may have clipped is refused (cannot be proven inside).
    [[nodiscard]] std::optional<std::string> codex_request_worktree_refusal(const CodexApprovalView& view, std::string_view worktree_root);

    struct CodexLeadDecision
    {
        std::string request_id;
        std::string kind;
        std::string wire_decision; // what reached Codex: "accept" | "decline"
        std::string text;          // codex_approval_text of the decided request
        std::size_t still_pending = 0;
    };
    [[nodiscard]] std::expected<CodexLeadDecision, CodexDecisionFailure> decide_codex_request_for_lead(
        CodexSessionHarness& codex, std::string_view request_id, std::string_view decision, const CodexLeadScope& scope = {});
} // namespace kaarne::Orchestrator
