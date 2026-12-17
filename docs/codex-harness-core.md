# Codex harness core on the tip: delivery storage

The Codex re-port landed harness-agnostic storage, a process layer and
session adapters on the tip, slice by slice.
The original design and history are on a frozen reference branch
for the Codex harness. That branch is read-only and is never merged;
everything described here was rewritten onto the tip, not merged.

This document covers the storage half of the Codex delivery design that
**T4** lands (schema
**v91**). For upgrade/downgrade effects, the Claude contract and what is
still deferred, read [codex-harness-compatibility.md](codex-harness-compatibility.md).

## Where this sits in the re-port

| Slice | What it lands on the tip | State when T4 was written |
| --- | --- | --- |
| T1 PROVISION | Codex MCP config and managed guidance in worktrees/quick chats | merged |
| T2 INSTRUCTION-MODE | `instruction_mode`/`launch_context`, schema v90 | merged |
| T3 PROCESS-LAYER | owned cancellable stdin writer, separate stderr, interrupt adapter behind `ProcessSeam` | merged |
| **T4 DELIVERY-STORE** | `delivery_attempt` (v91), `DeliveryAttemptStore`, `ToolResultDeliveryStore`, `mailbox_transfer_prefix`, mailbox FIFO tie-break, WriteQueue idle reaper | this slice |
| T5 SESSION-HARNESS | registry line builders through the per-session adapter | pending |
| T6 HARNESS-SELECT | harness capability tokens, `agent_profile.harness` (v92) | pending |
| T7 DOWNGRADE-GUARD | an older binary refuses a newer database | pending |
| T8 CODEX-ADAPTER | Codex app-server protocol adapter; the first opt-in user of these stores | pending |
| T9 WAIT-HANDOFF | wait/build/proxy publication of tool-result receipts | pending |
| T10 ENABLE + LIVE | owner-present enablement and live acceptance | pending |

No harness opts into delivery outcomes in T4. The tables and functions exist,
are migrated and tested, and the idle reaper runs, but no production code path
writes a `delivery_attempt` row yet.

## Why a separate store

Claude's stdin offers only "the write succeeded" as an acknowledgement, so the
mailbox can delete a row on write success. Codex
`turn/start` is a request/response, where write success does not mean the
turn was accepted. Keeping a mailbox claim alive until acceptance does not
work: after a crash the visibility timeout would requeue the row, which means
automatically replaying work whose outcome is uncertain.

The design chose a shared,
harness-neutral attempt/outcome record beside `Storage/Mailbox`, with Codex
first. Claude adopts it later, which
explicitly reopens the write-success rule above.

## `delivery_attempt` (v91)

DDL: `src/kaarne/Storage/DeliveryAttemptSchema.hpp`, shared by fresh creation
and the v91 migration. It is the branch-local v81 DDL, unchanged.

| Column | Meaning |
| --- | --- |
| `id` | the **original mailbox id** (an explicit retry mints a fresh mailbox id) |
| `queue` | the mailbox queue the input came from |
| `generation` | a fresh process-instance identity for the dispatcher, never a PID; non-empty |
| `request_id` | the protocol request id or tool-result receipt token; non-empty |
| `thread_id`, `turn_id` | the harness's protocol thread/turn (not `mailbox.thread_id`) |
| `state` | `dispatch_begun` / `accepted` / `rejected` / `uncertain` / `retried` / `discarded` |
| `body`, `priority` | the original input, copied from the mailbox row |
| `detail` | a diagnostic, or the tool-result digest binding while `dispatch_begun` |
| `created`, `updated` | ISO-8601 UTC millisecond timestamps |

The table is `STRICT`, with `UNIQUE(queue, generation, request_id)` and three
indexes: `(queue, created, id)`, `(queue, generation, state)` and
`(state, updated, id)` (the last one serves the reaper). There is no
visibility timeout, so no ordinary mailbox consumer can replay a row.

## `Storage/DeliveryAttemptStore`

These are free functions on `Database&`, with the same conventions as
`Mailbox.hpp`. Callers go through `Storage::WriteQueue` (a `.get()` under
`UnlockForSlowIo`, never `post()`), and never hold a transaction across
protocol I/O.

- `begin_delivery_attempt(db, queue, message_id, received, generation, request_id, thread_id, turn_id = {}, detail = {})`
  runs one IMMEDIATE transaction. It inserts a `dispatch_begun` row copied
  from the mailbox row, then fence-deletes that row (`queue + id + received`
  must all match the caller's claim). Either both changes commit or neither
  does. It returns `false` for a stale or missing claim and writes nothing. It
  returns an Error for a missing claim/generation/request id, a reused
  `(queue, generation, request_id)`, or a delete that fails mid-transfer (the
  insert is rolled back). Only plain work-queue rows transfer:
  message-thread rows (`thread_id`), WaitInbound `"inbound:"` rows
  (`direction`) and read rows (`read_at`) are never moved. **Commit this
  before writing a single byte to the child.**
- `finish_delivery_attempt(..., generation, outcome, turn_id, detail)` moves a
  row to `accepted`, `rejected` or `uncertain`. It only works on a
  `dispatch_begun` row of the same generation, so a late reply cannot revive a
  recovered or settled attempt.
- `recover_delivery_attempts(db, queue, abandoned_generation)` marks that
  generation's `dispatch_begun` rows `uncertain`. The caller must have
  established that the generation is gone; elapsed time is never that proof.
- `get_delivery_attempt`, `list_delivery_attempts` (oldest first, limit
  1..1000) and `has_unresolved_delivery_attempts` (any
  `dispatch_begun`/`rejected`/`uncertain` row in the queue).
- `resolve_delivery_attempt(db, queue, id, Retry|Discard)` is an explicit
  user/reconciliation decision, and only applies to `rejected`/`uncertain`
  rows. **Retry** creates a fresh mailbox row (same body and priority, new
  creation time, so it does not jump ahead of queued follow-ups) and marks the
  attempt `retried` with its body cleared, in one transaction. **Discard**
  marks it `discarded`. Repeating either call, or calling it on a stale or
  unknown id, returns nullopt and changes nothing, so a double retry is
  impossible.
- `reap_delivery_attempts(db, limit = kDeliveryReapBatch /* 64 */)` deletes at
  most `limit` `accepted`/`retried`/`discarded` rows, oldest-updated first.
  Unresolved input is never reaped. A read-only probe runs first, and the
  DELETE (which takes the write lock) runs only when something is reapable.

## `Storage/ToolResultDeliveryStore`

This is the store half of the tool-result receipt design (from the reference branch),
built on the same table with no new migration.

- `begin_tool_result_delivery(db, queue, message_id, received, generation, thread_id, turn_id, payload_sha256)`
  mints a receipt token (`"tr_"` + 64 hex, used as `request_id`) and runs the
  fenced transfer with `detail = "tool-result-sha256:<digest>"`. It returns
  `DeliveryReceipt{message_id, token}`, or nullopt for a stale claim. Thread,
  turn and a 64-lowercase-hex digest are required.
- `accept_tool_result_delivery(db, queue, generation, thread_id, turn_id, payload_sha256, receipt)`
  settles the row to `accepted` (clearing `detail`) only if queue, message id,
  generation, token, thread, turn and digest all match a `dispatch_begun` row.
  Duplicate, forged, foreign, late-after-recovery and already-reaped receipts
  all return `false`.

`kaarne::DeliveryReceipt` is declared in `src/kaarne/DeliveryReceipt.hpp`, which
`ToolResultDeliveryStore.hpp` includes (T8 added that header, T9 dropped the copy). The
receipt wire format (a delivery marker in the item's `_meta`), payload hashing and the
Codex `item/completed` observer are T8/T9.

## Mailbox additions

- `mailbox_transfer_prefix(db, from, to, limit <= 64, transferable)` reassigns
  a bounded FIFO prefix of `from` to `to` in one IMMEDIATE transaction. It
  changes **only** `queue`; id, `created`, `timeout` (visibility), `received`
  (fence/claim counter), priority, body and rowid are kept. It stops at the
  first claimed row, the first thread/inbound row, or the first body the
  predicate refuses (for Codex, an image-bearing message). Nothing behind such
  a barrier moves. The predicate runs inside the write transaction and must
  not do I/O or touch the WriteQueue.
- Rows with the same priority and an identical millisecond `created` are
  claimed in insertion (rowid) order: `mailbox_receive` and
  `mailbox_transfer_prefix` both order by `priority DESC, created, rowid`
  (from the reference branch). `FollowUpQueue::peek` (Orchestrator) still orders by
  `priority DESC, created`, and SQLite serves that from the same index, so the
  order matches in practice. Making the tie-break explicit there is T5's
  `FollowUpQueue.cpp` hunk.

## WriteQueue idle maintenance

`Storage::WriteQueue` takes an optional `IdleMaintenance` callback and
interval (default 1 s). It is **off by default**: an empty callback runs the
original wait loop unchanged. `Mcp::Server` is the only production caller that
opts in, with `reap_delivery_attempts(connection, 64)`.

- **Foreground first.** A pass starts only after the writer has seen the job
  deque empty under its mutex *and* the interval has elapsed. Foreground work
  does not push the deadline back, so the pass runs at the first empty moment.
  A job enqueued during a pass waits for at most that one bounded pass.
- **Placement.** The pass runs on the writer thread, on the writer connection,
  without the queue mutex, and inside the same try/catch, `current_job_` hang
  watchdog marker ("storage idle maintenance") and `sqlite-write-hold` timing
  as any job. It takes no other lock and starts no thread.
- **Failure.** Errors and exceptions are logged once per failure streak and the
  pass is retried later; the writer always survives.
- **Accounting.** Passes do not count in `job_count_for_test()` and do count in
  `idle_pass_count_for_test()`.

## Receipt timeout and Resume

A wait result that hands queued messages to a Codex child is `dispatch_begun`
until the harness sees its `item/completed` with the delivery
marker. If that frame is not seen within `acknowledgement_timeout` (30 s by
default), `ToolResultHandoffs::tick` fails the generation with "Tool-result
receipt timed out; delivery outcome is uncertain". This is fail-closed on
purpose:

1. The worker turns every `dispatch_begun` attempt of its generation into
   `uncertain` (`recover_delivery_attempts`). Nothing is retried.
2. `end_session_after_protocol_failure` kills the app-server and the row
   becomes `exited`. A generation is one-shot, so a late receipt has no effect.
3. The attempt now blocks the session. `AgentSessionRegistry::restart` refuses
   before spawning a child, and the new worker's gate in `run_protocol` refuses
   any worker that gets past it ("Unresolved delivery attempts require
   reconciliation before restart").
4. The next Resume discards the tool-result attempt itself (below) and goes on.

**Resume decides by attempt kind.** A tool-result attempt in
`uncertain` or `rejected` is discarded at Resume, before anything else happens.
A wait's reports come back on the next `orchestrator wait` (`afterReportSeq`),
and in the observed case the model had already consumed the result.
`discard_tool_result_attempts_at_resume` runs from `POST .../resume` (also the
daemon's own startup resume, which calls that route) and from
`AgentSessionRegistry::restart` (also interrupt-respawn). Each discard writes:

- a `server.log` line, `delivery-attempt-auto-discarded session=<id>
  attempt=<id> kind=tool_result state=<state> reason="..."`, never the receipt
  token or the body;
- a context-note transcript line, phase `delivery_attempt_discarded`,
  with `attemptId`, `reason` and up to 2 KiB of the message text (redacted).

**A message with a known sender comes back.** A message a human
or a lead sent travels in the wait result, and its mailbox row is gone once it is
handed out. The stored body names its sender (`from`, `threadId` on the envelope,
`with_stored_origin`), so the discard's own transaction puts that body back on
`<session>:delivery` as a fresh row at priority 1, whole, and acknowledges its old
inbound row. The next `orchestrator wait` returns it with its sender, thread and
role, or the next turn starts with it. The log line and the marker add `message
re-queued (<sender>, thread <id>)`, and the marker adds `requeuedMessageId`. An
uncertain result may have reached the model, so it can see the message twice; that
is the accepted cost, a duplicate over a loss.

A row with no known sender (a system notification, or a body stored by an older
binary) stays discarded, and the marker is all that is left. An older binary's
tracked message still has its inbound row, so the wait guard re-delivers it. A
discard chosen by hand (`resolution="discard"`) never re-queues.

A user turn is never discarded this way, and neither is a `dispatch_begun`
attempt of any kind. The worker's own gate does not discard anything.

**A user turn stays a human or lead decision, per attempt.** `POST
/api/agent-sessions/:id/resume` answers 409 with `unresolvedDeliveryAttempts`
(what remains after the discard) and these paths, and starts no process:

- the Delivery attempts panel on the session page;
- `orchestrator(action="delivery_attempts", sessionId, attemptId,
  resolution=retry|discard)` (admin, and the target must be in the caller's own
  delegation subtree; the bare operator is unrestricted);
- `GET /api/agent-sessions/:id/delivery-attempts` (any authenticated caller),
  then `POST /api/agent-sessions/:id/delivery-attempts/:attempt/resolve` with
  `{"resolution":"retry"|"discard"}` (admin).

Then Resume again. A `dispatch_begun` attempt cannot be resolved until it
settles. Neither choice is safe by default, because the outcome really is
unknown. A tool-result attempt can still be decided by hand before a Resume:

| Attempt kind | Retry | Discard |
|---|---|---|
| Tool result (a wait result; `requestId` starts `tr_`) | may deliver a result the model already acted on | loses it if the model did not; Resume does this by default |
| User turn (`turn/start`) | may send a message the agent already started on, and its memory context with it | loses it if it never arrived |

`detail` does not identify the kind: `recover_delivery_attempts` replaces it.

**Diagnosing a timeout.** The expiry writes one `server.log` line (ids and
counts only, never a token or body):

```
codex-receipt-timeout session=<id> attempt=<id> elapsedMs=<n> timeoutMs=<n> thread=<id> turn=<id> expired=<n> pending=<n>
  lastItem.type=<t> lastItem.tool=<t> lastItem.action=<a> lastItem.status=<s> lastItem.id=<id> lastItem.turn=<id> lastItem.marker=0|1 lastItem.ageMs=<n>
  receiptFramesIgnored.notCompleted=<n> receiptFramesIgnored.error=<n> receiptFramesIgnored.missingMeta=<n> receiptFramesIgnored.notWait=<n>
```

(One line in the log, wrapped here; `lastItem=none` when the thread had no
`item/completed` yet.) The counters cover this adapter's kaarne-server
`item/completed` `mcpToolCall` frames that produced no receipt. A non-wait call
counts as `notWait` whatever its status, and `missingMeta` includes waits that
reserved nothing, which legitimately carry no marker. While the adapter is live
the same counters are on the session row as `receiptFramesIgnored`. They are not
persisted, so after the session exits the log line is the record.

## How T8 is expected to use this

1. Claim with `mailbox_receive` (or move an eligible prefix into a delivery
   queue with `mailbox_transfer_prefix`).
2. Prepare the protocol frame and request id **without I/O**.
3. `begin_delivery_attempt` through the WriteQueue and wait for the commit.
   On `false`, write nothing.
4. Write the frame. Then `finish_delivery_attempt(Accepted|Rejected|Uncertain)`
   on the correlated reply, deadline, EOF or stop. Settle the sender only after
   `accepted` is persisted.
5. A fresh dispatcher refuses to dispatch from a queue where
   `has_unresolved_delivery_attempts` is true. It reconciles, or surfaces the
   uncertainty for an explicit `resolve_delivery_attempt`.
6. Mailbox statistics do not include attempts. Status/queue UI must read both
   stores before Codex is enabled (T8/T10).
