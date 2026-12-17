// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The durable wake-event queue over the v124 `wake_event` table. A wake event is
// the daemon's "go look" for a SLEEPING lead: something happened that lead
// owns (a report in its subtree, a gate row, a ruling, a mailbox row, ...).
// The row carries ids and a one-line payload -- NEVER the content (the
// push says "go look"; the digest and `get` carry the content).
//
// Every statement on the table lives here (no SQL outside
// stores). Writers go through the WriteQueue like every other store.
//
// THE TARGET. A wake event is addressed to a lead by WakeTarget -- a session
// id (the lead to wake) and/or a chart node id (nullable, the org-chart
// lookup; the node a session sits on). The key that identifies a target in
// the table is `target_key`: "s:<session id>" when a session id is given,
// else "n:<chart id>/<node id>" ('/' is outside the node id grammar). Node ids
// repeat across charts (one chart imported into two workspaces), so a node key
// names its chart; a bare "n:<node id>" is a row an older binary wrote. So a
// producer that learns to resolve a chart node changes ONE expression (the
// WakeTarget it builds); nothing here moves.
//
// IDEMPOTENCE. record_wake_event is idempotent on (kind, subject_id, target)
// among the UNDELIVERED rows (a partial unique index): the same event
// recorded again while the first is still waiting is ONE row -- repeat_count
// is bumped, payload and updated_at become the newest ("report x3 from
// <session> -> latest: ..."). After mark_wake_events_delivered the next record
// of the same triple starts a NEW row (a new thing to look at).
//
// A refusal (unknown kind, empty or oversize subject, payload over 200 bytes
// or holding a line break, no target) carries Error::code ==
// kWakeEventRefusedCode so a caller can tell it from a database failure.

#include "kaarne/Error.hpp"
#include "kaarne/Storage/Database.hpp"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace kaarne::Storage
{
    // The ten kinds. The v124 CHECK carries the same list.
    inline constexpr std::array<std::string_view, 10> kWakeEventKinds = {
        "report", "attestation", "lane", "question", "message", "child", "budget", "timer", "flow", "poke"};

    // Payload cap in BYTES (ids only; the schema CHECK is the same bound in characters).
    inline constexpr std::size_t kWakeEventPayloadMaxBytes = 200;
    // subject_id cap in bytes.
    inline constexpr std::size_t kWakeEventSubjectMaxBytes = 200;
    // Error::code of a refusal, never an sqlite code.
    inline constexpr int kWakeEventRefusedCode = -4124;

    [[nodiscard]] bool is_wake_event_kind(std::string_view kind);

    // The lead a wake event is for. At least one of the two is set; when both
    // are, the session id is the key.
    struct WakeTarget
    {
        std::optional<std::string> session_id; // the lead to wake
        std::optional<std::string> node;       // chart node id; nullable
        std::optional<std::int64_t> chart_id;  // the chart `node` is on; only ever part of a node key

        [[nodiscard]] static WakeTarget session(std::string id);
        [[nodiscard]] static WakeTarget chart_node(std::string id); // no chart: an older binary's row
        [[nodiscard]] static WakeTarget chart_node(std::int64_t chart_id, std::string id);
        // "s:<session id>" | "n:<chart id>/<node id>" | "n:<node id>" | "" when neither is set.
        [[nodiscard]] std::string key() const;
    };

    struct WakeEventRow
    {
        std::int64_t event_id = 0;
        std::string kind;
        std::optional<std::string> target_session_id;
        std::optional<std::string> target_node;
        std::string subject_id;
        std::string payload;
        std::string created_at; // first record
        std::string updated_at; // newest record
        std::int64_t repeat_count = 1;
        std::optional<std::string> delivered_at;
        std::int64_t attempts = 0;
        std::optional<std::string> next_attempt_at;
        // Why the scheduler is holding this row back ("budget"), and
        // the sentence that says so. Nullopt = it is not. A refused row stays ready.
        std::optional<std::string> refusal_reason;
        std::optional<std::string> refusal_detail;
    };

    struct WakeEventRecorded
    {
        std::int64_t event_id = 0;
        bool created = false; // false = folded into an existing undelivered row
    };

    // One entry of the coalesced view: every ready event about one subject.
    struct WakeEventGroup
    {
        std::string subject_id;
        std::vector<std::string> kinds;          // distinct, in first-seen order
        std::int64_t count = 0;                  // sum of repeat_count: how many times it was recorded
        std::string payload;                     // the NEWEST payload (updated_at, then event_id)
        std::string newest_kind;                 // the kind of that newest row
        std::string first_at;                    // MIN(created_at)
        std::string last_at;                     // MAX(updated_at)
        std::vector<std::int64_t> event_ids;     // ascending; hand to mark_wake_events_delivered
    };

    // Records one event for `target`; idempotent on (kind, subject_id, target)
    // while undelivered (see the header). `payload` may be empty.
    [[nodiscard]] std::expected<WakeEventRecorded, Error> record_wake_event(
        Database& db, std::string_view kind, const WakeTarget& target, std::string_view subject_id, std::string_view payload);

    // The undelivered events for `target` whose next_attempt_at has passed
    // (or is unset), oldest event first. `limit` bounds the page.
    [[nodiscard]] std::expected<std::vector<WakeEventRow>, Error> list_ready_wake_events(
        Database& db, const WakeTarget& target, std::size_t limit = 200);

    // How many rows list_ready_wake_events would return with no limit
    // (a sleeping session's readyEventCount).
    [[nodiscard]] std::expected<std::int64_t, Error> count_ready_wake_events(Database& db, const WakeTarget& target);

    // Stamps delivered_at on those ids (rows already delivered are left
    // alone). Returns how many rows it changed.
    [[nodiscard]] std::expected<std::size_t, Error> mark_wake_events_delivered(Database& db, std::span<const std::int64_t> event_ids);

    // The ready events for `target` grouped per SUBJECT (all kinds), ordered
    // by the oldest first_at. `window_seconds` is the settle window: a group
    // is returned only when its newest activity (last_at) is at least that
    // many seconds old, so a burst still arriving is not woken for halfway;
    // 0 returns every ready group.
    [[nodiscard]] std::expected<std::vector<WakeEventGroup>, Error> coalesce_wake_events(
        Database& db, const WakeTarget& target, std::int64_t window_seconds);

    // ---- the wake scheduler's half ----------
    //
    // Every undelivered event for `target`, whatever its next_attempt_at, oldest
    // first: the scheduler decides on its own clock (a backoff still running
    // holds the whole wake back, a row it can see is never "not ready" to it).
    [[nodiscard]] std::expected<std::vector<WakeEventRow>, Error> list_undelivered_wake_events(
        Database& db, const WakeTarget& target, std::size_t limit = 200);

    // The dashboard's wake log -- every row for `target`, delivered
    // or not, NEWEST first. Read-only; `limit` bounds the page.
    [[nodiscard]] std::expected<std::vector<WakeEventRow>, Error> list_wake_event_log(
        Database& db, const WakeTarget& target, std::size_t limit = 100);

    // The per-subject view of `rows` (same shape and order coalesce_wake_events
    // answers with, no settle window).
    [[nodiscard]] std::vector<WakeEventGroup> group_wake_event_rows(const std::vector<WakeEventRow>& rows);

    // Is an undelivered event of `kind` waiting for `target`? Not limited to a page
    // of rows: a human's poke must be seen behind any number of refused events.
    [[nodiscard]] std::expected<bool, Error> has_undelivered_wake_event(Database& db, const WakeTarget& target, std::string_view kind);

    // The scheduler is holding these rows back. Nothing else about them
    // moves: no attempt is used, no backoff starts, and they stay ready.
    inline constexpr std::string_view kWakeRefusalBudget = "budget";
    // This one IS a failed attempt, with a
    // backoff (the wake machinery's own); the mark only says why.
    inline constexpr std::string_view kWakeRefusalMaxLive = "max_live";
    [[nodiscard]] std::expected<void, Error> mark_wake_events_refused(
        Database& db, std::span<const std::int64_t> event_ids, std::string_view reason, std::string_view detail);

    // One wake attempt started on these rows: attempts + 1, backoff cleared, and
    // any refusal cleared (the row is no longer held back).
    [[nodiscard]] std::expected<void, Error> note_wake_attempt(Database& db, std::span<const std::int64_t> event_ids);

    // The attempt failed: the rows are not retried before `next_attempt_at`
    // (the stored "YYYY-MM-DD HH:MM:SS" UTC shape).
    [[nodiscard]] std::expected<void, Error> defer_wake_events(
        Database& db, std::span<const std::int64_t> event_ids, std::string_view next_attempt_at);

    // A round gave up: these rows have had all `max_attempts`, none is waiting on
    // a backoff.
    [[nodiscard]] std::expected<void, Error> exhaust_wake_events(
        Database& db, std::span<const std::int64_t> event_ids, std::int64_t max_attempts);

    // The stale-event gap: what a lead going to sleep already saw must not wake
    // it, and what it did not see must. So rows are stamped delivered here by what
    // reached it, not merely by age:
    //  - a `message` older than its sleep request: every message goes to its stdin
    //    or its wait, and the sleep action refuses while one is unacknowledged.
    //    `every_message` (the safe-point pass only: at rest, empty queue, nothing
    //    unacknowledged) covers the deferral window too.
    //  - any other kind, PER ROW: only when the lead
    //    READ that row's subject after the row's newest event. A read is one of the
    //    lead's own error-free, finished orchestrator calls: a `wait` whose result
    //    names the subject, or a `get` / `transcript` / `ack` / `delete` whose
    //    parameters name it. An attestation or lane row is also read through the
    //    session its payload names ("... by <session id>"). Derived from the
    //    lead's tool_call rows at this moment, over its whole history from
    //    kWakeReadLookbackSeconds before the oldest such row: no window of calls.
    //    A read that ended in a LATER second than the row's updated_at covers it.
    //    One that ended in the SAME second covers only a `report` row, and only
    //    when the read showed the reporter's reportSeq at least as high as it is
    //    now: a report that landed after the read in that same second raised it,
    //    so its row stays and wakes the lead. Any other kind of that second stays
    //    (it wakes once rather than being lost). A row nobody read stays: an
    //    unread report wakes the lead, and a lead that read nothing keeps all.
    // A row that already went into a wake (attempts > 0) always stays. No request
    // recorded = nothing is retired. Returns how many.
    inline constexpr std::int64_t kWakeReadLookbackSeconds = 7200; // > the longest orchestrator wait (1800 s)
    [[nodiscard]] std::expected<std::size_t, Error> retire_stale_wake_events(
        Database& db, std::string_view session_id, std::string_view sleep_requested_at, bool every_message);

    // The undelivered rows of `from_session` become `to_session`'s (a rotation:
    // events follow the lineage head), folding into a row the successor already
    // has for the same (kind, subject). Moved rows count as having gone into a
    // wake (attempts >= 1), so the successor's next sleep does not retire them.
    // Returns how many rows moved or folded.
    [[nodiscard]] std::expected<std::size_t, Error> move_wake_events(
        Database& db, std::string_view from_session, std::string_view to_session);

    // A human resumed a sleeper past the scheduler: its ready rows were shown to
    // nobody, so they must survive its next sleep (attempts >= 1). Nothing is
    // holding them back any more, so a refusal on them is cleared too.
    [[nodiscard]] std::expected<void, Error> keep_wake_events_past_next_sleep(Database& db, std::string_view session_id);

    // ---- producer helpers ------------------
    //
    // THE lead lookup -- the ONE place that answers "which lead does an event
    // raised by `session_id` wake?". With no chart binding (or `unassigned`, or
    // a node reporting to the user): the session's spawned_by parent (a root
    // session has none: nullopt, the producer records nothing). A bound session:
    // the live session on its reportsTo node -- the parent if it sits
    // there, else the node's one session, else the parent; a node nobody holds
    // and no parent is a WakeTarget::chart_node row (route_chart_node_wake_events).
    [[nodiscard]] std::optional<WakeTarget> wake_lead_of(Database& db, std::string_view session_id);

    // ---- the consumer of node-keyed rows ----
    //
    // A row addressed to a node has nobody to wake until a
    // session is found for it. Each row goes to the node's oldest live (running or
    // sleeping) session; a node nobody holds passes it up its reportsTo line on the
    // chart's newest revision; a line that ends at the user or a chart that cannot
    // be read leaves the row where it is, durable, for whoever takes the node.
    // A bare key names no chart: it moves only when exactly one chart has a live
    // session on that node id, and never up a line.
    //
    // Re-addressing is not delivery: the row keeps its stamps, so the wake pass
    // coalesces it like any other. As in move_wake_events it counts as having gone
    // into a wake (attempts >= 1), so a running target's next sleep does not retire
    // what it never saw. A writer-thread job; nothing is written when nothing moves.
    struct ChartNodeWakeRoute
    {
        std::string node;       // the node the rows were addressed to
        std::string session_id; // who has them now
        std::size_t moved = 0;
        bool via_reports_to = false; // nobody held `node`: someone up its line took them
    };
    // Is any undelivered row addressed to a node? So an idle tick costs no job.
    [[nodiscard]] std::expected<bool, Error> has_chart_node_wake_events(Database& db);
    [[nodiscard]] std::expected<std::vector<ChartNodeWakeRoute>, Error> route_chart_node_wake_events(Database& db);

    // Best-effort producers: record `kind`/`subject_id`/`payload` for the lead
    // of `origin_session_id` (wake_lead_of), or for exactly `session_id`
    // (wake_session: an event ADDRESSED to a session, e.g. a mailbox row).
    // A producer failure never fails the producing write: the error is logged
    // to stderr and swallowed. Run inside the producer's own write-queue job
    // (they join its transaction). Return true when a row was recorded or
    // folded into an existing undelivered one.
    //
    // A producer runs on the writer
    // thread AFTER its producing write committed, so the record opens its own BEGIN
    // IMMEDIATE; another connection holding the write lock past the connection's
    // busy_timeout would lose the event (logged, swallowed, never retried), so, when the
    // record owns its transaction and meets SQLITE_BUSY, it retries up to
    // kWakeRecordMaxAttempts attempts, kWakeRecordRetryBackoff apart (each attempt also
    // waits the connection's own busy_timeout: on the writer 1 s, so at most ~7.25 s added
    // to the producing job). A record that still cannot get the lock is PARKED on this
    // connection (a TEMP table, writable while the main database is locked; no schema
    // step) with a log line, and the next successful record on that connection replays it,
    // once, in one transaction. Inside the caller's own transaction nothing is retried
    // (the lock is already held; a failure there is logged as before). Counters:
    // kaarne_meta kWakeRecordFailuresMetaKey (wake_record_failure_counts below).
    bool wake_lead(Database& db, std::string_view origin_session_id, std::string_view kind, std::string_view subject_id,
        std::string_view payload);
    bool wake_session(Database& db, std::string_view session_id, std::string_view kind, std::string_view subject_id,
        std::string_view payload);

    inline constexpr int kWakeRecordMaxAttempts = 6;
    inline constexpr std::chrono::milliseconds kWakeRecordRetryBackoff{250};
    inline constexpr std::string_view kWakeRecordFailuresMetaKey = "wake.record.failures";

    // The counter a reader sees (kaarne_meta kWakeRecordFailuresMetaKey, JSON):
    // busyRetried = records that met BUSY and then got in within the bound; gaveUp =
    // records the bound gave up on (parked), counted when they are replayed; replayed =
    // parked records recorded later; last* = the newest give-up. A record whose parking
    // failed too, or a parked one whose connection closed first, shows only in the log.
    struct WakeRecordFailureCounts
    {
        std::int64_t busy_retried = 0;
        std::int64_t gave_up = 0;
        std::int64_t replayed = 0;
        std::string last_failed_at;
        std::string last_kind;
        std::string last_subject;
    };
    [[nodiscard]] std::expected<WakeRecordFailureCounts, Error> wake_record_failure_counts(Database& db);

    // Records every record this connection parked, in one transaction with their counters;
    // a lock met again leaves them parked. Nothing when none was ever parked in this
    // process or the connection is inside a transaction. Returns how many were recorded.
    [[nodiscard]] std::expected<std::size_t, Error> replay_parked_wake_records(Database& db);

    // Test seam, never set in production: `after_busy_attempt` runs after each BUSY attempt
    // (its number, from 1) and before the backoff; `backoff` replaces kWakeRecordRetryBackoff.
    struct WakeRecordRetryForTesting
    {
        std::function<void(int)> after_busy_attempt;
        std::optional<std::chrono::milliseconds> backoff;
    };
    void set_wake_record_retry_for_testing(std::optional<WakeRecordRetryForTesting> testing);

    // A message for a sleeper, which has no process to write to:
    // the durable mailbox row (Storage::record_inbound_messages, the digest shows
    // it and a later wait re-delivers it) plus its `message` wake event, one job.
    // `thread_id` / `from` name the subject (from "" reads "operator").
    // From "user" (only the dashboard's admin-gated message route
    // says that) is a human speaking to this session, so it also records a `poke`
    // in the same job: it passes a budget exactly as the Wake button does. An
    // agent's or the operator's message records no poke and stays held.
    [[nodiscard]] std::expected<void, Error> record_message_for_sleeper(
        Database& db, std::string_view session_id, std::string_view text, std::string_view from, std::string_view thread_id);
} // namespace kaarne::Storage
