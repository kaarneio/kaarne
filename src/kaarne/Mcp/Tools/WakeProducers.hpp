// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The producer side of
// the wake_event queue for tool handlers that are NOT already inside a
// write-queue job. The recording itself (and the one "which lead?" lookup,
// Storage::wake_lead_of) lives in Storage/WakeEventStore.hpp; these wrappers
// only run it through the write queue with the dispatch mutex released
// around the wait. Best-effort by construction: a failure is logged inside
// the store and never reaches the caller.

#include "kaarne/Mcp/ToolDeps.hpp"
#include "kaarne/Storage/WakeEventStore.hpp"
#include "kaarne/Storage/WriteQueue.hpp"

#include <expected>
#include <optional>
#include <string>
#include <string_view>

namespace kaarne::Mcp::Tools
{
    // Wakes the lead of `origin_session_id` (its spawned_by parent today).
    // A bare operator (nullopt / empty origin) and a root session record nothing.
    inline void record_wake_for_lead(
        ToolDeps& deps, const std::optional<std::string>& origin_session_id, std::string_view kind, std::string_view subject_id,
        std::string_view payload)
    {
        if (!origin_session_id || origin_session_id->empty())
        {
            return;
        }
        UnlockForSlowIo unlocked(deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms);
        (void)deps.write_queue
            .submit([&](Storage::Database& db) {
                Storage::wake_lead(db, *origin_session_id, kind, subject_id, payload);
                return std::expected<void, Error>{};
            })
            .get();
    }
} // namespace kaarne::Mcp::Tools
