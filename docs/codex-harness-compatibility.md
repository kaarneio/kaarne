# Codex harness: compatibility of what the re-port has landed

This is the compatibility and integration record for the Codex re-port.
It currently covers
**T4 DELIVERY-STORE** (schema
**v91**). The mechanism is described in [codex-harness-core.md](codex-harness-core.md).
Later slices add their own sections here when they land.

The Codex-harness reference branch is frozen and is never
merged. T4 is a rewrite of its storage halves
(including the `mailbox_transfer_prefix` part). The branch's Orchestrator, adapter and test-fixture changes
were **not** ported here; they belong to T5/T8/T9.

## Schema v91

- **Purely additive.** v91 creates `delivery_attempt` and its three indexes.
  No existing table, column or row is touched, and legacy mailbox bodies are
  byte-for-byte unchanged. The upgrade test pins this with a Claude
  stream-json body, a message-thread row and an `"inbound:"` row.
- **One guarded migration.** The v90 -> v91 step and fresh creation run the
  same `CREATE ... IF NOT EXISTS` DDL (`DeliveryAttemptSchema.hpp`), so a
  replay over an already-migrated database is a no-op.
  The DDL is the branch's local v81, unchanged. The branch's own upgrade test
  hard-coded 80/81; the tip version pins 90/91.
- **Version slot.** v91 was reserved for T4 and lands exactly at
  `kSchemaVersion + 1` over v90. v92 is reserved for T6.

### Downgrade

`ensure_schema` still treats any stored version at or above the binary's
`kSchemaVersion` as current, so an **older binary opens a v91 database without
complaint**. It ignores `delivery_attempt`, which is harmless while T4 is the
newest slice, because nothing writes rows there yet. Once T8 opts Codex in,
retained `dispatch_begun`/`rejected`/`uncertain` rows become state an older
binary can neither see nor resolve. T7 DOWNGRADE-GUARD (an older binary refuses
a newer database) must land before or with that opt-in. Until then, the only
safe downgrade with attempts present is to resolve them first through the
Store APIs. Never edit the live database to downgrade.

## Claude is unchanged

- No harness opts into delivery outcomes in T4. `AgentSessionRegistry`,
  `SessionDelivery`, `FollowUpQueue`, `queue_message()` and the wait-window
  drains are untouched (no `Orchestrator/**`, `Mcp/Tools/**` or `ApiRoutes`
  change). Claude keeps its synchronous write-complete contract and deletes
  its row after the write. Moving Claude onto outcomes is separate, later work.
- `mailbox_write_queue_test` pins this with the reaper enabled. A Claude
  stream-json body (including its trailing newline) goes through SessionDelivery's own
  send -> receive -> extend -> delete sequence on a WriteQueue running
  `reap_delivery_attempts` every millisecond. The bytes, id, claim counter and
  fences are unchanged, and no `delivery_attempt` row ever appears for that
  queue. Every Server-hosted test in the full gate (registry proxy, API
  routes, orchestrator tools) now also runs with the reaper on.
- Mailbox ordering: `mailbox_receive` now orders same-priority,
  same-millisecond rows by rowid (insertion order). Before this change the
  query ordered by `priority DESC, created` only, and SQLite served it from the
  `(queue, priority DESC, created)` index, whose ties are already in rowid
  order. Observable order is therefore unchanged; it is now guaranteed rather
  than plan-dependent. `FollowUpQueue::peek` keeps its own query (a T5 hunk).
- The message-body format (kaarne envelopes vs Claude stream-json lines)
  is **not** part of T4. Stored bodies are
  still exactly what each caller wrote.

## WriteQueue idle callback

- Off by default for every `WriteQueue` construction except `Mcp::Server`'s.
- With no adapter opted in, a production pass is one indexed read-only
  `SELECT` against `delivery_attempt`, about once per idle second on the writer
  connection. It takes no write lock, so it never waits on another process's
  writer (`busy_timeout`). The DELETE runs only when settled rows exist.
- Foreground jobs always run first. A pass starts only with the queue observed
  empty and is bounded to one 64-row batch. It never runs while the writer is
  executing a job, never takes `dispatch_mutex_` or a registry lock, and never
  enqueues to the WriteQueue.
- Residual risk, carried forward to T8: tool handlers still read through
  `deps.db`, which is the writer connection, from other
  threads. A pass is just another writer-side statement on that connection,
  exactly like any foreground job, and is safe under SQLite's serialized
  threading mode. Once T8 creates settled rows, the reaper's DELETE adds a
  write that can run between a handler's own unrelated statements. Like every
  writer job, it must never run inside a transaction opened on `deps.db` from
  another thread. No such cross-thread transaction exists on the tip today; T8
  must keep it that way.

## Deferred to later slices

- **T5:** registry line builders through the per-session adapter, and the
  `FollowUpQueue.cpp` rowid tie-break.
- **T6:** harness capability tokens (`tracks_delivery_outcomes`,
  `tracks_tool_result_receipts`) and `agent_profile.harness` (v92).
- **T7:** the downgrade guard (above).
- **T8:** the Codex adapter, the first opt-in user of `begin`/`finish`/
  `recover`/`resolve`, follow-up routing through the delivery worker, status
  UI reading both stores, and a header for `DeliveryReceipt` if it is shared
  more widely.
- **T9:** wait/build/proxy publication of tool-result receipts, reconciled with WaitInbound.
- **T10:** enablement and live acceptance with the owner present.
