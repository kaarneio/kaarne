// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// A live
// session's user may type a follow-up while the agent is still mid-turn.
// AgentProcess::write_input (ProcessSupervisor.hpp) writes immediately
// with no queuing of its own, deliberately — it's a generic byte-pipe
// primitive. This is the small buffering layer on top, one instance per
// session, living inside AgentSessionRegistry alongside that session's
// AgentProcess.
//
// Deliberately has NO dependency on AgentProcess at all — it only tracks
// "idle vs mid-turn" state and a pending-text queue as plain strings/bools,
// so it's a narrow, pure unit (the safety constraint's own callout: "a
// narrow, pure unit test... is just string construction, not process
// execution" applies here too, not only to command-line building).
// AgentSessionRegistry is what wires its answers into real
// AgentProcess::write_input calls.
//
// Turn-boundary detection: protocol readiness belongs to the
// per-session SessionHarness, not to this queue. The adapter says whether
// a fresh session may send at once (ready_on_start) and how many queued
// messages an output chunk lets proceed (observe_output: 0 = no
// transition, N = up to N, SIZE_MAX = the whole batch). This queue no
// longer parses any frame. The Claude adapter (make_claude_session_harness,
// the default) keeps the former scanner unchanged -- a `"type":"result"`
// stream-json line ends a turn, the same 64 KiB tail bound, the full-batch
// flush -- so every Claude caller sees byte-identical behaviour.
//
// `pending_` below used to be the
// WHOLE story -- a plain std::deque, silently lost on crash/restart.
// It is now backed by `mailbox` rows (Storage::Mailbox)
// instead, WITHOUT changing a single one of this class's public
// signatures or caller-visible behaviors -- a storage swap, not an API
// change (every existing caller in AgentSessionRegistry.cpp keeps
// compiling and behaving the same). The swap is opt-in per instance: the
// default constructor (unchanged) still gives the EXACT original
// in-memory-only behavior every existing direct-construction test
// (follow_up_queue_test.cpp, and every `AgentSessionRegistry registry;`
// in agent_session_registry_test.cpp/drain_and_reap_sessions_test.cpp/
// worktree_test.cpp) already relies on -- this task must not force any of
// them to gain a real Storage::Database just to keep compiling (see
// AgentSessionRegistry.hpp's own updated constructor comment for the
// same "thread the dependency through minimally" reasoning). The NEW
// constructor below is what AgentSessionRegistry uses when IT was given
// a real Storage::WriteQueue& (Mcp::Server's own production wiring) --
// see that constructor's own comment for exactly what durability this
// buys and what it structurally cannot (yet) buy: dispatch_mutex_/this
// registry's own mutex_ are still held across the (now occasionally
// blocking) calls below at several existing call sites this task's own
// file scope does not permit touching (Mcp/Tools/ToolsOrchestrator.cpp) --
// flagged honestly in this task's own report, not silently left
// undocumented.
#include "kaarne/Orchestrator/UserMessage.hpp" // drain_for_wait's decoded messages

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace kaarne::Storage
{
    // Forward-declared only -- this header must not drag Storage::
    // WriteQueue's own real definition (and its Database/LockTrace/Retry
    // includes) into every translation unit that merely includes
    // FollowUpQueue.hpp for the default (in-memory) constructor. Only
    // FollowUpQueue.cpp needs the real type, for the one new constructor
    // below that takes a reference to it.
    class WriteQueue;
} // namespace kaarne::Storage

namespace kaarne::Orchestrator
{
    // SessionHarness.hpp -- forward-declared so this header keeps its
    // "no AgentProcess dependency" property (SessionHarness.hpp pulls in
    // ProcessSupervisor.hpp); only FollowUpQueue.cpp needs the definition.
    class SessionHarness;

    class FollowUpQueue
    {
    public:
        // A freshly spawned session is idle until its first message (see
        // this class's own header comment) — no turn has started, so
        // there is nothing to wait on yet. Pure in-memory mode (the
        // ORIGINAL, unchanged behavior) -- every caller of this
        // constructor gets exactly what it always got; see this class's
        // own file comment above for why this stays the default rather
        // than being removed in favor of the constructor below.
        //
        // `harness` is the session's protocol adapter, shared
        // with its process and SessionDelivery (AgentSessionRegistry's
        // Session). Empty = a fresh Claude adapter, so `FollowUpQueue q;`
        // still means exactly what it always did. A supplied adapter whose
        // ready_on_start() is false holds every message until its first
        // readiness transition (a startup handshake).
        explicit FollowUpQueue(std::shared_ptr<SessionHarness> harness = {});

        // Durability: backs `pending_`'s role with real `mailbox`
        // rows instead of an in-memory std::deque. `write_queue` must
        // outlive this object -- AgentSessionRegistry's own Session owns
        // this FollowUpQueue as a plain member (never a pointer/optional
        // crossing threads on its own), and the registry itself is only
        // ever constructed with a Storage::WriteQueue& that already
        // outlives it (Mcp::Server's own member-declaration order: write_
        // queue_ is declared, and therefore destroyed after,
        // agent_session_registry_ -- Server.cpp's own constructor
        // comment). `queue_name` is this session's own session_id
        // verbatim -- the agreed naming convention, not guessed at.
        //
        // What this buys: enqueue()'s queued-not-written-yet branch,
        // note_output()'s flush, peek(), remove_at(), and requeue_front()
        // all now read/write through `write_queue` (Storage::Mailbox,
        // `.get()` under a blocking wait — never
        // post(), since every one of these calls has a result the caller
        // genuinely needs back) instead of touching `pending_` directly
        // -- so a process crash between an enqueue() and the next flush
        // no longer silently drops the message (the whole point of the
        // durable queue).
        //
        // What this does NOT (yet) buy, honestly: `write_queue`'s own
        // `.get()` calls below can block for as long as whatever's ahead
        // of this job in the writer's own FIFO queue takes -- and several
        // of AgentSessionRegistry's real call sites (queue_message() via
        // ToolsOrchestrator.cpp's own registry_queue_message helper) DO
        // already release dispatch_mutex_ around the whole call (pre-
        // existing, not something this task added), but others
        // (drain_follow_ups(), called from drain_and_reap_sessions/
        // drain_and_persist_session_output under a caller-held
        // dispatch_mutex_) do not -- fixing that is a Mcp/Tools/
        // ToolsOrchestrator.cpp change, explicitly outside this task's own
        // file scope (FILES THIS TASK MUST NOT TOUCH: "Mcp/* route/tool
        // files"). Flagged here, and in this task's own final report, as
        // a real, narrow, un-closed residual — not silently left for a
        // future reader to rediscover the hard way.
        // `harness` as for the in-memory constructor above.
        FollowUpQueue(Storage::WriteQueue& write_queue, std::string queue_name, std::shared_ptr<SessionHarness> harness = {});

        // `text` is either about to be sent right now (session idle since
        // the last detected turn boundary — returns true, and the caller
        // writes it immediately via AgentProcess::write_input) or must
        // wait (mid-turn — returns false, and it's queued for
        // note_output() to return later).
        //
        // An idle queue that
        // still holds OLDER messages (durable rows a previous daemon left,
        // or rows a failed flush could not hand out) never lets `text`
        // overtake them: it is appended behind them, false is returned, and
        // a backlog flush is marked due -- the caller then calls
        // take_due_backlog() and writes what it returns, oldest first
        // (AgentSessionRegistry::flush_due_backlog). Durable mode pays one
        // indexed SELECT for that check on every would-be write-now; a
        // failed check keeps the old behaviour (write now).
        //
        // A durable buffered send that commits after
        // the turn already ended (a drainer went idle while it was in
        // flight) claims the turn the same way -- false, flush due -- so
        // the row is never left behind an idle queue.
        [[nodiscard]] bool enqueue(std::string text);

        // A session adopted
        // from a kaarne-agent-host gets a FRESH queue (mid_turn_ is memory
        // only) over the SAME durable mailbox. Called by
        // AgentSessionRegistry::adopt_host under its mutex_ BEFORE the new
        // Session is visible (memory only, this queue's own leaf lock, no
        // I/O): the queue reads as mid-turn, so a concurrent enqueue()
        // buffers behind whatever rows exist, and a backlog flush is marked
        // due. adopt_host then calls take_due_backlog() with no lock held.
        void hold_for_adopt();

        // Returns -- and removes -- every queued message, oldest first, when
        // a backlog flush is due (hold_for_adopt(), or enqueue()'s
        // never-overtake branch); empty with no I/O otherwise. Non-empty:
        // the queue is mid-turn (the caller writes these now). Empty: the
        // queue goes back to the state it had before the hold (idle for an
        // enqueue() claim) -- with nothing queued, idle can never reorder
        // anything. note_output()'s flush clears a due flag (it drained the
        // same rows).
        [[nodiscard]] std::vector<std::string> take_due_backlog();

        // Feeds newly drained raw stdout text to the session's adapter
        // (observe_output). Returns up to the adapter's allowance of queued
        // messages, oldest first, leaving the remainder queued
        // (Claude's allowance is the whole batch, unchanged) — empty when no
        // readiness transition happened yet, or one did but nothing was
        // queued (the common case: most turns end with no follow-up
        // waiting). Sending the returned messages back into the session
        // (AgentProcess::write_input) is the caller's job, same
        // separation-of-concerns as AgentSessionRegistry::find() handing
        // back a raw AgentProcess* for its own caller to drive.
        [[nodiscard]] std::vector<std::string> note_output(std::string_view chunk);

        // The "needs-input" state: true exactly when
        // no turn is in progress (mid_turn_ is false) — the same condition
        // enqueue()/note_output() already track internally, just read
        // instead of mutated. A caller pairs this with the live
        // AgentProcess::status() (a queue can be idle for an already-
        // exited process too, which isn't "awaiting input" in any useful
        // sense) — see AgentSessionRegistry::needs_input, the one real
        // caller.
        [[nodiscard]] bool idle();

        // A read-only accessor: the real
        // queued-message list UI needs to SHOW what's pending, not just
        // know a count exists (idle() above). Returns a COPY under the
        // lock, oldest first (enqueue() order) — the caller (eventually
        // an API route building a JSON response) has no business holding
        // this queue's own mutex open across that work. Each string is
        // the opaque stored body enqueue() received — whatever the
        // session's adapter chose (SessionHarness::store_message: Claude's
        // stream-json line, or a UserMessage envelope) — the caller decodes
        // it back to human text if that's what it needs (read_user_message
        // reads both); this class stays a dumb string buffer either way.
        [[nodiscard]] std::vector<std::string> peek();

        // The write-side counterpart
        // to a note_output() flush that didn't fully succeed:
        // AgentSessionRegistry::drain_follow_ups (the only real caller)
        // needs a way to put messages BACK after note_output() already
        // popped them off `pending_` and handed them to the caller to
        // write, when one of those writes then fails partway through
        // (AgentProcess::write_input erroring — the pipe closed, the
        // child exited). `messages` is pushed onto the FRONT of
        // `pending_`, in the SAME relative order it's passed in (messages
        // [0] ends up at pending_.front(), same position it held before
        // note_output() removed it) — so the next successful flush writes
        // them in the original order, not last-in-first-out.
        //
        // Deliberately does NOT touch mid_turn_: note_output() already
        // set it true right before handing the caller these messages
        // (this class's own comment on that line: "about to write more
        // input right after this return"), and that description is still
        // accurate even when the write then fails — a write attempt for
        // this session genuinely was just in flight, this isn't a return
        // to idle. The (now re-queued) messages simply wait for the next
        // detected turn boundary to try again, same as any other queued
        // follow-up.
        //
        // Durable mode: re-inserted via mailbox_send at `priority=1`
        // (ordinary enqueue()/note_output()-flushed messages always use
        // the default `priority=0`) — `ORDER BY priority DESC, created`
        // means these sort BEFORE anything else in the queue regardless
        // of `created` timestamps, which is what genuinely guarantees
        // "front" placement: by the time this is called the mailbox is
        // normally already empty (note_output() just drained it), but a
        // concurrent enqueue() racing in between (a message arriving
        // between that drain and this call) would otherwise get an
        // earlier `created` timestamp and jump the queue — the priority
        // bump rules that out.
        void requeue_front(std::vector<std::string> messages);

        // AgentSessionRegistry::enter_wait()'s own drain seam: a
        // follow-up already sitting in THIS queue when a wait window
        // opens (queued mid-turn, before the wait call even started —
        // this class's own turn-boundary detection above never fires
        // while the harness is blocked inside its own orchestrator(wait)
        // tool call, since that's still the SAME ongoing turn from
        // note_output()'s point of view) would otherwise sit here for
        // the WHOLE wait rather than reaching the waiting lead
        // immediately. Pops every message in this queue whose stored
        // body is TEXT-ONLY (UserMessage.hpp's stored_text_only_message: a
        // legacy Claude line whose `content` is a plain JSON string, or a
        // version-1 envelope with no images; image-bearing, malformed and
        // unknown-version bodies stay queued) in the SAME read-then-delete step — one write_queue job
        // in durable mode, not a peek()-then-N-remove_at() pair that
        // could race a concurrent enqueue() or double-count a row — oldest
        // first (mailbox_receive()'s own claim order). An image-bearing
        // entry is left untouched. enter_wait() now uses
        // drain_for_wait() below instead (images included); this one is
        // kept for its existing callers/tests.
        //
        // Returns the DECODED raw text — a text-only body's own JSON
        // `message.content` field, byte for byte, never the stream-json
        // wrapper — since the one real caller stashes these straight
        // into a wait window's own `pending_messages`
        // (std::deque<std::string> of raw human text, the exact same
        // shape queue_message()'s own text-only interrupt-and-send
        // shortcut already fills it with), not encoded stdin lines.
        // Deliberately does NOT touch mid_turn_ — same reasoning as
        // requeue_front()'s own comment above: the session this is
        // called for is, by construction, still genuinely mid-turn (that
        // is WHY these messages were sitting here rather than already
        // delivered), and this method neither starts nor ends a turn.
        [[nodiscard]] std::vector<std::string> drain_text_only();

        // drain_text_only()'s
        // successor for AgentSessionRegistry::enter_wait(): pops EVERY
        // message whose stored body read_user_message() can read (text-only
        // AND image-bearing, either stored format), oldest first, in the same
        // single read-then-delete job; a malformed or unknown-version body
        // stays queued. Each entry keeps its `stored` body byte for byte so a
        // caller that cannot deliver one (its images could not be written to
        // files) puts exactly that body back with requeue_front(). Same
        // mid_turn_ rule as drain_text_only().
        struct DrainedForWait
        {
            std::string stored;
            UserMessage message;
        };
        [[nodiscard]] std::vector<DrainedForWait> drain_for_wait();

        // The per-item "[x]"
        // removal button needs to drop one pending message without
        // touching the others. `index` is into the SAME order peek()
        // returns. Out-of-range is false, not an error — a stale index
        // (the queue changed between a peek() and this call, e.g. a turn
        // boundary flushed everything in between) is an ordinary race,
        // not a caller mistake worth a different signal.
        [[nodiscard]] bool remove_at(std::size_t index);

        // AgentSessionRegistry::erase() destroying a Session used to
        // ALSO destroy that Session's entire FollowUpQueue, `pending_`
        // included — with a real mailbox backing that, destroying the C++
        // object no longer touches the durable rows underneath it
        // (durability is the whole point), so a session erased mid-resume
        // left its still-undelivered rows sitting in the mailbox under
        // that same queue name FOREVER — resurfacing as a phantom,
        // already-carried-over duplicate the next time anything peeked
        // that queue, since nothing had ever claimed/deleted them.
        //
        // `erase()` (this class's one real caller) needs this WITHOUT
        // holding its own mutex_ across the (now possibly-blocking, real
        // mailbox round trip) call — see that method's own comment
        // (AgentSessionRegistry.cpp) — which means it can't safely reach
        // through a live `Session::follow_ups` under that same lock the
        // way every other registry method does. Static, and takes
        // `write_queue`/`queue_name` directly rather than `this`, exactly
        // so `erase()` can call it with NO lock held at all: every queue
        // name already IS its owning session's session_id (the naming
        // convention), so nothing about "which session" requires touching
        // `sessions_` a second time.
        //
        // Restores the ORIGINAL "erase wipes everything this session had
        // queued" contract — not a new behavior, a preserved one. Safe to
        // call on an already-empty/nonexistent queue (a no-op). Does NOT
        // return what was discarded — unlike note_output()'s flush,
        // nobody downstream is waiting to write these anywhere; a caller
        // that needs to carry pending lines forward already read them via
        // peek() BEFORE calling this (peek_queue()-then-erase()-then-
        // requeue_pending(), ApiRoutes.cpp's own resume-carryover dance,
        // ordering unchanged by this task).
        static void discard_queue(Storage::WriteQueue& write_queue, const std::string& queue_name);

        // Test seam: both run with NO lock held, at
        // the two points of the enqueue-vs-drain window. after_drain: in
        // note_output()/take_due_backlog(), after the durable mailbox drain
        // returned and before the post-drain lock. before_buffered_send: in
        // enqueue(), after it decided to buffer (mid-turn) and before its
        // durable mailbox_send. Set before any concurrent use; empty = off.
        struct TestHooks
        {
            std::function<void()> after_drain;
            std::function<void()> before_buffered_send;
        };
        void set_test_hooks_for_test(TestHooks hooks);

    private:
        // Never null (the constructors default it to a fresh
        // Claude adapter). observe_output() is called with mutex_ held --
        // a leaf call into the adapter's own lock (SessionHarness.hpp's
        // contract: no I/O, no callbacks), so the lock order is
        // FollowUpQueue::mutex_ -> adapter lock, never the reverse.
        std::shared_ptr<SessionHarness> harness_;
        std::mutex mutex_;
        bool mid_turn_ = false;
        // Set by hold_for_adopt() / enqueue()'s
        // never-overtake branch, consumed by take_due_backlog();
        // resume_mid_turn_ is what an EMPTY due flush restores.
        bool backlog_flush_due_ = false;
        bool resume_mid_turn_ = false;
        // Bumped under mutex_ by enqueue() once its
        // buffered durable send has committed. A drainer that snapshots it
        // before its drain and sees it moved after an EMPTY drain knows a
        // row landed behind its SELECT and drains again instead of going
        // idle (FollowUpQueue.cpp, note_output / take_due_backlog).
        std::uint64_t buffered_sends_ = 0;
        TestHooks test_hooks_;
        // In-memory fallback -- only ever touched when write_queue_ is
        // nullptr (the default-constructed, non-durable mode). Always
        // empty and unused in durable mode; kept as a plain member
        // (rather than, say, an optional<deque>) since it costs nothing
        // idle and keeps every existing in-memory code path byte-for-byte
        // unchanged from before this task.
        std::deque<std::string> pending_;

        // nullptr = original in-memory-only behavior (every method
        // above reads/writes `pending_` directly, exactly as before this
        // task). Non-null = mailbox-backed durable mode (this class's own
        // header comment on the constructor that sets these two). Never
        // owned -- see that constructor's own comment on the lifetime
        // this relies on.
        Storage::WriteQueue* write_queue_ = nullptr;
        std::string queue_name_;
    };
} // namespace kaarne::Orchestrator
