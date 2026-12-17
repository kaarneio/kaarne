// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The mailbox: a durable SQLite queue for agent-to-agent messaging. Ported
// directly from sqliteq/goqite's own design: one table, every
// queue name, a single atomic `UPDATE ... WHERE id = (SELECT ...)
// RETURNING` claim statement (no `Transaction::begin()` span at all --
// SQLite's own single-statement atomicity IS the whole lock, and it is
// exactly as long as one `step()` call, by construction), and a fencing
// token (`received`) that makes a stale/redelivered handle a safe no-op
// instead of needing an explicit lock. Same `f(Database&, args...)` free-
// function convention as AgentNotificationStore.hpp/WorkClaimStore.hpp (the
// closest siblings in shape and age) -- not a stateful class holding
// cached statements (a real statement cache is a separate, cross-cutting
// improvement).
//
// This module is pure Storage layer: every function here takes a `Database&`
// directly and does no locking/queueing of its own. Callers wire
// these through `Storage::WriteQueue` the way every other write already
// goes (always a `.get()` under
// `UnlockForSlowIo`, never a `post()`, never called while `dispatch_mutex_`
// is held) -- this file has no opinion on that and must not gain one.

#include "kaarne/Error.hpp"
#include "kaarne/Storage/Database.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace kaarne::Storage
{
    struct MailboxMessage
    {
        std::string id;
        std::string body;
        std::int64_t received = 0;
    };

    // sqliteq's own QueueStats shape. The four buckets
    // are mutually exclusive and cover every row in `queue`:
    //   dead      -- received >= max_receive: structurally unclaimable by
    //                 ANY future mailbox_receive call using that same
    //                 max_receive (the WHERE clause's own `received <
    //                 max_receive` excludes it), regardless of `timeout`.
    //                 Nothing here auto-deletes a dead row -- that policy
    //                 is not decided by this module.
    //   in_flight -- received > 0 and received < max_receive and
    //                 timeout > now: currently claimed, invisible until
    //                 its lease (mailbox_extend or the original
    //                 visibility_timeout) lapses.
    //   delayed   -- received == 0 and timeout > now: a delayed send
    //                 (mailbox_send's own `delay`), never yet claimed.
    //   ready     -- received < max_receive and timeout <= now: visible
    //                 and claimable right now, whether never-claimed (a
    //                 delay of zero) or a redelivery whose lease expired.
    // `max_receive` is an extra parameter beyond the four bucket names
    // (ready/delayed/in-flight/dead) -- it is added here because "dead" is genuinely undefined
    // without it: max_receive lives per-mailbox_receive-call, never
    // stored on the row itself, so there is no way to classify a row as
    // dead without being told the threshold the caller means. Every
    // mailbox_receive caller against a given `queue` is expected to use
    // the same max_receive consistently; passing a different value here
    // than the one actually used to drain that queue just answers a
    // different (still well-defined) question.
    struct MailboxStats
    {
        std::int64_t ready = 0;
        std::int64_t delayed = 0;
        std::int64_t in_flight = 0;
        std::int64_t dead = 0;
    };

    // Inserts a message, returns its new id. `delay` defers visibility
    // (goqite's own "delayed send") -- a zero delay (the default) is
    // visible to mailbox_receive immediately. Refuses (Error) an empty
    // `queue` -- a message with nowhere to land defeats the point; `body`
    // is NOT required to be non-empty (it's an opaque JSON payload this
    // layer never parses or validates).
    [[nodiscard]] std::expected<std::string, Error> mailbox_send(
        Database& db, std::string_view queue, std::string_view body, std::chrono::milliseconds delay = {}, int priority = 0);

    // Atomically reassigns a
    // bounded FIFO prefix of `from` to `to` (one IMMEDIATE transaction) by
    // changing ONLY the `queue` column: row ids, created/timeout (visibility),
    // received (the fencing/claim counter), priority, body and rowid
    // (insertion order) are all kept. Order is the same as mailbox_receive's:
    // priority DESC, created, rowid. Stops at the first row it may not move:
    // an in-flight/previously claimed row (received > 0), a message-thread or
    // WaitInbound row (thread_id/direction/read_at set), or a body the
    // caller's predicate refuses (for Codex, an image-bearing message) -- a
    // later row is never moved across such a barrier. `limit` <= 64; 0 is a
    // no-op. The predicate runs under the short write transaction and must not
    // do I/O or touch the WriteQueue. Returns the number of rows moved.
    [[nodiscard]] std::expected<std::size_t, Error> mailbox_transfer_prefix(
        Database& db, std::string_view from, std::string_view to, std::size_t limit,
        const std::function<bool(std::string_view)>& transferable);

    // Atomic claim: one `UPDATE ... WHERE id = (SELECT ...) RETURNING`
    // statement, no
    // `Transaction::begin()` at all. nullopt (not Error) when the queue is
    // empty or every row in it is currently delayed/in-flight/dead --
    // an ordinary "nothing to do right now" outcome, not a failure.
    // Same-millisecond ties (same priority, identical `created`) are claimed
    // in insertion (rowid) order.
    [[nodiscard]] std::expected<std::optional<MailboxMessage>, Error> mailbox_receive(
        Database& db, std::string_view queue, std::chrono::milliseconds visibility_timeout, int max_receive);

    // Fencing-token guarded: `id` AND `received` must both match the
    // caller's own last-seen value from mailbox_receive, or this is a
    // safe no-op (`false`, not an Error) -- a stale/redelivered handle
    // (e.g. two workers that both once held this message, one of them
    // now holding a token an intervening redelivery has invalidated)
    // never mutates the row. Extends the message's visibility deadline by
    // `delay` from now.
    [[nodiscard]] std::expected<bool, Error> mailbox_extend(
        Database& db, std::string_view queue, std::string_view id, std::int64_t received, std::chrono::milliseconds delay);

    // Same fencing guard as mailbox_extend. `false` (not Error) for a
    // stale/unknown id+received pair; `true` once the row is actually
    // gone.
    [[nodiscard]] std::expected<bool, Error> mailbox_delete(
        Database& db, std::string_view queue, std::string_view id, std::int64_t received);

    // See MailboxStats's own comment above for exactly what `max_receive`
    // means here and why it's a required parameter.
    [[nodiscard]] std::expected<MailboxStats, Error> mailbox_stats(Database& db, std::string_view queue, int max_receive);

    // mailbox_stats for many queues in one
    // GROUP BY statement per chunk of 400 names (the board list asked once per row). Every name
    // of `queues` is a key of the result; a queue with no rows maps to all-zero stats, exactly
    // what mailbox_stats answers for it. Same bucket rules, one `now` for the whole call.
    [[nodiscard]] std::expected<std::unordered_map<std::string, MailboxStats>, Error> mailbox_stats_for_queues(
        Database& db, const std::vector<std::string>& queues, int max_receive);

    // Orchestrator/FollowUpQueue.cpp is its only caller, with the two reads below.
    // A mailbox row's full identity, as needed by remove_at() (which
    // must mailbox_delete() ONE specific row by its own fencing
    // token) — mailbox_receive() already returns this same triple
    // (Storage::MailboxMessage), but remove_at()/peek() need to see
    // EVERY row in the queue without claiming any of them (a plain
    // read, not mailbox_receive()'s own atomic claim-and-mutate),
    // which the other Storage::Mailbox free functions do not offer. So
    // these reads use the exact same Statement::create/bind/step/column_text idiom
    // Mailbox.cpp's own functions use (same schema, same
    // `mailbox` table, no new one).
    struct MailboxEntry
    {
        std::string id;
        std::string body;
        std::int64_t received = 0;
    };

    // Every row of `queue`, claim-free (see Mailbox.cpp for the ordering contract).
    [[nodiscard]] std::expected<std::vector<MailboxEntry>, Error> mailbox_list_entries(Database& db, std::string_view queue);

    // Does `queue` hold any row at all (ready, delayed or claimed).
    [[nodiscard]] std::expected<bool, Error> mailbox_has_rows(Database& db, std::string_view queue);
} // namespace kaarne::Storage
