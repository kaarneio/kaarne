// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The memory layer
// for harnesses that have no hook surface Kaarne can configure (Codex today).
// A Claude session gets its digest and per-prompt recall from the
// .claude/settings.json hooks (KaarneInitHooks.cpp); a Codex session gets the
// SAME two results from the daemon, deterministically, at the delivery
// boundary: SessionDelivery::drain_once asks a MemoryContextProvider for the
// context of each turn it is about to start and hands it to the adapter as a
// separate input item after the stored text (SessionHarness::
// prepare_delivery_with_memory) -- the place a Claude hook's additionalContext
// takes too. The stored text, the mailbox row, the delivery attempt's body and
// the transcript's user echo stay the original prompt; nothing is written to
// the role snapshot or the launch instructions.
//
// Orchestrator-level on purpose: the provider is a plain callable installed
// on AgentSessionRegistry (set_memory_context_provider), so this layer never
// depends on Mcp. The daemon's provider (Mcp/CodexMemoryContext.hpp) runs the
// registered `session` tool's digest + recall handlers.

#include "kaarne/Error.hpp"
#include "kaarne/Storage/DeferredServedMarks.hpp"

#include <cstddef>
#include <expected>
#include <functional>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>

namespace kaarne::Orchestrator
{
    struct MemoryContextRequest
    {
        // The Kaarne agent_session id (the board row): its recorded launch
        // workspace scopes digest/recall, exactly like a Claude hook's.
        std::string session_id;
        // The harness thread the turn starts on. It plays the role of Claude's
        // ${session_id}: the once-per-sitting digest guard and the recall
        // served ledger are keyed on it, so a resumed thread (whose history
        // already holds the digest) is not briefed twice, and a fresh thread is.
        std::string thread_id;
        // Non-empty = the turn belongs to a NATIVE harness sub-agent, not to
        // the session itself -- declined, the same rule as Claude's
        // ${agent_id}. Kaarne's delivery only ever starts turns
        // on the session's own primary thread, so it passes "" there; a Codex
        // sub-agent's turns are started by Codex and never reach Kaarne's
        // delivery at all. Orchestrated child SESSIONS (spawned_by a lead) are
        // sessions in their own right and are never excluded.
        std::string agent_id;
        // The ORIGINAL user text of the message (never the augmented one).
        std::string prompt;
    };

    // One turn's context, and the served-ledger marks that context implies:
    // the delivery worker writes them only when the turn is accepted,
    // so a turn lost before that gets its full context again. Implicit from a
    // string: a provider with no ledger of its own has nothing to mark.
    struct MemoryContext
    {
        MemoryContext() = default;
        MemoryContext(std::string context) : text(std::move(context)) {}

        std::string text;
        Storage::DeferredServedMarks served;
        // Set by the worker: the thread the marks belong to.
        std::string thread_id;
    };

    // Returns the context to add to the turn (empty text = nothing for this turn). The caller
    // treats an Error as "nothing" (and logs it): a turn is never held back
    // because memory retrieval failed. The provider bounds its own wait and
    // must return promptly once `stop` is requested.
    using MemoryContextProvider = std::function<std::expected<MemoryContext, Error>(const MemoryContextRequest&, std::stop_token stop)>;

    // The hard ceiling on the context added to one turn (digest 3000 + recall
    // 800 by default, plus notices and the frame).
    inline constexpr std::size_t kMaxMemoryContextBytes = 8 * 1024;

    // `context` trimmed (surrounding whitespace) and capped at
    // kMaxMemoryContextBytes (UTF-8 safe, with a visible marker when cut).
    [[nodiscard]] std::string bound_memory_context(std::string_view context);

    // The text of the separate input item the harness receives after the
    // sender's own text (Codex: turn/start input[1]; input[0] stays the stored
    // text byte for byte): `context` bounded, inside a labelled block. Empty
    // `context` -> "" (no item at all).
    [[nodiscard]] std::string format_memory_context_item(std::string_view context);
} // namespace kaarne::Orchestrator
