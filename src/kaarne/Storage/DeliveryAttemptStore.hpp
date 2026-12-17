// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// Kaarne-
// owned, harness-neutral delivery outcomes
// ("a Storage-layer extension beside Storage/Mailbox.cpp, not inside the Codex
// adapter, so Claude can opt in later without redesign"). The Codex
// adapter is the one that opts in; Claude keeps its synchronous write-complete
// contract until it opts in too.
//
// Queued input lives in mailbox. Before any external I/O, begin transfers
// its fenced claim into this store atomically. There is no visibility
// timeout here: a lost dispatcher cannot make uncertain work replayable.
// Scope/authorization and process ownership belong to the caller, as for
// Mailbox. Same `f(Database&, args...)` free-function convention and the same
// "no locking/queueing of its own" rule as Mailbox.hpp: callers go through
// Storage::WriteQueue (a .get() under UnlockForSlowIo, never post()), and
// never hold a transaction across protocol I/O.

#include "kaarne/Storage/Mailbox.hpp"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace kaarne::Storage
{
    struct DeliveryAttempt
    {
        std::string id; // original mailbox ID; explicit retry gets a new ID
        std::string queue;
        std::string generation; // fresh process-instance identity, not a PID
        std::string request_id;
        std::string thread_id; // the harness's protocol thread, NOT mailbox.thread_id
        std::string turn_id;
        std::string state;
        std::string body;
        std::string detail;
        std::int64_t priority = 0;
    };

    enum class DeliveryOutcome
    {
        Accepted,
        Rejected,
        Uncertain
    };
    enum class DeliveryResolution
    {
        Retry,
        Discard
    };

    // Retention bound for one reap pass ("reap when idle").
    inline constexpr int kDeliveryReapBatch = 64;

    // Atomic, fenced transfer of one claimed mailbox row (queue + id +
    // received must all match the caller's claim) into a dispatch_begun
    // attempt, in one IMMEDIATE transaction: insert + fenced mailbox delete
    // commit together or not at all. Only plain work-queue rows transfer:
    // message-thread rows ("thread:" queues) and WaitInbound "inbound:" rows
    // carry thread_id/direction/read_at and are never moved. False =
    // stale/missing claim; never write in that case. The caller must prepare
    // the request ID first and wait for this commit before writing.
    [[nodiscard]] std::expected<bool, Error> begin_delivery_attempt(
        Database& db, std::string_view queue, std::string_view message_id, std::int64_t received,
        std::string_view generation, std::string_view request_id, std::string_view thread_id,
        std::string_view turn_id = {}, std::string_view detail = {});

    // Only dispatch_begun can settle, and only for the generation that began
    // it. A rejected/uncertain attempt remains inspectable and cannot be
    // silently changed by a late protocol response.
    [[nodiscard]] std::expected<bool, Error> finish_delivery_attempt(Database& db, std::string_view queue,
                                                                     std::string_view id, std::string_view generation,
                                                                     DeliveryOutcome outcome,
                                                                     std::string_view turn_id = {},
                                                                     std::string_view detail = {});

    // Caller has established that this exact generation is no longer owned.
    // Do not use age/claim expiry as proof of process death. Returns the
    // number of dispatch_begun rows marked uncertain.
    [[nodiscard]] std::expected<std::int64_t, Error> recover_delivery_attempts(Database& db, std::string_view queue,
                                                                               std::string_view abandoned_generation);
    [[nodiscard]] std::expected<std::optional<DeliveryAttempt>, Error> get_delivery_attempt(Database& db,
                                                                                            std::string_view queue,
                                                                                            std::string_view id);
    // Oldest first; limit 1..1000.
    [[nodiscard]] std::expected<std::vector<DeliveryAttempt>, Error> list_delivery_attempts(Database& db,
                                                                                            std::string_view queue,
                                                                                            int limit = 100);
    // dispatch_begun, rejected or uncertain rows exist for `queue`.
    [[nodiscard]] std::expected<bool, Error> has_unresolved_delivery_attempts(Database& db, std::string_view queue);

    // Explicit user/reconciliation decision only, for a rejected or uncertain
    // attempt. Retry atomically creates a new mailbox row (fresh id, same body
    // and priority) and consumes the attempt (state retried, body cleared);
    // Discard consumes it (state discarded). Repeated/stale resolution returns
    // nullopt and changes nothing. Retry returns the new mailbox id; Discard
    // returns an engaged empty string.
    [[nodiscard]] std::expected<std::optional<std::string>, Error> resolve_delivery_attempt(
        Database& db, std::string_view queue, std::string_view id, DeliveryResolution resolution);

    // The request id of a wait
    // result's attempt is its receipt token, "tr_" + 64 hex
    // (ToolResultDeliveryStore.hpp). It is the only durable mark of the kind:
    // recover_delivery_attempts replaces `detail`.
    inline constexpr std::string_view kToolResultRequestIdPrefix = "tr_";

    // Resume's own decision for this one kind: every rejected/uncertain
    // tool-result attempt of `queue` becomes discarded, in one transaction.
    // Returns those attempts as they were, body included (the row's body is
    // cleared, as resolve_delivery_attempt's Discard clears it). Never touches a
    // user turn, and never a dispatch_begun row: that outcome may still arrive.
    // `in_transaction` runs once per attempt inside that same
    // transaction: what it writes commits with the discard, and an Error from it
    // rolls everything back and is returned. It must not do I/O or touch the
    // WriteQueue. On a BUSY re-run it runs again, from a rolled-back state.
    using DiscardedAttemptHook = std::function<std::expected<void, Error>(Database&, const DeliveryAttempt&)>;
    [[nodiscard]] std::expected<std::vector<DeliveryAttempt>, Error> discard_tool_result_attempts(
        Database& db, std::string_view queue, const DiscardedAttemptHook& in_transaction = {});

    // Delete-on-success, bounded idle work: deletes at most
    // `limit` (1..1000) accepted/retried/discarded rows, oldest-updated first.
    // Unresolved input (dispatch_begun/rejected/uncertain) is never reaped.
    // A read-only probe runs first and the DELETE only when something is
    // reapable, so an idle pass over an empty/settled table never takes the
    // write lock (no busy_timeout wait on a cross-process writer).
    [[nodiscard]] std::expected<std::int64_t, Error> reap_delivery_attempts(Database& db,
                                                                            int limit = kDeliveryReapBatch);

    // Moved from Mcp/AgentSessionJson.cpp
    // (unresolved_delivery_attempt_counts): per queue in `queues` (bound in
    // order, one IN (...) query -- the caller keeps the list under its own
    // bound-param cap), how many attempts sit in dispatch_begun / rejected /
    // uncertain. Queues with none are absent. Rows in step order.
    [[nodiscard]] std::expected<std::vector<std::pair<std::string, std::int64_t>>, Error> count_unresolved_delivery_attempts_by_queue(
        Database& db, const std::vector<std::string>& queues);
} // namespace kaarne::Storage
