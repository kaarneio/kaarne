// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The layer over AgentProcess
// that creates and tracks instances of it: mints a
// session id for a freshly spawned AgentProcess and looks it back up by
// that id. Mirrors Sessions::IngestSessionRegistry's own shape (in-memory,
// mutex-protected map — the same reasoning applies
// here: a runner session is scaffolding for one live child
// process, not durable state worth resuming across a kaarned restart).
//
// What this registry deliberately does NOT own: persistence of the
// process's output (Storage::TranscriptStore, a separate module — this
// registry hands back a live AgentProcess*, whatever drains
// read_output() into rows is someone else's call site), and the
// PERSISTENT agent_session work-graph entity (provenance, linking a
// session to a plan/task) a parallel task builds independently — this
// registry's session_id is the one stable, shared concept between them,
// nothing more.
//
// The mailbox narrows the above by exactly one member: this registry may OPTIONALLY
// be given a Storage::WriteQueue& (the constructor below), threaded straight
// into each Session's own FollowUpQueue so its `pending_` queue survives a
// crash/restart via `mailbox` rows (Storage::Mailbox) instead of
// living only in this process's own memory. This is
// NOT a general Storage dependency — the registry itself still does no
// reads/writes of its own, still keeps zero Storage:: state beyond this one
// forwarded pointer, and still compiles/links exactly as before for the
// (default, nullptr) case every existing direct-construction test uses.

#include "kaarne/Error.hpp"
#include "kaarne/Orchestrator/AgentHostClient.hpp" // adopt_host, classify_startup_adopt
#include "kaarne/Orchestrator/ClaudeHarness.hpp" // UserImageAttachment (queue_message's images param)
#include "kaarne/Orchestrator/CodexHarness.hpp" // CodexThreadOptions (make_session_harness)
#include "kaarne/Orchestrator/FollowUpQueue.hpp"
#include "kaarne/Orchestrator/ProcessSupervisor.hpp"
#include "kaarne/Orchestrator/SessionHarness.hpp" // One protocol adapter per Session
#include "kaarne/Orchestrator/MemoryContextInjection.hpp" // SessionDelivery's memory context provider
#include "kaarne/Orchestrator/ToolResultHandoffs.hpp" // SessionDelivery's receipt opt-in
#include "kaarne/Orchestrator/UserMessage.hpp"

namespace kaarne::Storage
{
    // Forward-declared only, same "don't drag the real definition into
    // every translation unit that just includes this header" reasoning
    // FollowUpQueue.hpp's own forward declaration gives — this header's
    // own file comment on what it deliberately does not own (no hard
    // Storage:: dependency) stays true: only the .cpp needs the real
    // Storage::WriteQueue type, for the one new constructor parameter
    // below.
    class WriteQueue;
} // namespace kaarne::Storage

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <expected>
#include <filesystem>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace kaarne::Orchestrator
{
    // The restart gate's refusal. Reaches the row's
    // lastHarnessError through a 300-byte bound (CodexSessionHarness.cpp,
    // kProviderErrorLogBytes): this text must stay under it so the recovery
    // path is never cut off.
    inline constexpr std::string_view kDeliveryReconciliationGateMessage =
        "Unresolved delivery attempts require reconciliation before restart: retry or discard each via "
        "orchestrator(action=\"delivery_attempts\", sessionId, attemptId, resolution=retry|discard), the session page's Delivery "
        "attempts panel, or POST /api/agent-sessions/:id/delivery-attempts/:attempt/resolve";
    static_assert(kDeliveryReconciliationGateMessage.size() < 300);

    // The Resume refusal: the count and every recovery path, for one session.
    [[nodiscard]] std::string unresolved_delivery_attempts_refusal(std::string_view session_id, std::int64_t count);

    // What a Resume does first: one
    // writer job that auto-discards the session's settled tool-result attempts
    // (one server.log line and one transcript marker each, naming the attempt and
    // the reason) and answers how many unresolved attempts remain: user turns,
    // which stay a human's decision, and any dispatch_begun row. Nothing to
    // discard costs a read. The job only touches Storage, never a registry.
    // A discarded message whose body names
    // its sender goes back on the session's delivery queue, whole, in the same
    // transaction, and the log line and marker say "message re-queued (<sender>,
    // thread <id>)". A row with no known sender stays discarded.
    // `.get()` under dispatch_mutex_ goes through UnlockForSlowIo.
    [[nodiscard]] std::future<std::expected<std::int64_t, Error>> discard_tool_result_attempts_at_resume(
        Storage::WriteQueue& write_queue, const std::string& session_id);

    // interrupt()'s own error is genuinely typed: an unknown session id
    // and a real delivery failure (the console helper missing/failing, or
    // control_request erroring out) are different things a
    // caller needs to react to differently (a 404 vs a 5xx at the HTTP
    // layer, ApiRoutes.cpp) — both used to collapse into a bare
    // 404 with no logging at all, which let a delivery failure go
    // undetected (see that route's own comment). `Error::code` carries one of these values (cast to int)
    // rather than the ad hoc 0 every other Error in this class uses.
    // Orchestrator has no dependency on Mcp (ProcessSupervisor.cpp's own
    // established discipline, see write_process_log's comment) so this
    // can't just BE an HTTP status code directly — the caller (ApiRoutes.cpp)
    // maps it to one.
    enum class InterruptErrorKind : int
    {
        UnknownSession = 1,
        DeliveryFailed = 2,
    };

    // THE RULE (a confirmed AB-BA deadlock):
    // never call a Session's FollowUpQueue (mailbox-backed —
    // enqueue/note_output/peek/remove_at/requeue_front are EACH a
    // write_queue.submit(...).get()) or its SessionDelivery (same
    // mailbox-backed write_queue.submit().get() shape, inside
    // send_and_wake()) while holding AgentSessionRegistry::mutex_ for
    // longer than a plain map lookup. Why: the daemon has exactly ONE
    // WriteQueue writer thread; if that thread is itself blocked trying to
    // acquire mutex_ (e.g. add_tool_call_fields' stuck-hint check calling
    // wait_status() from inside a writer job — the confirmed trigger,
    // ApiRoutes.cpp's board-list route), then ANY other thread that holds
    // mutex_ and submits a job to that SAME writer queue (note_output()'s
    // mailbox_drain_all, called from the background transcript drain) can
    // never get it serviced — the writer thread can't reach it, because
    // the writer thread is wedged on the very mutex_ the submitting thread
    // won't release until ITS submitted job finishes. Classic AB-BA, just
    // with "the write_queue's single FIFO slot" standing in for the second
    // lock. Every method below that reaches into a session's FollowUpQueue
    // or SessionDelivery follows the same shape: take mutex_ just long
    // enough to copy the session's own `shared_ptr<Session>` out of
    // `sessions_` (pinning it alive exactly like `process`'s own
    // shared_ptr already protects it against a concurrent erase() — see
    // find()'s own header comment), release mutex_, THEN
    // call through the pinned pointer. `sessions_` itself stores
    // `shared_ptr<Session>` (not `Session` by value) specifically so that
    // pin is possible: a plain map value could be destroyed by a
    // concurrent erase() the instant mutex_ is released, which a raw
    // reference or pointer into it can't survive. SessionDelivery::
    // send_and_wake() is the one documented exception — called WHILE
    // mutex_ IS held (queue_message()/requeue_pending()'s own call sites),
    // for TWO reasons now, not one: (1) its own completion-matching FIFO
    // correctness (SessionDelivery's own `m_`, held for send_and_wake()'s
    // entire call, now also serializes this independently — belt and
    // braces, kept because it's harmless); (2)
    // more importantly, mutex_ is what serializes send_and_wake() against
    // a CONCURRENT erase()/SessionDelivery::stop() for the SAME session —
    // erase() must take mutex_ before it can ever reach stop(), so holding
    // mutex_ across send_and_wake() guarantees stop() can never tear the
    // worker down mid-send. Moving this call out from under mutex_
    // entirely was tried, reasoning
    // that (1) alone was enough — it wasn't: that
    // let erase()/stop() interleave with an in-flight send_and_wake(),
    // abandoning a just-pushed completion and hanging the caller forever
    // (it was reverted; see queue_message()'s own .cpp comment for
    // the full race). Safe to keep holding mutex_ here DESPITE this
    // class's own general rule above, specifically BECAUSE
    // lock_sessions_mutex() (this class's own mechanical guard) makes it impossible for any write_queue job to
    // ever acquire mutex_ from the writer thread — the AB-BA this file's
    // own rule exists to prevent cannot happen here regardless of what
    // send_and_wake()'s own blocking write_queue call does. DO NOT move
    // this back out from under mutex_ without also making
    // SessionDelivery::stop() fulfil any pending completions before
    // tearing the worker down (see queue_message()'s own comment for the
    // exact follow-up shape needed; deliberately not done here).
    class AgentSessionRegistry
    {
    public:
        // `write_queue`
        // defaults to nullptr so every existing call site (every
        // `AgentSessionRegistry registry;` in agent_session_registry_test.cpp/
        // drain_and_reap_sessions_test.cpp/worktree_test.cpp, and this
        // class's own prior implicit default constructor) keeps compiling
        // and behaving exactly as before — "thread the new dependency
        // through minimally", not a signature every caller must now
        // satisfy. Mcp::Server::Server is the one production caller that
        // passes a real one (its own write_queue_, already constructed
        // earlier in the same member-initializer list — Server.cpp's own
        // constructor comment), so every session it starts()/restart()s
        // gets a durable FollowUpQueue for free; a test that constructs a
        // bare `AgentSessionRegistry registry;` still gets the original
        // in-memory-only FollowUpQueue behavior, unchanged. Not owned —
        // must outlive this registry and every session it starts (true by
        // construction for Server's own write_queue_/agent_session_
        // registry_ pair, per that class's own member-declaration order).
        explicit AgentSessionRegistry(Storage::WriteQueue* write_queue = nullptr);

        // Error::code of a start()/restart()
        // refused because stop_deliveries() already ran (negative: disjoint
        // from AgentProcess::spawn's own 0 / Win32 error codes).
        static constexpr int kDeliveriesStoppedErrorCode = -9001;
        // Error::code of a restart() refused before any spawn
        // because the session's delivery queue has unresolved attempts.
        static constexpr int kUnresolvedDeliveryAttemptsErrorCode = -9002;

        // The provider every Session
        // built AFTER this call hands its SessionDelivery (a running session
        // keeps the one it was built with; a restart picks up the current
        // one). Empty = no daemon-side memory context. The daemon installs it
        // once, before it serves routes (Server::register_api_routes). It is
        // only ever invoked by a delivery worker, never under mutex_.
        void set_memory_context_provider(MemoryContextProvider provider);

        // Extra environment a spawn gets once its session id is known
        // (the id is minted inside start(), after every caller's env_overrides were built, so
        // the folders reserved FOR that session -- KAARNE_SCRATCH_ROOT, KAARNE_EXTRA_BUILD_ROOT --
        // can only be named here). Called for start() (both entries) and restart() just before
        // the spawn, outside any registry lock; its pairs are appended AFTER the caller's own
        // and KAARNE_AGENT_SESSION_ID. Empty (the default) = nothing extra; a throwing or empty
        // provider never fails a spawn. The daemon installs it once (Server).
        using SpawnEnvProvider = std::function<std::vector<std::pair<std::string, std::string>>(
            const std::string& session_id, const std::filesystem::path& working_dir)>;
        void set_spawn_env_provider(SpawnEnvProvider provider);

        // Spawns `command_line` in `working_dir` via AgentProcess::spawn
        // and files the result under a freshly minted session id.
        // Propagates spawn()'s own Error unchanged on failure — nothing is
        // registered when spawn fails, so a failed start() never leaves a
        // dead session id behind for find() to return confusingly.
        // `env_overrides` passes straight through to AgentProcess::spawn —
        // see its own header comment (the provider-env-override
        // primitive). `supports_control_request_interrupt`
        // passes straight through too — see AgentProcess::spawn's own
        // header comment; this registry has no opinion of its own on which
        // harnesses support it, the caller (ApiRoutes.cpp, which knows
        // whether it just built a real claude-code command line or a test
        // stand-in) does.
        //
        // `session_harness` is this session's protocol adapter,
        // shared by the process (interrupt correlation on its reader
        // thread, when the flag is set or the adapter pumps a protocol),
        // the FollowUpQueue (readiness) and SessionDelivery (encoding,
        // delivery gating). Empty = a fresh Claude adapter for the queue
        // and delivery, while the spawn keeps the existing arguments exactly
        // (AgentProcess builds its own Claude interrupt adapter from the
        // flag -- the two Claude halves share no state), so every existing
        // caller compiles and behaves unchanged. Pass a FRESH
        // instance: an adapter is never shared across sessions or
        // processes. A protocol-pumping adapter also gets separate stderr
        // (AgentProcess::spawn's separate_stderr) so diagnostics cannot
        // corrupt its stdout.
        [[nodiscard]] std::expected<std::string, Error> start(
            const std::string& command_line, const std::filesystem::path& working_dir,
            const std::vector<std::pair<std::string, std::string>>& env_overrides = {},
            bool supports_control_request_interrupt = false, std::shared_ptr<SessionHarness> session_harness = {});

        // The argv entry, used by POST
        // /internal/agent-processes: `command` carries the program, args, cwd
        // and env_overrides (env_removals/separate_stderr/priority as given;
        // separate_stderr is forced on for a protocol-pumping adapter, as above)
        // and is spawned through AgentProcess::spawn(CommandSpec) -- Windows
        // renders it once, POSIX execs posix_argv with no /bin/sh hop. Same id
        // minting, KAARNE_AGENT_SESSION_ID, refusal and harness rules as the
        // string entry above (one shared body, start_spawned).
        [[nodiscard]] std::expected<std::string, Error> start(const Platform::CommandSpec& command,
            bool supports_control_request_interrupt = false, std::shared_ptr<SessionHarness> session_harness = {});

        // Session resume plan — start()'s own id-minting
        // sibling for the ONE caller that must NOT get a fresh id: resume
        // respawns a Claude conversation (via --resume <external id>) that
        // is still, as far as the rest of Kaarne is concerned, the SAME
        // session — same board row, same transcript history, same
        // session_id every route/link already references. Files the new
        // AgentProcess under the CALLER-supplied `session_id` instead of
        // minting one; overwrites any existing entry under that id (the
        // resume route's own job to kill+erase the old process first, but
        // this doesn't trust that happened — an overwrite here can never
        // leak the old AgentProcess, since Session's destructor runs on
        // replacement same as any other map assignment). Propagates
        // spawn()'s own Error unchanged on failure, same as start().
        //
        // The success
        // value is whatever the OLD AgentProcess entry under this id still
        // had sitting in its own output_buffer, undrained, at the moment
        // it was replaced (empty string if there was no such entry, or it
        // had nothing buffered). Every current caller already erase()s
        // (and, per erase()'s own comment, drains) the old entry itself
        // before calling restart() — so in practice this is normally
        // empty — but restart() itself must never be the one place a
        // buffered-but-unflushed chunk gets silently discarded, regardless
        // of what a future caller does or doesn't do first. The caller
        // persists this (Storage::append_transcript_event, same path the
        // ordinary SSE drain loop uses) — this registry has no Storage
        // dependency of its own to do that itself (see this header's own
        // file comment on what it deliberately does not own).
        // `supports_control_request_interrupt` — same
        // passthrough and reasoning as start()'s own copy of this parameter.
        // `session_harness` -- same as start()'s; the respawned
        // process always gets a NEW adapter (empty = a fresh Claude one),
        // never the replaced Session's, so no request id, partial frame or
        // readiness state carries across a respawn.
        [[nodiscard]] std::expected<std::string, Error> restart(
            const std::string& session_id, const std::string& command_line, const std::filesystem::path& working_dir,
            const std::vector<std::pair<std::string, std::string>>& env_overrides = {},
            bool supports_control_request_interrupt = false, std::shared_ptr<SessionHarness> session_harness = {});

        // ADOPT: files an
        // agent host a PREVIOUS daemon launched, already attached by AgentHostClient::attach (HELLO, ROTATE, READ
        // from the row's cursor), under the row's own `session_id`, exactly where restart() would put a respawn:
        // same Session shape (durable FollowUpQueue with a write queue, a fresh adapter -- empty = Claude; that adapter is also the host client's control_request adapter, as for a launch), so the
        // drain tick / SSE drain read the replay and the live output through the normal read_output -> persist
        // path. Nothing is spawned: the AgentProcess wraps `client` through an Adopt AgentHostLaunchScope (switch-
        // independent). An existing entry under the id is replaced (its buffered output returned, as
        // restart() does). Refused after stop_deliveries(); the client is then only dropped (DETACH) -- an adopted
        // child is never killed by a refusal. follow-ups the previous daemon left in the
        // session's mailbox are written, oldest first, before this returns, and no newer message can overtake
        // them (the new queue holds as mid-turn before it is visible; FollowUpQueue::hold_for_adopt).
        [[nodiscard]] std::expected<std::string, Error> adopt_host(
            const std::string& session_id, std::shared_ptr<AgentHostClient> client, std::shared_ptr<SessionHarness> session_harness = {});

        // A PINNED handle to the live AgentProcess,
        // nullptr (empty shared_ptr) for an unknown session id. A raw,
        // non-owning `AgentProcess*` would only
        // be valid as long as this registry's own map entry was: nothing would keep
        // the object alive once mutex_ was released, so a caller that used
        // the pointer for anything slower than "instant" (close_input()+
        // kill() in stop(), a bound wait_input()/interrupt() call, a
        // multi-message follow-up flush) would race this registry's OWN
        // background reap pass (Tools::drain_and_reap_sessions, ~2s tick),
        // which erase()s the SAME session_id the instant it observes
        // Exited — erase() destroys the Session (and its AgentProcess)
        // synchronously, out from under the still-running caller (a
        // use-after-free).
        //
        // So find() returns a `shared_ptr<AgentProcess>` copied
        // out of the map entry's own shared_ptr under mutex_ — a second
        // owner of the SAME object. erase() (below) only ever drops the
        // MAP's reference; if a caller is still holding a copy from an
        // earlier find(), the AgentProcess stays alive (its destructor runs
        // once the LAST shared_ptr — the caller's local, or the map's own —
        // is gone), so a caller can safely use the returned handle for
        // however long its own operation takes, including across an
        // unlocked interval, without erase() ever able to free the object
        // out from under it. This is the "registry hands out a pinned
        // handle" fix the former lock-contract note
        // pointed at instead of "hold mutex_ across the whole call": the
        // cost of a wrong choice there (blocking every other registry
        // operation — find/erase/list/pid_for across EVERY session — for
        // however long one caller's kill()/wait()/interrupt() takes) is
        // strictly worse than one extra atomic refcount bump per find().
        //
        // Same "safe to call concurrently from multiple threads" contract
        // as before, thread-safety-wise: AgentProcess synchronizes its own
        // internal state (ProcessSupervisor.cpp's output_mutex) independent
        // of this registry's mutex_.
        [[nodiscard]] std::shared_ptr<AgentProcess> find(const std::string& session_id);

        // The live session's protocol adapter
        // (nullptr = no such live session), pinned by the returned shared_ptr
        // exactly like find() above. The caller invokes the adapter's leaf
        // calls (SessionHarness::launch_facts) with NO registry lock held --
        // mutex_ is released before this returns.
        [[nodiscard]] std::shared_ptr<SessionHarness> session_harness(const std::string& session_id);

        // The real OS pid of a tracked session's
        // child, for a caller with its own Storage::Database handle (this
        // registry has none of its own — see this header's own file
        // comment) to persist onto the agent_session row right after
        // start()/restart() succeeds, via Storage::set_os_pid, at the SAME
        // call site that already writes that row's own status='running'
        // (Storage::create_agent_session). This registry deliberately
        // does not make that call itself: doing so would give
        // AgentSessionRegistry a hard Storage dependency it doesn't have
        // today (CMakeLists.txt's kaarne_core target links kaarne_orchestrator
        // unconditionally, unlike kaarne_storage, precisely BECAUSE this
        // module has none — see that target's own comment) — an
        // architecture change out of scope here. nullopt for
        // an unknown session_id, or (AgentProcess::pid()'s own comment)
        // the not-yet-implemented POSIX platform.
        [[nodiscard]] std::optional<long long> pid_for(const std::string& session_id);

        // Every currently tracked session id — what a caller that needs to
        // sweep "every live session" (e.g. Storage::TranscriptStore's own
        // drain loop) iterates, without reaching into this registry's
        // internals.
        [[nodiscard]] std::vector<std::string> list_session_ids();

        // Stops tracking a session. Does NOT kill the process — a caller
        // that wants that calls AgentProcess::kill() through find() first,
        // same two-step convention IngestSessionRegistry::erase leaves to
        // its own callers (commit enqueues the job, then erases).
        //
        // Returns whatever this session's
        // AgentProcess still had sitting in its own output_buffer,
        // undrained, at the moment of erase (empty for an unknown session
        // id, or one with nothing buffered) — the last chance to see those
        // bytes before the AgentProcess (and its buffer) is destroyed. The
        // caller persists this itself, same reasoning as restart()'s own
        // comment above.
        //
        // find()'s own header comment above: this only
        // drops the MAP's shared_ptr reference now, not necessarily the
        // object itself. If some other caller is still holding a copy of
        // this session's AgentProcess from an earlier find() (e.g. stop()
        // mid-kill()), the object stays alive — its actual destruction
        // (closing pipes, joining the reader thread) is deferred to
        // whenever that last outstanding shared_ptr goes out of scope, same
        // as any other shared_ptr. read_output() below is still called
        // BEFORE this drops the map's own reference, so the "last chance to
        // see buffered bytes" contract is unchanged: nothing about erase()
        // returning is delayed by another holder existing.
        //
        // This session's SessionDelivery worker (if any) is
        // stop()ped explicitly, under mutex_, before this method's own
        // FollowUpQueue::discard_queue() sweep runs (AgentSessionRegistry.cpp)
        // -- see SessionDelivery::stop()'s own header comment for the race
        // this ordering closes (a still-live worker mid-claim/mid-write on
        // exactly the row discard_queue is about to sweep).
        //
        // Also drops the id's open Codex receipt-wait board
        // records (tool_wait_windows_), so wait_status() stops reporting a
        // wait whose waiter died without closing it.
        //
        // And the ordinary wait window (waiting_)
        // too, in the same locked section. The window is keyed by the
        // WAITING session, and that wait runs inside this session's own
        // nested Kaarne MCP child, which dies with the process erase() is
        // called for (every caller killed it or saw it Exited; the reap
        // pass terminates orphaned job members). Left behind, the dead
        // window swallowed every later text message (queue_message's wait
        // fast path) -- after a resume too, so no new turn ever started.
        // Messages still pending in it are kept (stash, bounded) for the
        // next restart() of this id: take_orphaned_wait_messages().
        [[nodiscard]] std::string erase(const std::string& session_id);

        // The text messages a dropped wait window
        // (erase()/restart() above) still held for `session_id`, encoded
        // through the session's CURRENT adapter (store_message), oldest
        // first, and forgotten. Meant for a respawn route right after its
        // restart(): the lines join its requeue_pending() carry-over. Empty
        // when nothing was stashed or no session is registered under the id
        // (the stash is then kept). Never touches the WriteQueue.
        [[nodiscard]] std::vector<std::string> take_orphaned_wait_messages(const std::string& session_id);

        // The natural-exit status hand-off of the
        // background reap pass (Tools::drain_and_reap_sessions). Without it,
        // a session that exited with no dashboard tailing it (the SSE close
        // path is the only other natural-exit status writer) would keep status
        // 'running' forever. note_natural_exit records an id the reap pass
        // just erased as Exited (with the exit code erase() stashed);
        // take_natural_exits hands every recorded id to the NEXT pass, which
        // writes running -> exited unless the id is live again (a resume /
        // respawn re-registered it) or the row is already closed (a /stop or
        // /kill route wrote 'killed' in the meantime -- the one-pass delay is
        // what lets that deliberate write land first). Plain map ops under
        // mutex_; bounded by kRecentExitCacheCap.
        struct NaturalExit
        {
            std::string session_id;
            std::optional<int> exit_code;
        };
        void note_natural_exit(const std::string& session_id);
        [[nodiscard]] std::vector<NaturalExit> take_natural_exits();

        // Stops and joins EVERY live session's SessionDelivery worker
        // without erasing anything (processes, follow-up queues, wait state
        // and the map are untouched; a later erase()/destruction finds each
        // worker already stopped and its stop() is a no-op). Mcp::Server's
        // destructor calls this BEFORE WriteQueue::stop_and_drain(): a
        // worker's exit path (mark_delivery_uncertain's finish_delivery_
        // attempt, the receipt release/recovery) and any in-flight claim
        // make WriteQueue `.get()` calls, which a stopped writer never
        // services. Pins every Session under mutex_, releases it, then stops
        // each with NO registry lock held (each stop is bounded by the
        // worker's own store calls and AgentProcess::close_input()).
        // The same locked section sets
        // deliveries_stopped_, so every later start()/restart() refuses
        // (kDeliveriesStoppedErrorCode) instead of spawning a fresh worker
        // nothing would ever stop -- one that already spawned its child
        // when this lands kills it and registers nothing.
        void stop_deliveries();

        // The follow-up
        // queue. `text` (plus any pasted `images` — image-paste plan)
        // is stored ONCE through the session's own adapter
        // (SessionHarness::store_message -- Claude's stream-json
        // line byte for byte) and either buffered — as that stored
        // body — in that session's own FollowUpQueue to flush at the next
        // detected turn boundary (session mid-turn), or, when the session
        // is idle, handed to SessionDelivery instead (this used to be a direct, unrecorded
        // AgentProcess::write_input call right here — see SessionDelivery's
        // own header comment for why and what durability that now buys) in
        // durable mode, or written directly via AgentProcess::write_input,
        // unchanged, in the original in-memory mode (write_queue_ ==
        // nullptr). See FollowUpQueue.hpp's own header comment for the full
        // idle/mid-turn model. Errors only for an unknown session_id; in
        // in-memory mode, a write_input failure once flushed propagates
        // that failure the same way write_input always did -- in durable
        // mode, an immediate-delivery send always returns success once
        // durably recorded (SessionDelivery's own worker handles a
        // subsequent write_input failure, extending the claim rather than
        // losing it — see that class's own drain_once() comment), the same
        // "success means durably accepted" semantics the mid-turn queued
        // branch already has.
        //
        // interrupt-and-send branch: when `session_id`
        // currently has an open (live) wait window (enter_wait() above), the
        // message is stashed there instead (take_wait_messages()'s own
        // header comment) and this returns success immediately, WITHOUT
        // touching the FollowUpQueue at all — nothing enqueued for a later
        // turn boundary.
        //
        // This now holds for an
        // image-bearing message too (it replaces the earlier attachment
        // pointer, which woke the wait with "[attachment message queued for
        // your next turn: ...]" while the real message ALSO went the
        // FollowUpQueue path: the image reached a waiting agent twice, and
        // only after it ended its turn). The images are written to files
        // under <wait attachments root>/<session-id>/ (WaitAttachments.hpp,
        // no lock held), and the ONE window entry carries the text plus one
        // "[attachment saved for you: ... <path> ...]" line per file and the
        // structured {name, bytes, kind, path} list — the agent opens them
        // with its own Read tool in the same turn. If a file cannot be
        // written, or the window closed meanwhile, the message takes the
        // ordinary path below with its real images instead: delivered
        // exactly once either way.
        //
        // `origin` says WHO sent this and, for a human's reply into an
        // agent<->user message thread, WHICH thread. Default-constructed
        // (both fields empty) = "unknown sender, not a thread reply": every
        // caller that predates threads, byte-identical behavior. Two effects when set:
        //   * the wait-window entry (either branch above) carries `from`/
        //     `thread_id` as structured fields (WaitMessage below), which
        //     the orchestrator(wait) result surfaces as `from`/`threadId`;
        //   * a THREAD reply's agent-bound text is prefixed with
        //     thread_reply_header() (one line naming the thread id and how
        //     to answer it) on EVERY path -- wait window, FollowUpQueue,
        //     idle write -- so the thread id survives each consumer that
        //     only ever sees text (next-turn delivery, enter_wait()'s
        //     queued-text drain, exit_wait()'s leftover re-queue, the build
        //     tool's own wait interruption, an older nested kaarne.exe's
        //     proxy). The header is only ever WRITTEN here, from a
        //     structured origin, never parsed back out of text -- a lead's
        //     `send` whose text happens to look like one cannot forge a
        //     structured threadId/from.
        struct MessageOrigin
        {
            std::string from;      // "user" | a sender session id | "" = unknown
            std::string thread_id; // message_thread id; "" = not a thread reply
            // The question a ruling
            // message is about (Tools::rule_question's delivery to the
            // asker and its lead); "" = not a ruling. Carried as a
            // structured field exactly like thread_id (the wait result's
            // `questionId`); unlike thread_id it adds no text header -- the
            // ruling's own text already names the question.
            std::string question_id;
            // A channel @mention
            // wake: the channel and the post that mentioned this session
            // (Tools::channel_delivery). Carried as structured fields like
            // question_id (the wait result's `channelId`/`postId`); no text
            // header is added here -- the deliverer's own text already
            // carries the untrusted-channel-message prefix. "" / 0 = not a
            // channel mention.
            std::string channel_id;
            // No default member initializer on purpose: this struct is used
            // as a `MessageOrigin origin = {}` default argument inside the
            // enclosing class (queue_message / queue_message_first), and GCC
            // rejects that while a nested class's NSDMI is still unparsed
            // (CWG 1397). Every construction is aggregate init ({} or
            // designated), so an omitted post_id is still 0.
            std::int64_t post_id;
        };
        [[nodiscard]] static std::string thread_reply_header(const std::string& thread_id);

        [[nodiscard]] std::expected<void, Error> queue_message(
            const std::string& session_id, std::string text, std::vector<UserImageAttachment> images = {},
            MessageOrigin origin = {});

        // queue_message() with the
        // branch it took, for POST /internal/agent-processes/:id/messages to
        // name in its 200 body. queue_message() is exactly this, minus the
        // outcome. Every success value means the message is durably held:
        //   * WaitWindow -- handed to the session's live wait window;
        //   * Delivered  -- written now (Claude: write_input resolved;
        //                   Codex: the harness accepted it, as a turn or as
        //                   a wait result whose receipt was accepted);
        //   * Buffered   -- recorded and not yet delivered: the FollowUpQueue
        //                   holds it for the next turn boundary, OR (Codex,
        //                   a delivery-tracking session) a write-now row nobody accepted
        //                   within tracked_delivery_wait_bound() -- the
        //                   session is mid-turn; its next wait or its next
        //                   turn delivers it, exactly once;
        //   * ToolWait   -- recorded in an open Codex receipt wait's mailbox.
        enum class QueueOutcome
        {
            WaitWindow,
            Delivered,
            Buffered,
            ToolWait,
        };
        [[nodiscard]] static std::string_view queue_outcome_name(QueueOutcome outcome);
        [[nodiscard]] std::expected<QueueOutcome, Error> queue_message_outcome(
            const std::string& session_id, std::string text, std::vector<UserImageAttachment> images = {},
            MessageOrigin origin = {});

        // How long a write-now send to a delivery-
        // tracking (Codex) session waits for the harness to accept it before
        // queue_message() returns Buffered instead. Never an untimed wait:
        // a Codex session mid-turn accepts the row only at its next wait's
        // receipt or its turn boundary, which can be an hour away (the
        // an unbounded wait once parked an HTTP worker for hours and
        // blocked --stop). The abandoned completion slot is harmless: a late
        // fulfilment (acceptance, receipt, stop) sets a promise whose future
        // is gone, and the slot leaves pending_completions_ then.
        // Default kTrackedDeliveryWaitBound; the setter is a test seam
        // (atomic -- never takes mutex_). Claude keeps its synchronous
        // write_input contract, unchanged.
        static constexpr std::chrono::milliseconds kTrackedDeliveryWaitBound{5000};
        [[nodiscard]] std::chrono::milliseconds tracked_delivery_wait_bound() const;
        void set_tracked_delivery_wait_bound_for_test(std::chrono::milliseconds bound);

        // Feeds `output_chunk` (whatever AgentProcess::read_output() just
        // drained for this session) into that session's FollowUpQueue and
        // writes back every message it reports ready to flush. Meant to be
        // called from whichever call site drains read_output() — today
        // that's the SSE relay route (ApiRoutes.cpp) — right after each
        // drain, so nothing queued waits longer than the next poll tick
        // after its turn actually ends. Returns how many messages were
        // successfully written; 0 for an unknown session_id, no turn
        // boundary yet, or nothing queued (all three are the ordinary
        // case, not an error). A write_input failure partway through a
        // multi-message flush stops there — the remaining messages are
        // dropped, not re-queued, in this v0 (a real retry policy is a
        // follow-up).
        std::size_t drain_follow_ups(const std::string& session_id, std::string_view output_chunk);

        // Originally a purely
        // graceful alternative to a caller reaching through find() to
        // kill() — close the session's stdin (AgentProcess::close_input)
        // and trust a well-behaved child to notice EOF and exit on its
        // own. That trust is misplaced: a child mid-turn (a Claude
        // harness, never blocked on a stdin read at all) keeps running
        // after its stdin closes, so orchestrator(action="stop") could
        // return {"stopped": true} while the real OS process stayed alive.
        // This method's own name and every existing
        // caller's comment already documented stop() as ending the
        // session outright (distinct from interrupt()'s real pause-the-
        // turn semantics) — so it now HONORS that contract for real:
        // close_input() first (best-effort — still gives a well-behaved
        // child the chance to shut down cleanly and flush any last
        // output), then unconditionally kill() (idempotent, a no-op if
        // the child already exited on its own by then), so a returned
        // success is an honest guarantee the process is gone, not a
        // best-effort hope.
        //
        // TerminateProcess
        // returning is not the same thing as the process actually being
        // gone (kill()'s own header comment — a grandchild holding this
        // process's stdout pipe open is one concrete way the two diverge,
        // but even without that, TerminateProcess only REQUESTS
        // termination, it doesn't block for it), and the failure to
        // avoid is exactly a caller observing
        // {"stopped": true} while the real process stayed Running. stop()
        // therefore bound-waits (wait_for_exit, kStopWaitTimeoutMs — generous,
        // not "TerminateProcess is fast" optimistic, but still well under
        // any caller's own request timeout) for status() to actually
        // leave Running before returning, so success really does mean
        // gone, not just asked-to-go. A timeout is reported as an error,
        // not swallowed into a false success — same honesty this
        // function's whole reason for existing already
        // established for close_input() alone not being trusted. Does NOT
        // stop tracking the session — same two-step convention as
        // kill()/erase() above; a caller still erase()s once it has
        // observed the process really exited (e.g. via status()/wait()).
        // Errors for an unknown session_id, or for a bound-wait timeout.
        // Calls note_stop_requested() first.
        [[nodiscard]] std::expected<void, Error> stop(const std::string& session_id);

        // Tells the session's adapter that Kaarne is
        // about to end its process on purpose, so the death it observes is
        // not reported as a harness failure (CodexSessionHarness::
        // note_stop_requested; a no-op for every other adapter and for an
        // unknown id, and skipped when the child's stdout already closed --
        // a death that came before the request keeps its error). Must run
        // BEFORE the process is closed. stop() does it
        // itself; a route that kill()s a found process directly (hard kill,
        // the cascade's hard-kill branch, /resume of a live session) calls it
        // right before that kill(). Pins the adapter under mutex_ and makes
        // the leaf adapter call after releasing it -- no queue, mailbox or
        // WriteQueue call either way, so it is safe under dispatch_mutex_.
        void note_stop_requested(const std::string& session_id);

        // True once note_stop_requested() ran for the
        // CURRENT incarnation of `session_id` (recorded even when the child's
        // stdout had already closed); false for an unknown id. The reap pass
        // (Tools::drain_and_reap_sessions) reads it to tell a natural exit
        // (closed 'exited' + exit code before erase()) from one a
        // stop/kill route caused (left to that route's own 'killed' write).
        // Plain map lookup under mutex_.
        [[nodiscard]] bool stop_was_requested(const std::string& session_id);

        // The real SIGINT-equivalent, distinct from
        // stop() above (which in practice ends the session, not just the
        // current turn — see AgentProcess::interrupt()'s own comment).
        // Same shape as stop(): does not stop tracking the session or wait
        // for anything.
        //
        // The returned Error, on failure, is typed: `code`
        // is InterruptErrorKind::UnknownSession or ::DeliveryFailed (cast
        // to int) — see that enum's own comment. On
        // success, the returned InterruptOutcome::mechanism says WHICH
        // mechanism actually delivered it (AgentProcess::interrupt()'s own
        // comment); this registry does not interpret it, only propagates
        // it unchanged from the underlying AgentProcess — a caller with
        // mechanism-dependent follow-up (ApiRoutes.cpp's post-interrupt
        // respawn dance) reads it from here.
        //
        // `fallback` is passed straight
        // through to AgentProcess::interrupt() (InterruptFallback's own
        // comment, ProcessSupervisor.hpp); the default keeps every existing
        // caller byte-identical. A None-fallback miss is DeliveryFailed.
        //
        // A session whose adapter pumps its own
        // protocol (Codex) is interrupted through that protocol ONLY -- the
        // fallback is forced to None whatever the caller asked, because a
        // console Ctrl+C would end the app-server, not the turn. A rejected
        // interrupt is an Error; an unanswered one stays unknown (an Error
        // naming the missing acknowledgement), never a guessed success.
        [[nodiscard]] std::expected<InterruptOutcome, Error> interrupt(
            const std::string& session_id, InterruptFallback fallback = InterruptFallback::ConsoleHelper);

        // queue_message()'s "deliver
        // this FIRST" sibling, for a lead's interrupting send: the message
        // must be the first content the child sees once its interrupted
        // turn ends, ahead of anything already queued for it. Four cases,
        // decided in this order:
        //   * an open wait window -> pushed to the FRONT of that window's
        //     pending_messages (the wait returns reason="message" on its
        //     next tick, this message first);
        //   * a receipt-publishing
        //     (Codex) session with an open tool-wait registration -> its
        //     receipt mailbox at priority 1 (SessionDelivery::
        //     route_message_first), WaitWindow: the wait's next reserve
        //     returns it first, and its turn -- the wait's own tool call --
        //     is never cancelled. No registration open -> the two cases
        //     below, unchanged. Claude never takes this case;
        //   * the session is idle between turns -> identical to
        //     queue_message() (written right now, so it IS the next turn's
        //     first content);
        //   * mid-turn -> FollowUpQueue::requeue_front() (priority=1 in
        //     durable mode — sorts ahead of every ordinary queued message),
        //     flushed by the next detected turn boundary exactly like any
        //     other queued follow-up.
        // Pin-then-unlock, same rule as queue_message(): no
        // FollowUpQueue call is made while mutex_ is held. The idle/mid-turn
        // split has the same narrow check-then-act window FollowUpQueue::
        // enqueue() itself already has (a turn boundary landing between the
        // idle() read and the requeue) — closed here by re-reading idle()
        // afterwards: if the session went idle with this message still
        // queued, it is pulled back (FollowUpQueue::remove_at(0) — the
        // priority-1 row is index 0) and delivered through queue_message()
        // instead, so it can never sit stranded behind a turn that already
        // ended. Text only (no image attachments — the one caller never
        // sends any). Errors only for an unknown session_id or a failed
        // immediate write, same as queue_message().
        //
        // Returns WHICH case delivered it, because the caller's next step
        // depends on it: only QueuedFront leaves a turn in flight worth
        // cancelling. After WrittenNow the message itself has just started
        // (or is about to start) the child's next turn — a harness cancel
        // sent then would abort the very turn carrying it; after WaitWindow
        // the child's own wait returns with it on its next poll tick.
        enum class QueueFirstOutcome
        {
            WaitWindow,
            WrittenNow,
            QueuedFront,
        };
        //
        // `origin` is queue_message()'s own MessageOrigin
        // (a lead's interrupting send records its sender so a waiting
        // session's wait result carries `from`); default = unchanged.
        [[nodiscard]] std::expected<QueueFirstOutcome, Error> queue_message_first(
            const std::string& session_id, std::string text, MessageOrigin origin = {});

        // The "interrupted" board signal.
        // In-memory only, same tier as WaitStatus below (never persisted —
        // the durable record is the transcript marker the tool writes):
        // record_interrupt() stores who interrupted `session_id`, when, and
        // an excerpt of the message; last_interrupt() reads it back
        // (nullopt = never interrupted by a lead in this process's
        // lifetime). Quick map ops under mutex_ only. Deliberately NOT
        // cleared by erase(): an interrupt-respawn/resume erases and
        // re-creates the SAME id, and the record should survive that; one
        // small entry per lead-interrupted session id is the whole cost.
        struct InterruptRecord
        {
            std::string by;
            std::chrono::system_clock::time_point at;
            std::string excerpt;
        };
        void record_interrupt(const std::string& session_id, InterruptRecord record);
        [[nodiscard]] std::optional<InterruptRecord> last_interrupt(const std::string& session_id);

        // The SAFE
        // replacement for a caller that used to do
        // `find(session_id)->wait(timeout_ms)` directly (ApiRoutes.cpp's
        // /kill, /resume, /delete, and the interrupt-respawn routes):
        // that pattern held a raw AgentProcess* across a blocking
        // OS wait while dispatch_mutex_ was released around it,
        // completely unprotected against a CONCURRENT caller (a second
        // click on the same route, or a different route entirely)
        // calling erase() on the SAME session_id mid-wait — erase()
        // destroys the Session (and its AgentProcess), and
        // AgentProcess::wait() touches impl_ with no synchronization of
        // its own (ProcessSupervisor.cpp), so that's a real
        // use-after-free, not a theoretical one. This closes it by never
        // holding a pointer across an unlocked interval at all: each
        // poll iteration takes mutex_ fresh, re-finds the session, and
        // does a bounded (near-instant) presence/status check under that
        // SAME lock — erase() needs the same mutex_, so it can never run
        // between this method's own find() and its own status()/wait()
        // call. The sleep between iterations holds NO lock at all
        // (neither mutex_ nor, if a caller wraps this whole call in
        // UnlockForSlowIo, dispatch_mutex_) — this is a MUCH narrower
        // exclusion than the mutex this used to sit under: only other
        // registry operations (find/erase/etc., across every session,
        // not just this one) are briefly blocked per poll tick, not
        // every DB read/write and every unrelated /api/* route. Returns
        // the exit code once observed, nullopt on timeout OR if the
        // session was erased by someone else while this was waiting
        // (nothing left to report a code for — same "no error" shape
        // find() already uses for an unknown id).
        [[nodiscard]] std::optional<int> wait_for_exit(const std::string& session_id, int timeout_ms);

        // "needs input" MEANS: this session has a
        // live, still-running process, AND its FollowUpQueue is idle (no
        // turn in progress right now, per FollowUpQueue::idle's own
        // "type":"result" detection) — i.e. the harness already produced
        // whatever output it was going to produce for this turn and is
        // sitting there with nothing left to do until a human sends the
        // next message. False for an unknown session id, an already
        // exited/killed process, or a process still mid-turn. Honestly
        // undecidable (also false) for a session this registry lost track
        // of — e.g. after a kaarned restart, where only the persisted
        // Storage::AgentSessionRow survives, not the live AgentProcess/
        // FollowUpQueue this state actually lives in.
        [[nodiscard]] bool needs_input(const std::string& session_id);

        // A board-row JSON builder used
        // to call find()+needs_input() (each their own mutex_ lock/unlock)
        // ONCE PER ROW -- two lock acquisitions per row, just
        // to answer "is this session live, and if so is it idle" for a
        // handful of ACTUALLY live sessions (this map is sized to
        // sessions_, not to however many historical rows a caller is
        // rendering). One lock, one pass over sessions_, handed back as a
        // plain map the caller can look up per row with no further locking
        // — same "batch the per-row cost into one snapshot" shape
        // already applied to repo/workspace/backlinks
        // lookups (AgentSessionJson.cpp). A session_id present in the
        // returned map IS this registry's own `find() != nullptr` answer
        // (has_live_process); its bool value is exactly what needs_input()
        // would have returned for that id right now. An id absent from the
        // map means "not currently live," the same honest default
        // find()/needs_input() already give for an unknown id — a caller
        // must not distinguish "never existed" from "existed a moment ago,
        // exited between snapshot and use," same inherent race every other
        // registry read already carries.
        [[nodiscard]] std::unordered_map<std::string, bool> snapshot_live_sessions();

        // The registry-level halves of
        // FollowUpQueue::peek()/remove_at(): this class is what actually
        // owns a session's FollowUpQueue (private Session::follow_ups),
        // so reaching either one from an API route goes through here,
        // same "registry is the one place that reaches inside a Session"
        // discipline queue_message/drain_follow_ups above already follow.
        // Errors only for an unknown session_id — remove_queued's own
        // false (not an error) for an out-of-range index is FollowUpQueue::
        // remove_at's own honest race-vs-mistake distinction, unchanged.
        [[nodiscard]] std::expected<std::vector<std::string>, Error> peek_queue(const std::string& session_id);
        [[nodiscard]] std::expected<bool, Error> remove_queued(const std::string& session_id, std::size_t index);

        // restart()'s
        // own gap: erase() (this class's own header comment) destroys a
        // Session's FollowUpQueue along with everything else, so anything
        // a caller had queue_message()d but not yet flushed at the moment
        // of a respawn (interrupt-respawn, /resume — both ApiRoutes.cpp)
        // was silently gone, with only the still-persisted
        // kaarne_user_message ECHO left behind to make it look delivered.
        // peek_queue() already lets a caller read those pending, already-
        // encoded stdin lines out before calling erase(); this is the
        // write-back half — applied to whatever Session now lives under
        // `session_id` (normally the fresh one restart() just created),
        // one line at a time, through the SAME enqueue()-then-write-if-
        // idle path queue_message() itself uses (no new flush logic: a
        // freshly restarted session's FollowUpQueue starts idle, same as
        // a freshly start()ed one — see FollowUpQueue's own header
        // comment — so in practice every line here writes to the new
        // process's stdin immediately, landing exactly where it would
        // have if the respawn had never happened). Errors only for an
        // unknown session_id (nothing left to deliver these lines to) or
        // the first write_input failure encountered (stops there, same
        // "don't invent a retry policy" restraint drain_follow_ups
        // documents for its own partial-flush case) — a caller that wants
        // to log or persist the lines it couldn't apply back still has
        // its own copy, the vector it passed in.
        [[nodiscard]] std::expected<void, Error> requeue_pending(
            const std::string& session_id, const std::vector<std::string>& encoded_lines);

        // How a message reaches a session inside orchestrator wait before
        // the wait returns: INTERRUPT & SEND. A session's own host-side
        // orchestrator(wait) poll loop (ToolsOrchestrator.cpp) is, from
        // this registry's point of view, just another blocking MCP tool
        // call — the underlying AgentProcess is genuinely idle (it wrote
        // a tool_use and is blocked reading the tool_result), so
        // FollowUpQueue's own turn-boundary detection (mid_turn_, "a real
        // 'type':'result' line") never fires until that WHOLE wait call
        // returns and the outer turn actually ends, which can be up to
        // kWaitMaxTimeoutSec away — exactly the multi-hour delay that
        // was observed. enter_wait() below marks
        // `session_id` as currently inside such a call; queue_message()
        // (see its own updated header comment) consults this BEFORE
        // touching the ordinary FollowUpQueue at all: a message arriving
        // while a wait window is open is stashed here instead, for that
        // SAME wait loop's own take_wait_messages() poll to pick up and
        // return immediately (reason "message") — never buffered for a
        // turn boundary that may not come for a long time.
        //
        // `deadline` is wall-clock (std::chrono::system_clock), not
        // steady_clock — this is also the "waiting / potentially stuck"
        // status that has to be visible on the session's own
        // board row (wait_status() below), and a board row needs a real
        // timestamp to show a human, not an opaque steady_clock duration.
        // Idempotent / last-write-wins for a caller that calls this twice
        // for the same id (a retried registration) — overwrites the
        // previous window, keeps whatever was already pending.
        //
        // The gap
        // the paragraph above's own "never fires until that WHOLE wait
        // call returns" left open: that reasoning only covers a message
        // sent WHILE this wait window is already open. A message queued
        // into FollowUpQueue BEFORE this call — mid-turn, from an
        // earlier send this same still-ongoing turn never got around to
        // flushing — was left sitting there for the wait's own full
        // deadline too, since entering a wait doesn't itself end a turn.
        // This method now also drains any such already-queued
        // follow-up (FollowUpQueue::drain_for_wait(), called with NO
        // lock held — see this class's own top-of-file rule) straight
        // into the just-registered window, ahead of anything a message
        // sent during the wait adds after it, so the wait's very first
        // poll tick already returns reason="message" instead of
        // delaying it.
        // image-bearing entries are drained too, their images written to
        // files exactly as queue_message() does (its header comment); one
        // whose files cannot be written goes back to the FollowUpQueue.
        void enter_wait(const std::string& session_id, std::chrono::system_clock::time_point deadline);

        // Un-registers `session_id`'s wait window. Returns any message
        // that arrived (queue_message's interrupt-and-send branch) but
        // was never picked up by that session's own take_wait_messages()
        // — normally empty; the one real window is a message landing in
        // the last poll tick, after that tick's own take_wait_messages()
        // call already came back clean, but before the wait loop's own
        // cleanup (this call) runs. The caller re-delivers these through
        // the ordinary queue_message() path (this class's ToolsOrchestrator.cpp
        // caller does exactly that) rather than silently dropping them —
        // once this returns, `session_id` is no longer "waiting", so that
        // re-delivery lands in the normal FollowUpQueue, same as any
        // other message sent to a session that isn't inside a wait call.
        [[nodiscard]] std::vector<std::string> exit_wait(const std::string& session_id);

        // The "waiting / potentially stuck" signal itself — nullopt when
        // `session_id` has no open wait window right now. A caller
        // (agent_session board-row JSON, orchestrator(action="sessions"/
        // "get")) shows `since`/`deadline` so a human can tell "waiting by
        // design, N seconds into a 1500s budget" from "wedged" without
        // having to interrupt anything to find out.
        struct WaitStatus
        {
            std::chrono::system_clock::time_point started_at;
            std::chrono::system_clock::time_point deadline;
        };
        [[nodiscard]] std::optional<WaitStatus> wait_status(const std::string& session_id);

        // Pops and returns EVERY message currently stashed for
        // `session_id`'s open wait window, oldest first — empty for an
        // unknown id, no open window, or (the ordinary case, most ticks)
        // nothing pending. Each message is handed to exactly one caller,
        // exactly once (a std::deque swap under mutex_): this pop IS "the
        // queue row marked consumed atomically at that moment"
        // (the delivery contract's own wording) — there is no separate durable row to
        // mark consumed, so there is no window where a message could be
        // observed twice or lost between "delivered" and "marked."
        [[nodiscard]] std::vector<std::string> take_wait_messages(const std::string& session_id);

        // `orchestrator(wait)`'s
        // reason="message" result used to carry ONLY the attachment pointer's
        // human sentence (make_attachment_pointer(), AgentSessionRegistry.cpp)
        // for an image-bearing message, with nothing machine-readable
        // about WHAT was attached — a waiting lead had to guess from free
        // text whether "an image" meant one screenshot or six. `bytes` is
        // a best-effort decoded-size estimate (ClaudeHarness.hpp's
        // base64_decoded_size, display-only, never re-decoded into real
        // bytes); `kind` is the attachment's media type (e.g.
        // "image/png"); `name` is whatever the sender's own client
        // supplied (ApiRoutes.cpp's POST .../messages route; empty when
        // it didn't).
        //
        // `path` is the file
        // queue_message()/enter_wait() wrote the image's decoded bytes to
        // (WaitAttachments.hpp, <root>/<session-id>/...) when the message
        // was delivered INTO a wait window; `bytes` is then the real decoded
        // size. Empty for an entry that never had a file (an older daemon's
        // proxied entry, an inbound row recorded earlier).
        struct AttachmentSummary
        {
            std::string name;
            std::size_t bytes = 0;
            std::string kind;
            std::string path;
        };

        // One pending wait-window entry: `text` is exactly what
        // take_wait_messages() above already returns for this same entry
        // (the human-readable text: for an image-bearing
        // message it ends with one "[attachment saved for you: ...]" line
        // per saved file); `attachments` is empty for a text-only message,
        // one summary (with `path`) per attached image otherwise. Deliberately a NEW type, not a
        // change to take_wait_messages()'s own `std::vector<std::string>`
        // return shape — that signature is shared by ToolsBuild.cpp's own
        // build-wait interruption path and the cross-daemon proxy wire
        // format (RegistryProxyClient.cpp, the internal
        // /internal/agent-processes/:id/wait/messages route), neither of
        // which changes here, and orchestratorTranscript.js
        // renders `messages[]` from OLD, already-persisted transcript rows
        // too (plain strings) — widening take_wait_messages() itself would
        // force every one of those unrelated call sites to either break or
        // learn to ignore a field they never needed. take_wait_messages_
        // detailed() below is purely ADDITIVE: same pending_messages_
        // deque, same pop-once-consumed contract, richer element type,
        // used ONLY by the one caller that actually has somewhere to put
        // the extra data (ToolsOrchestrator.cpp's own orchestrator(wait)
        // handler, LOCAL-registry path only — see that caller's own
        // comment for the proxied case's honest gap).
        struct WaitMessage
        {
            std::string text;
            std::vector<AttachmentSummary> attachments;
            // queue_message()'s own MessageOrigin,
            // carried through unchanged; both empty for any entry whose
            // sender was not recorded (see MessageOrigin's own comment).
            std::string from;
            std::string thread_id;
            // MessageOrigin::question_id, carried through.
            std::string question_id;
            // MessageOrigin::channel_id/post_id, carried through.
            std::string channel_id;
            std::int64_t post_id = 0;
        };

        // Same pop-and-return contract as take_wait_messages() (oldest
        // first, empty for an unknown id/no window/nothing pending,
        // consumed exactly once) — see that method's own comment. Calling
        // BOTH this and take_wait_messages() for the same session_id
        // between two ticks would each only see whatever was left after
        // the other's pop (same "one queue, one consumer per tick" shape
        // every other pending_messages reader already assumes); the one
        // real caller (ToolsOrchestrator.cpp) uses exactly one of the two,
        // never both, for a given wait loop.
        [[nodiscard]] std::vector<WaitMessage> take_wait_messages_detailed(const std::string& session_id);

        // A window nobody can still
        // pick up is DEAD: past its deadline by more than the grace, or not
        // polled (enter_wait/take_wait_messages*) for longer than the limit.
        // queue_message() never stashes into a dead window: it drops it,
        // re-delivers the window's stash (oldest first) through the ordinary
        // follow-up path, then delivers the new message the same way. Every
        // live wait loop polls at least every 2 s (ToolsOrchestrator.cpp's
        // adaptive_wait_poll_interval, build wait's 1 s tick), and its
        // registered deadline is never earlier than its loop deadline.
        static constexpr std::chrono::seconds kWaitWindowDeadlineGrace{5};
        static constexpr std::chrono::seconds kWaitWindowUnpolledLimit{15};

        // Test-only seam for the "unpolled" half above: replaces
        // steady_clock::now() for THIS registry's last_poll_at stamps and
        // checks. Per instance, deliberately not the process-global
        // Orchestrator::Clock (ClockSeam.hpp): a stamp taken under one
        // FakeClock and read after it is gone would misfire. An empty
        // function restores the real clock. The deadline half uses
        // system_clock directly (a test passes a past deadline).
        using WaitClock = std::function<std::chrono::steady_clock::time_point()>;
        void set_wait_clock_for_test(WaitClock clock);

        // Where an image
        // delivered into a wait window is written (WaitAttachments.hpp:
        // <root>/<session-id>/). Empty (the default) = resolve
        // wait_attachments_root() (KAARNE_ATTACHMENTS_ROOT, else
        // kaarne_home_dir()/attachments) at each delivery. A test points it at
        // a private directory; a non-writable root makes every image-bearing
        // message take the ordinary next-turn path instead (nothing lost).
        void set_wait_attachments_root(std::filesystem::path root);

        // Durable wait-result handoffs for a session
        // whose adapter tracks tool-result receipts (Codex with a configured
        // receipt server). The wait tick (ToolsOrchestrator.cpp) and build
        // wait (ToolsBuild.cpp) of such a session take this path INSTEAD of
        // enter_wait/take_wait_messages*/exit_wait; every other session
        // (Claude, Codex without receipts) keeps that window unchanged.
        //
        //   open    -> a registration handle (distinct per call and per
        //              process generation). Queued text-only follow-ups move
        //              first (mailbox_transfer_prefix) into the session's
        //              receipt mailbox, so the first reserve sees them.
        //   reserve -> the registration's complete reservation so far (<= 64
        //              messages / 256 KiB), each with the sender origin the
        //              routed queue_message() carried (empty when unknown).
        //   prepare -> the exact MCP result to publish, with receipt _meta;
        //              durable attempts are committed BEFORE it returns. An
        //              Error = publish nothing (begun input stays uncertain).
        //   close   -> releases unpublished claims; idempotent; never another
        //              registration's.
        //
        // Every entry point pins the Session under mutex_ and releases mutex_
        // before entering SessionDelivery (pin-then-unlock): the work
        // below takes SessionDelivery's protocol_dispatch_mutex_ and makes
        // WriteQueue `.get()` calls. Errors carry ToolWaitErrorKind codes;
        // Unsupported means "this session does not publish receipts -- use
        // the ordinary wait window".
        enum class ToolWaitErrorKind : int
        {
            Unsupported = 1,
            UnknownSession = 2,
            Failed = 3,
        };
        struct ToolWaitReserved
        {
            std::string id;
            std::string text;
            std::string from;      // "" = unknown (a system notification, or an older stored row)
            std::string thread_id; // message_thread id; "" = not a thread reply
        };
        [[nodiscard]] std::expected<std::string, Error> open_tool_wait(const std::string& session_id, std::chrono::milliseconds timeout);
        [[nodiscard]] std::expected<std::vector<ToolWaitReserved>, Error> reserve_tool_wait(
            const std::string& session_id, std::string_view handle);
        [[nodiscard]] std::expected<std::string, Error> prepare_tool_result(
            const std::string& session_id, std::string_view handle, std::string_view result);
        [[nodiscard]] std::expected<void, Error> close_tool_wait(const std::string& session_id, std::string_view handle);
        // True while `session_id` has an open tool-wait registration -- the
        // owner-side truth, for tests and diagnostics. The board's waiting
        // indicator reads wait_status(), which also reports
        // an open registration's window when no ordinary window is open.
        [[nodiscard]] bool has_open_tool_wait(const std::string& session_id);

    private:
        // The body both start() entries share; `spawn`
        // gets the minted id, the control harness and whether the adapter
        // pumps a protocol (= separate_stderr).
        using StartSpawn = std::function<std::expected<std::unique_ptr<AgentProcess>, Error>(
            const std::string& id, std::shared_ptr<SessionHarness> control, bool pumps)>;
        [[nodiscard]] std::expected<std::string, Error> start_spawned(
            const StartSpawn& spawn, bool supports_control_request_interrupt, std::shared_ptr<SessionHarness> session_harness);

        // `process` changed from `unique_ptr` to
        // `shared_ptr` so find() (above) can hand out a second owner of the
        // SAME object instead of a raw, non-owning pointer that erase()
        // could free out from under a caller mid-use. Constructing this
        // field from AgentProcess::spawn()'s own `unique_ptr<AgentProcess>`
        // result (start()/restart(), this file's own .cpp) works unchanged
        // — shared_ptr has a converting constructor from an rvalue
        // unique_ptr of the same type.
        // No longer a plain aggregate: unordered_map::
        // try_emplace()'s own piecewise-construct machinery forwards its
        // trailing args through a std::tuple, which turns even a genuine
        // prvalue argument into an xvalue by the time it reaches Session's
        // own construction — fine for `process` (shared_ptr is movable),
        // but FollowUpQueue has NEITHER a copy NOR a move constructor (it
        // owns a std::mutex), so a Session shaped as a plain 2-member
        // aggregate could only ever be try_emplace()'d with a FollowUpQueue
        // already fully built elsewhere — which is exactly what doesn't
        // compile (confirmed the hard way: MSVC's own template
        // instantiation chain traces straight back to FollowUpQueue's
        // deleted copy constructor). Two explicit constructors below,
        // selected by the caller (start()/restart(), this file's own
        // .cpp), each build `follow_ups` DIRECTLY in their own member-
        // initializer-list — no FollowUpQueue value ever passes through
        // try_emplace()'s forwarding machinery at all, so no move/copy of
        // it is ever needed.
        // The piece the mailbox left open: FollowUpQueue::
        // enqueue()'s "session is idle, write it right now" branch never
        // touched the mailbox at all, so that ONE path (queue_message()'s/
        // requeue_pending()'s own `write_now` branch, this header's own
        // updated comments below) stayed what it had been --
        // a fire-once OS primitive, no redelivery, no record if the pipe
        // write silently fails. This closes it: `send_and_wake()` durably
        // `mailbox_send()`s the text (queue = this session's own
        // session_id, same convention FollowUpQueue's own mid-turn branch
        // already uses) BEFORE returning a future, then notifies a small
        // dedicated background worker (one std::jthread per durable
        // Session, started at construction, joined at destruction) that
        // does the actual `mailbox_receive()` + `AgentProcess::write_input()`
        // — an in-process condition-variable wake, never a poll loop, so
        // delivery latency stays near-instant instead of regressing to
        // whatever interval a poll would need.
        //
        // The CALLER
        // (queue_message()/requeue_pending()) still BLOCKS on the SAME
        // completion the worker produces, via `send_and_wake()`'s returned
        // future — this is NOT a fire-and-forget async return. The
        // decoupling this class buys is between "durably recorded" and
        // "delivered", for crash-safety, never between "the caller asked"
        // and "the caller found out what happened" — every existing
        // caller's synchronous "returns once write_input actually
        // resolved, success or Error" contract (registry_proxy_propagation_
        // test.cpp's own dispatch_mutex_-release regression test,
        // among others) is preserved byte-for-byte. The `.get()`
        // on that future happens OUTSIDE AgentSessionRegistry::mutex_ (this
        // class's own send_and_wake() CALL, made under that lock, only
        // does the mailbox_send() + notify part under it — see
        // AgentSessionRegistry.cpp's queue_message()/requeue_pending() for
        // exactly where the blocking `.get()` wait happens, and for why
        // mutex_ is held across the call itself --
        // dropping it would open an erase()-vs-
        // send_and_wake hang race), so this is no worse,
        // lock-hold-wise, than the direct write_input() call it replaces:
        // still a (possibly slow) wait, still outside the registry's own
        // mutex_.
        //
        // Deliberately lives HERE, not in FollowUpQueue -- FollowUpQueue's
        // own file comment is explicit that it has "NO dependency on
        // AgentProcess at all", and this class's whole job is calling
        // AgentProcess::write_input. It also deliberately does NOT touch
        // FollowUpQueue's own mailbox bookkeeping (pending_/peek()'s rows)
        // at all -- a `send_and_wake()`'d row is claimed and deleted by
        // THIS class's own worker, independent of note_output()'s own
        // mailbox_drain_all() (FollowUpQueue.cpp), so peek()/note_output()
        // keep behaving exactly as they did without it.
        //
        // Queue NAME (this class's own constructor argument, set by
        // AgentSessionRegistry's Session constructor below to
        // `session_id + ":delivery"`, NEVER the bare `session_id`
        // FollowUpQueue already owns) is deliberately its OWN separate
        // mailbox namespace, not shared with FollowUpQueue's `session_id`
        // queue: FollowUpQueue::peek()/
        // mailbox_list_entries has no way to distinguish "already
        // delivered, pending this worker's own cleanup" rows from
        // "genuinely mid-turn, waiting for the next turn boundary" rows
        // sharing one queue name -- a caller's peek() could transiently see
        // BOTH. The separate `:delivery` namespace makes that ambiguity
        // structurally impossible: nothing FollowUpQueue itself ever reads
        // or writes touches this namespace, and nothing this class touches
        // is ever visible to peek()/note_output().
        //
        // Default-constructed (no-op: write_queue_ stays nullptr, no thread
        // ever starts) for the in-memory Session constructor below, same
        // "durable mode is opt-in per instance" shape FollowUpQueue's own
        // two constructors already established.
        //
        // A test drives THIS class directly and standalone, never
        // through AgentSessionRegistry at all (so the test can prove the
        // class is robust on its own, independent of any caller's locking
        // discipline around it). SessionDelivery stays a private
        // implementation detail for every ordinary caller; this one named
        // friend is the sole exception, letting a test-only shim
        // (kaarne::Orchestrator::SessionDeliveryDirectTestAccess,
        // agent_session_registry_test.cpp) name and construct it. Nothing
        // about SessionDelivery's own public/private split changes --
        // friendship here only grants the right to NAME the nested type at
        // all; which of its members that shim may then call is still
        // governed by SessionDelivery's own access specifiers below.
        // Unqualified on purpose: this implicitly forward-declares
        // SessionDeliveryDirectTestAccess in the innermost enclosing
        // namespace (kaarne::Orchestrator) if nothing already has -- a
        // QUALIFIED friend name here would instead require that type to
        // already be declared, which it isn't anywhere else in production
        // code (it lives only in the test file).
        friend struct SessionDeliveryDirectTestAccess;
        // The codex_* delivery tests' own shim
        // (tests/support/SessionDeliveryTestAccess.hpp), a SEPARATE name so
        // agent_session_registry_test.cpp's existing definition of the one
        // above stays untouched and the two never collide (ODR).
        friend struct SessionDeliveryOptInTestAccess;

        class SessionDelivery
        {
        public:
            SessionDelivery() = default;

            // `process` is a COPY of the Session's own pinned shared_ptr
            // (the same pin-then-unlock pattern) -- fixed for this object's whole lifetime,
            // never re-read from the registry, since a Session (and
            // therefore its SessionDelivery) is never mutated in place;
            // restart()/start() always construct a brand new Session.
            //
            // `harness` is the Session's own adapter (empty = a
            // fresh Claude one): every claimed body is written through its
            // encode_message(); a protocol-pumping adapter runs the
            // run_protocol() worker loop instead of run().
            //
            // `acknowledgement_timeout` bounds, for an
            // adapter that tracks delivery outcomes (Codex), each control
            // frame write and each user turn from its write to the
            // persisted acceptance. Ignored for Claude.
            //
            // `session_id` is the
            // agent_session row this worker records the adapter's reported
            // CLI version on (persist_launch_facts); empty = never (the
            // standalone test shims).
            //
            // `memory_context` (empty =
            // off) is asked, for every turn a delivery-tracking adapter whose
            // memory_context_thread() is non-empty (Codex) is about to start,
            // for the digest/recall block to add (its own input item) -- see
            // MemoryContextInjection.hpp and memory_context_for() below.
            SessionDelivery(Storage::WriteQueue& write_queue, std::string queue_name, std::shared_ptr<AgentProcess> process,
                std::shared_ptr<SessionHarness> harness = {},
                std::chrono::milliseconds acknowledgement_timeout = std::chrono::seconds(30), std::string session_id = {},
                std::chrono::milliseconds launch_facts_window = std::chrono::seconds(30), MemoryContextProvider memory_context = {});

            // Idempotent -- see stop()'s own comment. Safe to run on a
            // default-constructed (never-started) instance.
            ~SessionDelivery();

            SessionDelivery(const SessionDelivery&) = delete;
            SessionDelivery& operator=(const SessionDelivery&) = delete;
            SessionDelivery(SessionDelivery&&) = delete;
            SessionDelivery& operator=(SessionDelivery&&) = delete;

            // Durably records `text` under this session's own queue name,
            // registers a completion slot for it, THEN wakes the
            // background worker to promptly claim + write it. Returns a
            // future the caller `.get()`s (outside any lock it holds) to
            // learn the SAME `std::expected<void, Error>` a direct
            // `AgentProcess::write_input()` call would have returned --
            // this class's own file comment above explains why that
            // synchronous contract is preserved rather than resolved early.
            //
            // A default-constructed (write_queue_ == nullptr) instance
            // returns an already-satisfied future holding success --
            // defensive only, no real caller should ever reach this.
            //
            // Completion slots are KEYED BY THE MAILBOX ROW
            // ID mailbox_send() returned. The FIFO reasoning below held for
            // callers, but not for a recovered row: a startup drain racing a
            // fresh send could write the recovered row and resolve the NEW
            // caller's promise with the recovered row's result. Now a row
            // with no slot (recovery) resolves nobody. Registration and
            // stop() stay serialized under `m_`; the worker takes `m_`
            // before resolving, so even an instant delivery cannot overtake
            // the slot's registration. The earlier rationale, kept for
            // history:
            //
            // Completion matching is a plain FIFO (`pending_completions_`
            // below), not keyed by the mailbox row's own id: this queue
            // name has exactly one producer method (this one), and every
            // call to it is serialized end-to-end (slot push through the
            // mailbox_send() insert) TWICE over now: by THIS method
            // holding `m_` for its own entire duration
            // AND (relying on `m_`
            // ALONE and dropping the caller-side lock opens an
            // erase()-vs-send_and_wake hang race) by
            // every CALLER still being serialized through
            // AgentSessionRegistry::mutex_ (queue_message()/
            // requeue_pending() call this from within their own locked
            // section, same as originally) -- so at most one
            // send_and_wake() call is ever in-flight per session at a
            // time, and a slot is always pushed (at the back) strictly
            // BEFORE its own mailbox_send() call runs, so the worker's own
            // claim order (`mailbox_receive`'s `ORDER BY priority DESC,
            // created`, and this method never varies priority) always
            // matches this queue's own push order. A crash-recovery
            // leftover row (no caller left waiting for it) never gets a
            // slot pushed for it at all -- see drain_once()'s own comment
            // for how that stays a safe, matched no-op instead of stealing
            // the wrong promise.
            [[nodiscard]] std::future<std::expected<void, Error>> send_and_wake(std::string text);

            // Durably records `text` for this
            // worker WITHOUT a completion slot (exactly like a recovered
            // row: nobody waits for it) and wakes the worker. Used by
            // AgentSessionRegistry::drain_follow_ups to hand a turn-boundary
            // flush to a delivery-tracking adapter's worker, which then owns
            // dispatch, acceptance and uncertainty. An Error means the body
            // was NOT recorded (worker stopped/failed, or mailbox_send
            // failed) -- the caller keeps it. Same `m_` discipline as
            // send_and_wake(); never called with AgentSessionRegistry::mutex_
            // held (it is a write_queue .get()).
            [[nodiscard]] std::expected<void, Error> hand_off(std::string text);

            // A message the adapter refused BEFORE it was
            // queued anywhere (SessionHarness::refuses_message, asked by
            // deliver_ordinary): the same visible trace refuse_claimed_message
            // leaves (one delivery_refused note, one session-delivery-refused
            // line), with no row, no slot and no promise -- the sender hears
            // the Error from its own call. Write-queue jobs only, no lock;
            // never called with AgentSessionRegistry::mutex_ held.
            void note_unqueued_refusal(const std::string& stored, const Error& error);

            // The receipt surface. Present only
            // when the adapter tracks tool-result receipts (Codex with a
            // receipt server) AND the instance is durable; Claude and Codex
            // without receipts never have it, and then never touch
            // protocol_dispatch_mutex_ (publishes_tool_results() is a const
            // member read, no lock).
            [[nodiscard]] bool publishes_tool_results() const { return tool_handoffs_ != nullptr; }

            // queue_message()'s routing for a publishing session, decided
            // under protocol_dispatch_mutex_ so it is atomic with open's
            // prefix transfer and with reserve/prepare/close: while a wait
            // registration is open and the FollowUpQueue's mailbox is empty
            // (FIFO), text goes durably into the receipt mailbox
            // (`routed`, no completion slot -- the sender returns once the
            // row is durable; the receipt settles the attempt later);
            // otherwise it is enqueued on `follow_ups` exactly as the
            // ordinary path would (`write_now` = FollowUpQueue::enqueue's
            // answer). An Error = nothing was recorded.
            struct RoutedMessage
            {
                bool routed = false;
                bool write_now = false;
            };
            [[nodiscard]] std::expected<RoutedMessage, Error> route_message(FollowUpQueue& follow_ups, std::string_view follow_up_queue,
                std::string text, bool text_only);

            // queue_message_first's
            // case 1b. Under protocol_dispatch_mutex_ (atomic with open/
            // reserve/prepare/close, so exactly once against a racing
            // close): while a wait registration is open, `stored` (a body
            // already through the adapter's store_message) is recorded in
            // the receipt mailbox at priority 1 -> true; the
            // wait's next reserve returns it ahead of every not-yet-reserved
            // row, and a close without publish leaves it there for the
            // worker to deliver first next turn. Deliberately ignores the
            // FollowUpQueue backlog barrier route_message honours ("first"
            // overtakes a parked image, as requeue_front would). false = no
            // open registration, no receipt surface, or the record failed
            // (worker stopped) -- nothing recorded; the caller keeps the
            // message on its ordinary path. Never with
            // AgentSessionRegistry::mutex_ held (a WriteQueue `.get()`).
            [[nodiscard]] bool route_message_first(std::string stored);

            // Owner operations behind AgentSessionRegistry's entry points of
            // the same names (see there). Caller thread, no registry lock;
            // each takes protocol_dispatch_mutex_ for its whole body.
            [[nodiscard]] std::expected<std::string, Error> open_tool_wait(std::chrono::milliseconds timeout, std::string_view follow_up_queue);
            [[nodiscard]] std::expected<std::vector<ToolWaitReserved>, Error> reserve_tool_wait(std::string_view handle);
            [[nodiscard]] std::expected<std::string, Error> prepare_tool_result(std::string_view handle, std::string_view result);
            [[nodiscard]] std::expected<void, Error> close_tool_wait(std::string_view handle);
            [[nodiscard]] bool has_open_tool_wait();

            // Test-only evidence: how
            // many times protocol_dispatch_mutex_ was acquired. Stays 0 for
            // every Claude and every non-publishing session.
            [[nodiscard]] int protocol_dispatch_acquisitions_for_test() const
            {
                return protocol_dispatch_acquisitions_.load(std::memory_order_relaxed);
            }
            // Test-only: drives the one acquisition site
            // directly, so a test can prove its writer-thread guard.
            [[nodiscard]] std::unique_lock<std::mutex> lock_protocol_dispatch_for_test() { return lock_protocol_dispatch(); }
            // Test-only: how many send_and_wake() completion
            // slots are still unsettled -- 0 once every row's sender has been
            // fulfilled (accepted turn, accepted wait receipt, failure, stop).
            [[nodiscard]] std::size_t pending_completions_for_test()
            {
                std::lock_guard<std::mutex> lock(m_);
                return pending_completions_.size();
            }
            // memory_context_for() for the delivery tests
            // (nullopt = delivered without one). Worker-thread state: call
            // only while no row is being delivered.
            [[nodiscard]] std::optional<std::string> memory_context_for_test(const std::string& message_id, std::string_view stored)
            {
                auto memory = memory_context_for(message_id, stored, std::stop_token{});
                if (!memory || memory->text.empty())
                {
                    return std::nullopt;
                }
                return std::move(memory->text);
            }

            // Stops and
            // joins the background worker BEFORE returning, so a caller
            // that's about to sweep this same queue name (FollowUpQueue::
            // discard_queue(), AgentSessionRegistry::erase()'s own next
            // step) can never race a still-live worker that's mid-claim or
            // mid-write_input on the very row it's about to sweep. Called
            // explicitly by erase() (this class's own real caller), and
            // again implicitly by the destructor for every other teardown
            // path -- both idempotent, since a second stop() on an
            // already-joined (non-joinable) worker is a no-op.
            //
            // Wakes a
            // worker blocked inside write_input() on a full pipe (a child
            // that stopped reading) BEFORE joining, so it fails with an
            // error instead of hanging this join -- and with it erase(),
            // which calls stop() under AgentSessionRegistry::mutex_. The
            // in-memory (never-started) instance skips it. Two callers, two
            // kinds of session:
            //  - erase(): the child was already killed or observed Exited.
            //  - stop_deliveries() (~Server: --stop, --restart, redeploy):
            //    the session is LIVE and, when host-backed, must survive
            //    the daemon.
            // So the wake depends on the backend, not the caller:
            //  - stdio child: close_input() -- the child's stdin closes
            //    (bounded: AgentProcess, up to ~2 s of CancelSynchronousIo
            //    retries). Fine for both callers: a stdio child dies with
            //    the daemon anyway.
            //  - host-backed (find_agent_host_client): abandon_input() --
            //    NEVER close_input(), whose CLOSE_INPUT frame would close
            //    the child's real stdin and end `claude -p`. It refuses
            //    further writes locally, wakes a writer waiting for the
            //    host's reply and one blocked inside
            //    the pipe write itself, by cancelling the connection
            //    (bounded ~1 s); the host keeps the child and its stdin.
            //    abandon_input() never waits (the
            //    re-cancel runs on the client's own thread); erase() calls
            //    it and waits for the writer BEFORE taking mutex_.
            void stop();

        private:
            void run(std::stop_token stop_token);
            // The worker loop for a protocol-pumping adapter
            // (SessionHarness::pumps_protocol). Writes the adapter's control
            // frames in order, then claims user rows only while
            // delivery_ready(); polls every 10 ms (bounded cv wait) so
            // handshake deadlines advance without child output. A transport
            // or protocol failure settles every pending caller and refuses
            // later sends (worker_failure_). Never used for Claude.
            void run_protocol(std::stop_token stop_token);
            // True = readiness (delivery_ready() false) stopped
            // the drain before an empty mailbox was observed -- retry after
            // the next readiness transition. Always false for Claude.
            bool drain_once(std::stop_token stop_token);
            // Worker thread only, from
            // drain_once(). A claimed row the adapter refused with
            // kDeliveryRefusedErrorCode (SessionHarness.hpp): deleted from the
            // mailbox (never handed back, which used to make it re-claimed by
            // every new generation), one kaarne_context_note phase
            // "delivery_refused" on the transcript (reason + redacted text,
            // never image bytes), that row's own send_and_wake slot settled
            // with `error`, and one session-delivery-refused log line. No
            // transport_failed(): the session lives. Write-queue jobs and m_
            // only, never a registry lock.
            void refuse_claimed_message(const std::string& id, std::int64_t received, const std::string& body, const Error& error);
            // The transcript note both refusals write
            // (messageId only when a row existed). Write-queue job, no lock.
            void append_refusal_note(const std::string& id, const std::string& body, const Error& error);

            // Worker thread only. The
            // bounded memory context for claimed row `message_id`, handed to
            // prepare_delivery_with_memory() next to the UNCHANGED stored body;
            // nullopt = nothing at all (no provider, no thread, no text, nothing
            // to show or mark, or a provider error, which is logged). A context
            // computed for a row is cached by row id (memory_context_cache_), so
            // a re-claim of the same row in this worker (an attempt that was not
            // committed, a visibility-timeout return) reuses it instead of
            // asking again: one digest/recall call per row. The
            // served-ledger write is the accepted reply's
            // (persist_delivery_replies, PendingDelivery::memory), so the text
            // may be empty while marks remain. Called with
            // protocol_dispatch_mutex_ possibly held (receipt sessions) and never
            // with any registry/Server lock: the provider bounds its own wait and
            // honours `stop_token`.
            [[nodiscard]] std::optional<MemoryContext> memory_context_for(
                const std::string& message_id, std::string_view stored, std::stop_token stop_token);

            // The delivery-outcome opt-in
            // (SessionHarness::tracks_delivery_outcomes). Worker thread
            // only, no lock held around their store calls (`m_` only for
            // slot bookkeeping). persist_delivery_replies() persists each
            // turn/start reply for the active attempt (accepted/rejected)
            // BEFORE settling its sender's slot -- a rejection is returned
            // as an Error so the worker halts; mark_delivery_uncertain()
            // settles a dispatch_begun attempt as uncertain on stop, EOF,
            // transport failure or the acknowledgement deadline.
            [[nodiscard]] std::expected<void, Error> persist_delivery_replies();
            void mark_delivery_uncertain();

            // The reader -> writer handoff of the codex-cli version. The
            // process READER thread only records it in the adapter (leaf
            // lock, observe_control_output -- unchanged, no DB call, no new
            // lock). This WORKER reads it with the adapter's leaf call
            // launch_facts() and hands it to the WriteQueue with post()
            // (non-blocking enqueue), called from run_protocol() at the one
            // point of each iteration where NO lock is held
            // (protocol_dispatch_mutex_ released, m_ not yet taken). The row
            // may not exist yet (routes create it after start(); a proxied
            // nested launch creates it after the daemon answered): the job
            // reports whether a row matched and the worker re-posts, one job
            // in flight at a time, every kLaunchFactsRetry until
            // kLaunchFactsWindow has passed, then gives up. Worker-thread
            // only; the job shares nothing but `outcome` (an atomic).
            void persist_launch_facts();

            // One greppable server.log line,
            // "codex-cli-version-not-recorded session=<id> version=<v>
            // reason=<...>", when a version the adapter reported will never
            // reach the row. Marks the persist state done (logs once).
            // Worker-thread only, no lock held.
            void log_launch_version_lost(std::string_view reason, std::string_view version, std::string_view write_state);
            // The run_protocol() exit half of the above: a version known to the
            // adapter but not confirmed written when the worker leaves.
            void log_launch_version_lost_on_exit(bool stop_requested);

            // run() calls this after run_protocol()
            // returned, with NO lock held (m_, protocol_dispatch_mutex_ and
            // AgentSessionRegistry::mutex_ all released). When run_protocol()
            // ended on a failure (`protocol_failed_`) of a protocol-pumping
            // adapter (Codex) while the child is still Running and its stdout
            // open, and the worker was not asked to stop: the session is over
            // -- nothing can deliver to it any more -- so it is treated like a
            // process death: the child is killed through this session's own
            // AgentProcess (its tracked handle and exact-pid descendant walk,
            // never by image name), one server.log line, and (when the worker
            // has a row id) a WriteQueue post() of status "exited" (the
            // writer job touches Storage only). No respawn. A stopped worker
            // (erase/resume/kill/shutdown own the process) and a child that
            // already exited (EOF) keep their existing paths.
            void end_session_after_protocol_failure(std::stop_token stop_token);

            // protocol_dispatch_mutex_ acquisition (counted for
            // the test above), the receipt batch-settle (worker, called from
            // persist_delivery_replies with protocol_dispatch_mutex_ held),
            // the owned thread/turn snapshot every owner op validates
            // against, and hand_off()'s body returning the new row id.
            [[nodiscard]] std::unique_lock<std::mutex> lock_protocol_dispatch();
            // After the batch commits, every accepted row
            // that a send_and_wake() caller is waiting on (a write-now row the
            // session's next wait reserved, instead of the worker dispatching
            // it as a turn) gets its completion slot fulfilled with success --
            // the receipt IS that row's delivery. Lock order: worker thread,
            // protocol_dispatch_mutex_ (held) -> `m_` (taken only for the slot
            // lookup); never AgentSessionRegistry::mutex_, never a WriteQueue
            // call under `m_`.
            [[nodiscard]] std::expected<void, Error> persist_tool_result_receipts();
            [[nodiscard]] std::expected<ToolResultContext, Error> tool_wait_context();
            // `priority` is mailbox_send's own: 0 for
            // hand_off/route_message, 1 for route_message_first.
            [[nodiscard]] std::expected<std::string, Error> record_slotless(std::string text, int priority = 0);

            // Assumes `m_` is ALREADY
            // held by the caller (stop() and run()'s own stop-path both
            // call this before releasing `m_`). Fulfils EVERY completion
            // still sitting in pending_completions_ with an
            // Error{"session delivery stopped"} and pops it, rather than
            // leaving any of them to either break their promise on this
            // object's eventual destruction (an ordinary std::future_error
            // the existing call sites already translate, per
            // pending_completions_'s own header comment above) or, worse,
            // sit forever unfulfilled while something else (a caller's own
            // shared_ptr<Session>) keeps this object alive well past that
            // point -- exactly the self-referential hang that is closed at
            // the REGISTRY
            // layer (every caller still holding AgentSessionRegistry::
            // mutex_ around send_and_wake()). Idempotent: called from
            // multiple exit paths on the same stop, an already-empty
            // pending_completions_ is simply a no-op loop.
            void fail_pending_locked(const Error& error = Error{.code = 0, .message = "session delivery stopped"});

            Storage::WriteQueue* write_queue_ = nullptr;
            std::string queue_name_;
            std::shared_ptr<AgentProcess> process_;
            // Never null for a started instance; the SAME
            // object as the owning Session's `harness`.
            std::shared_ptr<SessionHarness> harness_;

            std::mutex m_;
            std::condition_variable_any cv_;
            bool pending_ = false;
            // Set (under m_) only by run_protocol() on a
            // transport/protocol failure; send_and_wake() then fails fast.
            std::optional<Error> worker_failure_;

            // worker-thread-only state of the delivery-outcome
            // opt-in (never touched by a caller thread, so no lock).
            // `delivery_generation_` is fresh for every worker/process pair
            // (DeliveryAttemptStore's ownership fence), set in the
            // constructor before the worker starts.
            std::string delivery_generation_;
            std::chrono::milliseconds acknowledgement_timeout_ = std::chrono::seconds(30);
            struct PendingDelivery
            {
                std::string message_id;
                std::string request_id;
                std::chrono::steady_clock::time_point deadline;
                // This turn's context; its served marks are
                // written when this attempt is accepted, and only then.
                std::optional<MemoryContext> memory;
            };
            std::optional<PendingDelivery> active_delivery_;
            // Worker thread only: run_protocol()'s
            // `fail` ran (read by end_session_after_protocol_failure()).
            bool protocol_failed_ = false;

            // persist_launch_facts() state, worker
            // thread only (no lock). `outcome` is shared with the one posted
            // job: 0 in flight, 1 a row matched, 2 no row yet, 3 write error.
            std::string persist_session_id_;
            struct LaunchFactsPersist
            {
                bool done = false;
                bool stale_cleared = false; // the previous process's version was cleared (posted once)
                std::shared_ptr<std::atomic<int>> outcome;
                std::optional<std::chrono::steady_clock::time_point> first_attempt;
                std::chrono::steady_clock::time_point next_attempt{};
            };
            LaunchFactsPersist launch_facts_persist_;
            // How long the by-id write may keep retrying for a row that is not
            // there yet (a test shortens it; production keeps 30 s).
            std::chrono::milliseconds launch_facts_window_ = std::chrono::seconds(30);

            // Set once in the constructor; the cache is worker
            // thread only (no lock), bounded FIFO of (row id, context).
            MemoryContextProvider memory_context_;
            std::deque<std::pair<std::string, MemoryContext>> memory_context_cache_;

            // The receipt opt-in. LOCK ORDER:
            // protocol_dispatch_mutex_ -> m_; protocol_dispatch_mutex_ ->
            // FollowUpQueue::mutex_ (route_message's enqueue); both of those
            // -> the adapter's leaf lock. Taken by the run_protocol() worker
            // for each loop iteration (released for the bounded cv wait)
            // and by every owner operation; held across WriteQueue `.get()`
            // calls and the worker's deadline-bounded write_input. Never
            // taken under AgentSessionRegistry::mutex_, never on the process
            // reader thread or the WriteQueue writer thread, never by a
            // Claude (or non-publishing) session. tool_handoffs_ is guarded
            // by it; the pointer itself is set once in the constructor (a
            // pointer read needs no lock).
            std::mutex protocol_dispatch_mutex_;
            std::atomic<int> protocol_dispatch_acquisitions_{0};
            std::unique_ptr<ToolResultHandoffs> tool_handoffs_;

            // FIFO of completion slots for in-flight send_and_wake() calls
            // -- see that method's own header comment above for why plain
            // FIFO order (not id-keyed) is safe here. Guarded by `m_`, same
            // as `pending_`. A slot left unfulfilled when this object is
            // destroyed (stop()'d while still on cv_.wait(), never having
            // reached the corresponding drain_once()) breaks its own
            // promise on destruction (std::promise's ordinary contract) --
            // the caller's `.get()` sees `std::future_error` for that, not
            // a hang; AgentSessionRegistry.cpp's own call sites catch that
            // specific case and translate it to an ordinary Error, same
            // "never let this class's ordinary std::expected-returning
            // contract leak an exception" discipline as everywhere else in
            // this file.
            //
            // Each slot carries the mailbox row id it belongs to
            // (see send_and_wake()'s comment). Kept in registration order
            // (a deque, linear find -- at most a handful in flight) so a
            // claim error still fails the OLDEST waiting caller, exactly the
            // earlier Claude behaviour.
            std::deque<std::pair<std::string, std::promise<std::expected<void, Error>>>> pending_completions_;

            // Serialises stop()'s close_input()+join() so an
            // erase() and AgentSessionRegistry::stop_deliveries() overlapping
            // on the same session never join worker_ twice. Leaf: taken with
            // no SessionDelivery lock held (erase() holds the registry
            // mutex_ around it); never taken by the worker thread.
            std::mutex stop_join_mutex_;

            std::jthread worker_;
        };

        struct Session
        {
            // In-memory FollowUpQueue (this registry's original, unchanged
            // behavior) — used when write_queue_ is nullptr. `explicit` so
            // overload resolution can't silently prefer this one over the
            // 3-arg constructor below for a call that meant to pass a
            // WriteQueue&.
            //
            // `harness_in` is the ONE protocol
            // adapter this Session's process, FollowUpQueue and
            // SessionDelivery share (start()/restart() always pass a fresh,
            // non-null one). Thread/lock map, for reviewers:
            //   * process reader thread -> harness->observe_control_output
            //     (only when it was spawned with it as control_harness: an
            //     injected adapter with the interrupt flag, or a pumping
            //     one; the default Claude process keeps its own spawn-built
            //     interrupt adapter), no registry/queue lock held;
            //   * transcript-drain thread -> drain_follow_ups ->
            //     follow_ups.note_output -> harness->observe_output under
            //     FollowUpQueue::mutex_ only (leaf), then encode_message +
            //     write_input with NO lock held;
            //   * SessionDelivery worker -> encode_message / delivery_ready
            //     / pump_protocol with no lock held (m_ only around slot
            //     bookkeeping);
            //   * caller threads -> store_message with no lock held.
            // AgentSessionRegistry::mutex_ is never held across an adapter
            // call except ready_on_start() inside this constructor.
            Session(std::shared_ptr<AgentProcess> process_in, std::shared_ptr<SessionHarness> harness_in)
                : process(std::move(process_in)), harness(std::move(harness_in)), follow_ups(harness), delivery()
            {
            }

            // Durable (mailbox-backed) FollowUpQueue — used when
            // write_queue_ is real. `follow_ups(write_queue, session_id)`
            // is direct in-place construction (FollowUpQueue's own second
            // constructor, FollowUpQueue.hpp) — never a temporary
            // FollowUpQueue that would then need moving into place. `delivery`
            // is built the same way, from the SAME `process` this
            // constructor just finished move-constructing above it (member
            // declaration order: `process` before `delivery`, so it's
            // already fully formed by the time `delivery`'s own initializer
            // runs) -- a second pinned owner of the same AgentProcess, same
            // pin-then-unlock reasoning `find()` already relies on. `session_id +
            // ":delivery"` — NOT the bare `session_id` `follow_ups` uses —
            // see SessionDelivery's own header comment above for why these
            // two must never share a mailbox queue name.
            // `memory_context` is the registry's provider at the
            // moment this incarnation is built (see set_memory_context_provider).
            Session(std::shared_ptr<AgentProcess> process_in, std::shared_ptr<SessionHarness> harness_in,
                Storage::WriteQueue& write_queue, const std::string& session_id, MemoryContextProvider memory_context = {})
                : process(std::move(process_in)), harness(std::move(harness_in)), follow_ups(write_queue, session_id, harness),
                  delivery(write_queue, session_id + ":delivery", process, harness, std::chrono::seconds(30) /* the default */, session_id,
                      std::chrono::seconds(30) /* the default */, std::move(memory_context))
            {
            }

            // Declaration order is load-bearing: `harness` is built before
            // the two members that copy it, and `delivery` is destroyed
            // first (its stop() closes stdin and joins its worker before
            // the adapter or the process could go away).
            std::shared_ptr<AgentProcess> process;
            std::shared_ptr<SessionHarness> harness;
            FollowUpQueue follow_ups;
            SessionDelivery delivery;
            // Set by note_stop_requested(), read by
            // stop_was_requested(); guarded by mutex_. Per incarnation: a
            // restart() builds a fresh Session, so it never carries over.
            bool stop_requested = false;
        };

        // Every `mutex_` acquisition in this class goes through this ONE
        // helper instead of a bare `std::lock_guard<std::mutex>
        // lock(mutex_)` at each call site, so the rule this class's own
        // top-of-file comment states in prose ("never call a Session's
        // FollowUpQueue/SessionDelivery while holding mutex_ for longer
        // than a plain map lookup", which in particular means mutex_ must
        // never be taken AT ALL from the WriteQueue writer thread — a
        // writer job that did so, and blocked, would be the writer-thread
        // half of the exact AB-BA cycle the hang dump
        // hang-20260921T135431Z.dmp caught) is enforced
        // mechanically, at every acquisition, rather than trusted to every
        // future author's own memory of a comment. `write_queue_` may be
        // nullptr (a default-constructed, test-only registry) —
        // nothing to compare the calling thread against, so nothing to
        // assert in that mode. Returns a `std::lock_guard<std::mutex>` by
        // value: C++17's mandatory copy elision for a prvalue return
        // (`return std::lock_guard<std::mutex>(mutex_);`, this method's
        // own .cpp body) means this compiles and works even though
        // `std::lock_guard` has no copy/move constructor to call — the
        // object is constructed directly in the caller's own `auto lock =
        // ...;` storage, zero overhead versus writing `lock_guard<...>
        // lock(mutex_)` inline. Throws (never aborts — catchable, testable,
        // same posture as WriteQueue::assert_not_reentrant()) if the
        // calling thread IS the writer thread; unconditional in every
        // build, not just test/Debug — the check itself is one
        // std::thread::id compare (Storage::WriteQueue::is_writer_thread()),
        // negligible next to the mutex acquisition it guards, so there is
        // no real performance case for compiling it out of a build that
        // ships.
        [[nodiscard]] std::lock_guard<std::mutex> lock_sessions_mutex();

        // The ONE writer of a
        // FollowUpQueue flush (drain_follow_ups' former loop, unchanged):
        // a delivery-tracking adapter hands each body to its SessionDelivery
        // worker, every other one writes it raw; a failure puts the rest
        // back at the front. Returns how many were written/handed. Called
        // with NO lock held (WriteQueue .get()s and stdin writes inside).
        std::size_t write_follow_up_flush(
            const std::string& session_id, const std::shared_ptr<Session>& session, std::vector<std::string> to_flush);

        // FollowUpQueue::take_due_backlog() +
        // write_follow_up_flush(): delivers, oldest first, the rows an
        // adopt or a never-overtake enqueue() left due. No I/O when nothing
        // is due. `reason` names the trigger in the server.log line written
        // when rows were taken. No lock held by the caller.
        std::size_t flush_due_backlog(const std::string& session_id, const std::shared_ptr<Session>& session, std::string_view reason);

        // Drops one registration from tool_wait_windows_
        // (below); takes mutex_ itself, so the caller must not hold it.
        void forget_tool_wait_window(const std::string& session_id, std::string_view handle);

        std::mutex mutex_;
        // Was
        // `unordered_map<string, Session>` (Session held BY VALUE in the
        // map node). Changed to `shared_ptr<Session>` so any method can
        // copy a session's shared_ptr out under mutex_, release mutex_,
        // and only then call into that session's FollowUpQueue/
        // SessionDelivery (both mailbox-backed, each ultimately a
        // write_queue.submit(...).get()) — see this class's own top-of-
        // file comment for why that matters, and find()'s own comment
        // for the identical "shared_ptr pins the object past an unlocked
        // interval" reasoning this generalizes from `process` alone to the
        // whole Session. Does NOT reintroduce the piecewise-construction
        // problem Session's own two-constructor comment above documents:
        // every insertion below builds the Session on the heap directly
        // via `std::make_shared<Session>(...)` (Session's own constructor
        // runs exactly once, exactly as before), then moves the resulting
        // shared_ptr — trivially movable, unlike Session itself — into the
        // map; try_emplace()'s piecewise forwarding never touches
        // Session's own constructor arguments at all anymore.
        std::unordered_map<std::string, std::shared_ptr<Session>> sessions_;

        // Not owned; see this class's own constructor comment
        // above for the lifetime this relies on. nullptr = every Session's
        // FollowUpQueue stays plain in-memory (this registry's original,
        // unchanged behavior).
        Storage::WriteQueue* write_queue_ = nullptr;

        // Set once by stop_deliveries() in the
        // locked section that pins sessions_; start()/restart() read it
        // under mutex_ before spawning and again at insertion. Guarded by
        // mutex_.
        bool deliveries_stopped_ = false;

        // See set_memory_context_provider(). Guarded by
        // mutex_ (copied out at Session construction).
        MemoryContextProvider memory_context_provider_;

        // See set_spawn_env_provider(). Guarded by mutex_ (copied out before use).
        SpawnEnvProvider spawn_env_provider_;
        [[nodiscard]] std::vector<std::pair<std::string, std::string>> spawn_env_for(
            const std::string& session_id, const std::filesystem::path& working_dir);

        // Backing store for enter_wait/exit_wait/
        // wait_status/take_wait_messages above, and queue_message()'s own
        // interrupt-and-send check. Deliberately a SEPARATE map from
        // `sessions_` (keyed the same, but independent lifetime): a wait
        // window is a property of "a host-side wait() call is currently
        // running for this id," which this SAME process may or may not
        // also be the spawner/owner of (sessions_ membership) — the
        // daemon's own registry, for a NESTED session's own wait call
        // proxied over HTTP (RegistryProxyClient.hpp's own new proxy_
        // enter_wait/exit_wait/take_wait_messages), gets its `waiting_`
        // entries populated by that proxy channel while `sessions_` was
        // already populated earlier by the ORIGINAL proxied start() call —
        // two different moments, two different writers, no reason to
        // entangle their storage. Guarded by the SAME mutex_ as
        // `sessions_` (not a second mutex): every operation here is a
        // quick map lookup/deque push-or-swap, never worth a second lock's
        // own contention/ordering risk for this little work.
        struct WaitState
        {
            std::chrono::system_clock::time_point started_at;
            std::chrono::system_clock::time_point deadline;
            // Element type widened
            // from plain std::string to WaitMessage (text + attachments
            // summary) so an image-bearing entry can carry structured
            // attachment metadata alongside the pointer sentence. Every
            // existing consumer of the PUBLIC take_wait_messages()/
            // exit_wait() methods still sees plain strings (they extract
            // `.text`) — this widening is invisible outside this class
            // except through the new take_wait_messages_detailed().
            std::deque<WaitMessage> pending_messages;
            // The last enter_wait/take_wait_messages*
            // call for this window (wait_clock_now_locked()), the
            // "unpolled" half of queue_message()'s dead-window check.
            std::chrono::steady_clock::time_point last_poll_at{};
        };
        std::unordered_map<std::string, WaitState> waiting_;

        // set_wait_clock_for_test()'s function; empty =
        // steady_clock::now(). Guarded by mutex_.
        WaitClock wait_clock_;
        // set_wait_attachments_root()'s value; guarded by
        // mutex_ (copied out under it, used with no lock held).
        std::filesystem::path wait_attachments_root_;
        // Caller holds mutex_: wait_attachments_root_, or the resolved default.
        [[nodiscard]] std::filesystem::path wait_attachments_root_locked() const;
        // Caller must already hold mutex_.
        [[nodiscard]] std::chrono::steady_clock::time_point wait_clock_now_locked() const;

        // The board's view of open Codex
        // receipt waits: session_id -> registration handle -> its window
        // (system_clock, like waiting_). Recorded by a successful
        // open_tool_wait(), dropped by close_tool_wait() (always, even for
        // an erased session) and by a successful prepare_tool_result() (the
        // registration is consumed). wait_status() falls back to it when no
        // ordinary window is open. Guarded by mutex_ (plain map ops only --
        // never a SessionDelivery call under it). Display state only:
        // routing still goes through SessionDelivery's own registrations.
        // Invariant under mutex_: every key here is
        // a key of sessions_, and its records belong to the Session mapped
        // there now. erase() and restart() drop the id's records in the same
        // locked section that drops/replaces the Session (a nested waiter
        // that dies mid-wait never sends its close), and open_tool_wait()
        // records only while its pinned Session is still the mapped one.
        std::unordered_map<std::string, std::unordered_map<std::string, WaitStatus>> tool_wait_windows_;

        // Backing store for record_interrupt()/
        // last_interrupt(). Guarded by mutex_ (quick map ops only).
        std::unordered_map<std::string, InterruptRecord> last_interrupts_;

        // wait_for_exit's own header
        // comment above documents "erased ... nothing left to report a code
        // for" as the honest answer once a session is gone. That was
        // written with a DIFFERENT caller's erase() in mind — but this
        // registry's OWN background reap pass (Tools::drain_and_reap_
        // sessions, driven by Server::run_transcript_drain on its own
        // independent timer) polls the exact same status() a wait_for_exit
        // poll does, and erase()s the instant it sees Exited. Whichever of
        // the two independent pollers gets there first wins; when the reap
        // pass wins, wait_for_exit's very next iteration finds the session
        // already gone and would return nullopt even
        // though the process HAD, in fact, already exited moments earlier
        // (and a caller-held raw
        // AgentProcess* guard could then try to use the now-destroyed process
        // again). erase() (below) stashes the exit code here for any
        // session it erases that was ALREADY confirmed Exited — never for
        // a still-Running session a force-delete site erases directly,
        // which has no real exit code to report — so wait_for_exit's own
        // "not found" branch can recover the true answer instead of
        // guessing "gone, no idea". Bounded FIFO eviction (not unbounded):
        // same "scaffolding, not durable state" reasoning this whole
        // class's header comment already gives for staying in-memory-only.
        // A session_id is never reused, so a stale hit here is never
        // WRONG, only eventually evicted once more sessions than the cap
        // have exited since.
        static constexpr std::size_t kRecentExitCacheCap = 64;
        std::unordered_map<std::string, int> recently_exited_codes_;
        std::deque<std::string> recently_exited_order_;

        // Caller must already hold mutex_.
        void remember_exit_code(const std::string& session_id, int exit_code);

        // See note_natural_exit()/
        // take_orphaned_wait_messages(). Both guarded by mutex_, both
        // in-memory scaffolding only (a daemon restart forgets them; its
        // startup reconcile closes 'running' rows anyway).
        std::vector<std::string> natural_exits_;
        static constexpr std::size_t kMaxOrphanedWaitMessages = 64; // per session id
        std::unordered_map<std::string, std::vector<std::string>> orphaned_wait_messages_;
        std::deque<std::string> orphaned_wait_order_; // FIFO eviction, kRecentExitCacheCap ids
        // Caller must already hold mutex_: moves waiting_[session_id]'s pending
        // texts into orphaned_wait_messages_ and drops the window. Returns how
        // many texts it moved, nullopt when no window was open (for the
        // caller's log line, written after mutex_ is released).
        std::optional<std::size_t> drop_wait_window_locked(const std::string& session_id);

        // queue_message()'s ordinary path (no live wait
        // window): the Codex receipt route, or FollowUpQueue::enqueue() then
        // an immediate write when the session was idle. `text` already
        // carries any thread header. Takes mutex_ only for the session pin
        // and around send_and_wake(), exactly as queue_message() always
        // did; never called with mutex_ held. Says which branch it took,
        // for queue_message()'s one log line.
        // WriteNowPending ((B)): a tracking (Codex) write-now
        // row that was not accepted within tracked_delivery_wait_bound().
        enum class OrdinaryDelivery
        {
            WriteNow,
            WriteNowPending,
            Buffered,
            ToolWait,
        };
        // tracked_delivery_wait_bound()'s value, ms.
        std::atomic<std::int64_t> tracked_delivery_wait_bound_ms_{kTrackedDeliveryWaitBound.count()};
        [[nodiscard]] std::expected<OrdinaryDelivery, Error> deliver_ordinary(const std::string& session_id, const std::string& text,
            const std::vector<UserImageAttachment>& images, const MessageOrigin& origin);
    };

    // THE adapter factory
    // every launch/resume/respawn path uses to turn the session's NORMALIZED
    // harness key (Orchestrator::resolve_harness / resolve_resume_harness)
    // into the `session_harness` start()/restart() take:
    //   * claude_code (and the legacy "claude-code"/empty spellings) ->
    //     nullptr, i.e. start()/restart()'s default Claude path with the
    //     existing spawn arguments, byte for byte;
    //   * codex -> a fresh CodexSessionHarness over `codex_options` (cwd and
    //     client_version required -- the caller resolved them); an Error
    //     when they are missing, never a Claude spawn under a codex row;
    //   * anything else -> an Error.
    // Pure: no I/O, no registry state. Never shared across sessions.
    //
    // `codex_tool_receipts` is the instance setting
    // Storage::InstanceHarnessSettings::codex_tool_receipts, READ BY THE
    // CALLER (every production launch/resume/respawn site) and passed in.
    // True binds the Codex adapter's tool-result receipt observer to
    // kKaarneMcpServerName -- the same key the per-session `-c` overrides
    // and the file route write -- so orchestrator(wait)/build waits publish
    // receipt-tracked handoffs. False (the default, and the setting's
    // default) is the receipt-less adapter: ordinary wait window. Ignored
    // for claude_code.
    [[nodiscard]] std::expected<std::shared_ptr<SessionHarness>, Error> make_session_harness(std::string_view harness_key,
        std::optional<CodexThreadOptions> codex_options = std::nullopt, bool codex_tool_receipts = false);

    // Test seam — same "atomic counter,
    // reset/read pair, free functions rather than members" convention as
    // Mcp/AgentSessionToolCall.hpp's own add_tool_call_fields_call_count_
    // for_test: lets a test assert a list-route call reads this registry's
    // live-session state via snapshot_live_sessions() exactly ONCE per
    // call, not once per row (the find()+needs_input() per-row shape it
    // replaced). Process-wide, incremented inside
    // snapshot_live_sessions() itself (AgentSessionRegistry.cpp) regardless
    // of which registry instance it's called on — same "one counter, not
    // one per instance" shape the tool-call seam already established,
    // since tests only ever care "how many times did the code path run,"
    // not "on which object."
    void reset_snapshot_live_sessions_call_count_for_test();
    [[nodiscard]] int snapshot_live_sessions_call_count_for_test();

    // ------------------------------------------------------------------
    // STARTUP RESUME. The daemon owns every agent's
    // stdio pipes, so any daemon end kills the fleet. At the next daemon
    // start, Server::create's startup reconcile flips each local 'running'
    // row whose process is gone (pid dead, or pid alive with a different
    // start time = pid reuse; Storage::reconcile_runner_sessions) to
    // 'exited'. Every flipped row classify_startup_resume() answers Resume
    // for is then respawned under the SAME session row by the EXACT code of
    // POST /api/agent-sessions/:id/resume (Server::run_startup_resumes; the
    // harness resume path, e.g. `claude --resume <external_session_id>`,
    // same working dir / env / permission mode / harness). The in-flight
    // turn is lost by design; the conversation is not. Pure helpers here --
    // no I/O, no registry state -- so the policy is testable alone.

    // The storm bound: at most this many resumes per second. Each resume
    // starts no sooner than 1000 / kStartupResumesPerSecond ms after the
    // previous one FINISHED, so the spawns themselves are spaced too.
    inline constexpr int kStartupResumesPerSecond = 2;

    enum class StartupResumeDecision
    {
        Resume,              // respawn it with the harness resume path
        Disabled,            // config resume_agents_at_startup = false
        NoExternalSessionId, // nothing to resume (died before its init event)
        HarnessHasNoResume,  // the saved harness lacks the "resume" capability
    };

    // `enabled` = Orchestrator::resolve_resume_agents_at_startup().value;
    // `harness` = the row's saved harness (empty / legacy "claude-code" =
    // claude_code, exactly as the resume route reads it).
    [[nodiscard]] StartupResumeDecision classify_startup_resume(
        bool enabled, std::string_view harness, std::string_view external_session_id);
    [[nodiscard]] std::string_view startup_resume_decision_name(StartupResumeDecision decision);

    // The one note a resumed row gets (transcript + server.log), exactly
    // "resumed at startup-reconcile after daemon restart (old pid N gone)";
    // N = "unknown" when no os_pid was ever recorded.
    [[nodiscard]] std::string startup_resume_note(std::optional<std::int64_t> old_pid);

    struct StartupResumeCandidate
    {
        std::string session_id;
        std::optional<std::int64_t> old_pid; // agent_session.os_pid at reconcile time
    };

    // The paced driver. Waits one interval, then for each candidate in
    // order: resume_one(candidate), then waits one interval (1000 /
    // per_second ms, per_second < 1 counts as 1) measured from when
    // resume_one RETURNED. `sleep_for` returns false when a stop was
    // requested -- the driver then returns at once (candidates not reached
    // are left alone). `now` is injectable so a test runs it on fake time.
    // Returns how many resume_one calls were made.
    using StartupResumeSleep = std::function<bool(std::chrono::milliseconds)>;
    using StartupResumeTimePoint = std::chrono::steady_clock::time_point;
    int run_paced_startup_resumes(const std::vector<StartupResumeCandidate>& candidates, int per_second,
        const StartupResumeSleep& sleep_for, const std::function<void(const StartupResumeCandidate&)>& resume_one,
        const std::function<StartupResumeTimePoint()>& now = [] { return std::chrono::steady_clock::now(); });

    // ------------------------------------------------------------------
    // STARTUP ADOPT, the decision half (the I/O half is Server::create's adopt pass, which runs for every local
    // 'running' row with host_pid set BEFORE reconcile_runner_sessions and the terminate_recorded_session_
    // processes loop). Pure: no I/O, no registry state.
    enum class StartupAdoptDecision
    {
        Adopt,             // our host answered WELCOME: the row stays 'running' under its id, the spool replays
        HostDead,          // (host_pid, host_start_time) is not alive: ingest the spool tail, delete the
                           // spool, then resume exactly as for a stdio row
        ForeignHost,       // alive but not provably ours (token refused, unreachable, refused for another reason):
                           // left alone -- no spool read/delete, no retry; the row falls to today's reconcile (a
                           // live child pid keeps it 'running', so a resume never twins a live conversation)
        RetryAttached,     // REFUSED(2) and the attached client's pid is dead: retry HELLO once after 2 s
        AttachedElsewhere, // REFUSED(2) and still attached (a live other daemon): leave it 'running', never
                           // resume it, surface it on /api/status
    };
    // `host_identity_matches` = Platform::start_token(host_pid) == host_start_time (when false `hello` is ignored);
    // `attached_pid_alive` / `retried` only matter for RefusedAttached.
    [[nodiscard]] StartupAdoptDecision classify_startup_adopt(
        bool host_identity_matches, AgentHostHello hello, bool attached_pid_alive, bool retried);
    [[nodiscard]] std::string_view startup_adopt_decision_name(StartupAdoptDecision decision);
    // The one note an adopted row gets in its transcript (server.log carries "adopted agent host session=...").
    [[nodiscard]] std::string startup_adopt_note(long long host_pid, long long child_pid, std::uint64_t replay_bytes);
} // namespace kaarne::Orchestrator
