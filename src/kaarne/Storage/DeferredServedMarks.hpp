// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// What a digest/recall computed for a
// Codex turn would have written to the served ledgers (digest_served,
// memory_served) at compute time. A Claude hook's digest/recall writes them at
// once: the hook's answer IS the delivery. A Codex turn is delivered later and
// can be lost in between, so SessionDelivery writes these only when turn/start
// is accepted (Storage::apply_deferred_served_marks, MemoryStore.hpp).
// Its own header: ToolDeps and the delivery worker need the shape, not MemoryStore.

#include <string>
#include <vector>

namespace kaarne::Storage
{
    struct DeferredServedMarks
    {
        bool digest = false;
        std::vector<std::string> digest_ids;
        std::vector<std::string> recall_ids;

        [[nodiscard]] bool empty() const { return !digest && digest_ids.empty() && recall_ids.empty(); }
    };
} // namespace kaarne::Storage
