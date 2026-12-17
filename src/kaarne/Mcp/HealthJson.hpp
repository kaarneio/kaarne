// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The `health` object
// GET /api/version carries -- Storage::hang_health() rendered as JSON. Pure
// and DB-free, so the public version route can embed it and a test can call
// it without a server.
//
//   { "ok": bool,                     // true = nothing stalled, no lead overdue
//     "sampledAt": "<iso utc>"|null,  // when the watchdog last ticked (null: not yet)
//     "stalls": [ { kind, name, site, ageMs, limitMs, severity, dumpPath, count, oldestAgeMs } ],
//                                    // one entry per (kind, name, site), first-seen order:
//                                    count = members, oldestAgeMs = ageMs = the oldest
//                                    // member's age, limitMs from it, severity critical if any member
//                                    // is, dumpPath the first non-empty one
//     "leads":  [ { sessionId, role, contextTokens, ageMs, warned } ] }

#include "kaarne/Storage/HangHealth.hpp"

#include <nlohmann/json.hpp>

namespace kaarne::Mcp
{
    [[nodiscard]] nlohmann::json hang_health_json(const Storage::HangHealthSnapshot& snapshot);
    // The live registry.
    [[nodiscard]] nlohmann::json hang_health_json();
} // namespace kaarne::Mcp
