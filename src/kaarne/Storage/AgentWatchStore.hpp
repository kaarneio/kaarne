// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// `orchestrator(action="watch")`'s one stored
// notification kind (the "derived, not stored"
// notification model grows exactly one stored table, not a general
// notification system). A watch is a one-shot subscription: a WATCHER
// session asks to be told when a TARGET session reaches a condition
// (needs_input/exited/question). It starts `active`; the first
// evaluation that finds the condition true flips it to `fired` and
// stays there — re-arming is a fresh `watch` call, not a reset (the
// same one-shot shape `agent_permission_request` uses for a decision,
// not a live toggle). Firing itself is NOT this store's job: it only
// records who's watching what for whom to poll — evaluation happens
// where the payoff is (the digest/recall hook-injection path, and the
// notifications rail route), both read-heavy call sites that already
// exist. No `cancelled` status yet — a disclosed v0 gap; nothing reads
// one long enough for that to matter before the watcher's own session
// exits.

#include "kaarne/Error.hpp"
#include "kaarne/Storage/Database.hpp"

#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace kaarne::Storage
{
    struct AgentWatchRow
    {
        std::string watch_id;
        std::int64_t workspace_id = 0;
        std::string watcher_session_id;
        std::string target_session_id;
        std::string on_condition; // "needs_input" | "exited" | "question"
        std::string status;       // "active" | "fired"
        std::string created_at;
        std::string fired_at; // empty until fired
        std::optional<std::int64_t> author_id;
    };

    struct AgentWatchProvenance
    {
        std::optional<std::int64_t> author_id;
    };

    // Refuses (Error) an unknown target_session_id — same "no dangling
    // reference at write time" discipline every other provenance write
    // in this codebase carries (validate_endpoint_id's own precedent).
    // `on_condition` is validated against the three known values here
    // too, rather than leaving an unrecognized string to surface only
    // as a CHECK-constraint SQLITE_CONSTRAINT the caller has to decode.
    [[nodiscard]] std::expected<std::string, Error> create_watch(
        Database& db, std::int64_t workspace_id, std::string_view watcher_session_id, std::string_view target_session_id,
        std::string_view on_condition, const AgentWatchProvenance& provenance);

    // Every `active` watch this session is waiting on, oldest first —
    // what the digest hook evaluates on the watcher's own next turn.
    [[nodiscard]] std::expected<std::vector<AgentWatchRow>, Error> list_active_watches_for_watcher(
        Database& db, std::string_view watcher_session_id);

    // Flips one watch row to `fired` (idempotent — firing an
    // already-fired row is a harmless no-op, not an error).
    [[nodiscard]] std::expected<void, Error> mark_watch_fired(Database& db, std::string_view watch_id);

    // The most recently fired watches in a workspace, newest first,
    // capped at `limit` — what the notifications rail reads (the
    // human-facing half of delivery; the hook injection above is the
    // agent-facing half). Firing is one-shot, so this genuinely is a
    // small, bounded list, never an ever-growing feed.
    [[nodiscard]] std::expected<std::vector<AgentWatchRow>, Error> list_recent_fired_watches(
        Database& db, std::int64_t workspace_id, int limit = 20);

    // Notifications rail all-workspaces mode — same
    // set-filtered idiom as AgentSessionStore's
    // list_agent_sessions_for_workspaces: nullopt
    // = every workspace (admin), a vector = exactly those ids via SQL
    // IN(...) (non-admin membership set, Storage::workspaces_for_principal),
    // an empty vector short-circuits without touching the database. Same
    // newest-fired-first ordering as list_recent_fired_watches, merged
    // across every included workspace.
    [[nodiscard]] std::expected<std::vector<AgentWatchRow>, Error> list_recent_fired_watches_for_workspaces(
        Database& db, const std::optional<std::vector<std::int64_t>>& workspace_ids, int limit = 20);
} // namespace kaarne::Storage
