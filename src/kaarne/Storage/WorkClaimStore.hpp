// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The lease `orchestrator(action="fanout")` uses
// (auto-claimed per task) so two fanned-out workers never take the same
// task, and a lone agent can claim its own via `orchestrator(action=
// "claim")` before starting work. `task_id` is the table's own PRIMARY
// KEY (not a composite with session_id) — exactly one active claim per
// task at a time is the whole point, enforced structurally by the schema,
// not just by convention. Deliberately its own small table rather than a
// widened work_link: a claim needs expiry, which work_link's own schema
// has nowhere to put without touching a table everything else already
// depends on (spawned_by/verifies/raised_by)
// — this table is the single source of truth for "who holds
// what," a plain query against it, never a second copy to keep in sync.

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
    struct WorkClaimRow
    {
        std::string task_id;
        std::string session_id;
        std::string claimed_at;
        std::string expires_at; // empty = held until explicitly released
        std::optional<std::int64_t> author_id;
    };

    struct WorkClaimProvenance
    {
        std::optional<std::int64_t> author_id;
    };

    // The session_id of whoever ACTIVELY holds `task_id` right now
    // (expires_at NULL, or still in the future) — nullopt for no claim
    // row at all, OR one that's expired (the same "silently reclaimable"
    // reading claim_task's own header comment describes). `fanout`'s own
    // pre-launch check reuses this exact query claim_task already runs
    // internally, so the two never drift.
    [[nodiscard]] std::expected<std::optional<std::string>, Error> active_task_claim_holder(Database& db, std::string_view task_id);

    // Claims `task_id` for `session_id`. `ttl_seconds` = nullopt means no
    // expiry (held until release_task_claim). Refuses (Error) an unknown
    // task_id, or a task already actively claimed (expires_at is NULL or
    // still in the future) by a DIFFERENT session — an expired claim is
    // silently reclaimed (the honest "the old lease lapsed" reading, not
    // an error), and the SAME session re-claiming its own still-active
    // claim just renews expires_at (idempotent — a worker extending its
    // own lease is the ordinary case, not a conflict).
    [[nodiscard]] std::expected<void, Error> claim_task(
        Database& db, std::string_view task_id, std::string_view session_id, std::optional<int> ttl_seconds,
        const WorkClaimProvenance& provenance);

    // false (not Error) if `task_id` has no active row, or its claim
    // belongs to a DIFFERENT session — release only ever releases YOUR
    // OWN claim, never someone else's (no stealing via release+reclaim).
    [[nodiscard]] std::expected<bool, Error> release_task_claim(Database& db, std::string_view task_id, std::string_view session_id);

    // nullopt (not Error) for a task with no claim row at all. Does NOT
    // filter out an expired claim -- the raw row, expiry included, is
    // the honest answer; a caller deciding "is this claim still active"
    // reads expires_at itself (claim_task's own internal check is the
    // one place that logic actually gates a decision).
    [[nodiscard]] std::expected<std::optional<WorkClaimRow>, Error> get_task_claim(Database& db, std::string_view task_id);

    // Every claim row a session currently holds (active or expired —
    // same "raw row, caller reads expires_at" convention as
    // get_task_claim), oldest first.
    [[nodiscard]] std::expected<std::vector<WorkClaimRow>, Error> list_session_claims(Database& db, std::string_view session_id);
} // namespace kaarne::Storage
