// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The outbound command channel's own durable
// per-runner queue -- "runner holds an outbound connection asking for
// work; server queues per-runner commands: launch, follow-up message,
// interrupt, cancel. Heartbeat rides the same channel." See Schema.cpp's
// own comment on the `runner_command` table for the storage-shape
// reasoning (kept entirely separate from agent_session; delivery is a
// DIFFERENT concern from session state).
//
// v1 scope (server-runner-renamed-honestly plus one client runner proving
// the channel): this
// store proves the MECHANISM (enqueue, poll, at-most-once delivery) end
// to end. It does NOT wire POST /api/agent-sessions to route a launch
// through here when a non-server runner is chosen -- that deeper
// integration needs the transcript relay to exist first,
// or a launch onto a remote runner would have no way to stream its
// output back. `payload` is a raw JSON blob (Storage stays JSON-free,
// same discipline as endpoint.extra_env) -- ApiRoutes.cpp shapes what
// each `kind` actually carries.

#include "kaarne/Error.hpp"
#include "kaarne/Storage/Database.hpp"

#include <cstdint>
#include <expected>
#include <string>
#include <string_view>
#include <vector>

namespace kaarne::Storage
{
    struct RunnerCommandRow
    {
        std::int64_t command_id{};
        std::string runner_id;
        std::string kind; // "launch" | "followup" | "interrupt" | "cancel" | "model_apply" | "model_stop" (v112) | "model_pull" | "model_serve" | "store_set" (v120)
        std::string payload; // raw JSON text, empty for a command with no body (e.g. a bare "cancel")
        std::string created_at;
        std::string delivered_at; // empty = not yet delivered to the runner
    };

    // Refuses (Error) an unknown or revoked runner_id, or a `kind` outside
    // the schema's own closed set. The
    // model-host kinds ("model_apply", "model_stop"; v120 adds "model_pull",
    // "model_serve", "store_set") are refused (Error) for a runner that is
    // not a model host -- nothing else could act on them.
    // Returns the freshly-queued row.
    [[nodiscard]] std::expected<RunnerCommandRow, Error> enqueue_runner_command(
        Database& db, std::string_view runner_id, std::string_view kind, std::string_view payload);

    // Every UNDELIVERED command for this runner, oldest first, marking
    // each delivered_at = now in the SAME call -- at-most-once delivery,
    // no ack/redelivery protocol in this v1 (a runner that crashes
    // mid-poll after claiming a command is offline reconciliation's own
    // job, not this store's). Empty (not an error) for a
    // runner with nothing pending, or an unknown runner_id -- the caller
    // (ApiRoutes.cpp) already knows the runner_id is real by the time it
    // gets here (it came from an authenticated runner token).
    [[nodiscard]] std::expected<std::vector<RunnerCommandRow>, Error> claim_pending_commands(
        Database& db, std::string_view runner_id);
} // namespace kaarne::Storage
