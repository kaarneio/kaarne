// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include "kaarne/Embedding/Provider.hpp"
#include "kaarne/Indexing/DirectoryIndexJob.hpp"
#include "kaarne/Storage/Database.hpp"
#include "kaarne/Storage/DeferredServedMarks.hpp"
#include "kaarne/Storage/LockTrace.hpp"
#include "kaarne/Storage/WriteQueue.hpp"
#include "kaarne/Tasks/TaskRegistry.hpp"

#include <chrono>
#include <ctime>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

// Same forward-declare-only reasoning as DirectoryIndexJob.hpp/Server.hpp —
// never defined in a TU that doesn't explicitly include the real header.
namespace Threadix
{
    class Threadpool;
} // namespace Threadix

namespace kaarne::Orchestrator
{
    class AgentSessionRegistry;
} // namespace kaarne::Orchestrator

namespace kaarne::Storage
{
    class SnapshotReader;
} // namespace kaarne::Storage

namespace kaarne::Mcp::Tools::Debug
{
    class OverrideStore; // Tools/ToolsDebug.hpp -- defined only when KAARNE_ENABLE_DEBUG_TOOLS
} // namespace kaarne::Mcp::Tools::Debug

namespace kaarne::Mcp
{
    // The outcome of embedding ONE search query. Exactly one of
    // `vector` / `unavailable_reason` is meaningful: a vector (with the
    // model it belongs to) on success, or the human-readable reason the
    // search must answer lexically ("semantic unavailable: ...") on failure.
    struct QueryEmbedResult
    {
        std::optional<std::vector<float>> vector;
        std::string model;
        std::string unavailable_reason;
    };

    inline constexpr std::string_view kSemanticUnavailablePrefix = "semantic unavailable: ";

    // The plain, untimed query embed: one provider.embed() call, its error
    // turned into an unavailable_reason rather than a failure.
    [[nodiscard]] inline QueryEmbedResult embed_query_direct(const Embedding::Provider& provider, std::string_view text)
    {
        QueryEmbedResult result;
        const std::string_view texts[] = {text};
        auto embedded = provider.embed(texts);
        if (!embedded)
        {
            result.unavailable_reason = std::string(kSemanticUnavailablePrefix) + embedded.error().message;
            return result;
        }
        if (embedded->empty() || embedded->front().empty())
        {
            result.unavailable_reason = std::string(kSemanticUnavailablePrefix) + "the provider returned no vector for the query";
            return result;
        }
        result.vector = std::move(embedded->front());
        result.model = std::string(provider.model());
        return result;
    }

    // Hands Storage::search a query vector that was already
    // computed OUTSIDE dispatch_mutex_ (no network call under the lock),
    // through the unchanged `const Provider*` parameter: Storage::search
    // embeds exactly one text (the query) once, and this answers with the
    // stored vector without any I/O. Never handed to anything but that one
    // search call.
    class PrecomputedQueryProvider final : public Embedding::Provider
    {
    public:
        PrecomputedQueryProvider(std::vector<float> vector, std::string model) : vector_(std::move(vector)), model_(std::move(model)) {}

        [[nodiscard]] std::expected<std::vector<std::vector<float>>, kaarne::Error> embed(std::span<const std::string_view> texts) const override
        {
            return std::vector<std::vector<float>>(texts.size(), vector_);
        }
        [[nodiscard]] std::string_view model() const override { return model_; }
        [[nodiscard]] std::size_t dimensions() const override { return vector_.size(); }

    private:
        std::vector<float> vector_;
        std::string model_;
    };

    // Holder binding: which mutex the ScopedMutexHoldTimer
    // currently alive on THIS thread holds, and the holder slot it
    // publishes into (Server::dispatch_holder_; nullptr when the timer has
    // none). Set by Server::ScopedMutexHoldTimer's constructor once the
    // mutex is taken, restored to the previous value by its destructor —
    // the same save/restore discipline as Storage::thread_dispatch_label
    // and ScopedMutexHoldTimer::t_current_excluded_ms.
    // Read only by UnlockForSlowIo below, on the same
    // thread, strictly inside that timer's lifetime. Per-thread, so it can
    // only ever name a mutex this thread itself acquired. Both pointees are
    // owned by the timer's caller and outlive every read.
    struct DispatchHolderBinding
    {
        const std::mutex* mutex = nullptr;
        Storage::ActivityMarker* slot = nullptr;
    };

    namespace detail
    {
        inline thread_local DispatchHolderBinding t_dispatch_holder_binding{};
    } // namespace detail

    [[nodiscard]] inline DispatchHolderBinding thread_dispatch_holder() noexcept
    {
        return detail::t_dispatch_holder_binding;
    }

    inline void set_thread_dispatch_holder(DispatchHolderBinding binding) noexcept
    {
        detail::t_dispatch_holder_binding = binding;
    }

    // Pairs with
    // ToolDeps::dispatch_mutex_held_by_caller/note_dispatch_unlocked_ms
    // below (see dispatch_mutex_held_by_caller's own comment for why
    // that field, not db_mutex, is the right thing to construct this
    // with). THE pattern this whole task follows: a handler
    // that's about to do slow I/O with nothing to do with db_ (waiting
    // on a human to click Allow/Deny, a process exit, a git subprocess,
    // an HTTP probe, ...) constructs one of these around JUST that I/O —
    // never around any db_ read/write on either side of it, which must
    // stay under the lock — to release dispatch_mutex_ for the I/O's own
    // duration and report how long it was gone to
    // note_dispatch_unlocked_ms, so the enclosing Server::dispatch's own
    // ScopedMutexHoldTimer (Server.hpp) reports actual HELD time, not
    // wall-clock time that happened to include an interval nobody was
    // blocked on. Constructing this with a null mutex (a direct-handler
    // test — dispatch_mutex_held_by_caller defaults to nullptr for
    // exactly this reason) is a deliberate no-op: nothing to unlock,
    // nothing to report, the handler runs exactly as it always did in
    // that harness. NOT reentrant/nestable — a handler must never
    // construct two of these at once on the same mutex (double-unlock is
    // undefined behavior on a non-recursive std::mutex); every call site
    // uses exactly one at a time.
    // `holder_slot` is the SAME Storage::ActivityMarker the
    // enclosing Server::ScopedMutexHoldTimer publishes into
    // (Server::dispatch_holder_) — optional, nullptr-safe, same "no slot
    // to publish into" reasoning db_mutex/holder_slot both already follow
    // for a direct-handler test. Without that, unlocking `db_mutex_` for
    // the I/O's duration left the slot saying "held" the whole time (the
    // slot is Server-owned, keyed on the real dispatch_mutex_, and nothing
    // here ever touched it) — a legitimate multi-minute slow-I/O window
    // (a proxied `orchestrator stop`'s HTTP round-trip, `reap_one_
    // worktree`'s git calls, ...) then reads to the hang watchdog exactly
    // like a genuine stuck hold: a false `dispatch_mutex STILL-HELD` line
    // plus a spurious minidump. Fix: end() the marker (after snapshotting
    // its current label — the ONLY way this class can learn it, since
    // callers never pass one in) the instant the mutex is actually
    // released, and begin() it again with that same label the instant the
    // mutex is actually reacquired — mirroring ScopedMutexHoldTimer's own
    // acquire/release-time publish exactly, just run in the opposite
    // direction. A watchdog sample landing inside the unlocked window now
    // sees an empty slot (nobody holds dispatch_mutex_ right now, which is
    // simply true) instead of a false positive.
    //
    // The unlocked window is ALSO a
    // slow-io span in Storage::slow_io_spans() (LockTrace.hpp), opened
    // right before the unlock and closed right after the relock, so the
    // hang watchdog's fourth category ("slow-io STILL-RUNNING") can see a
    // thread wedged in here — which dispatch_holder_ above, by design,
    // cannot (it is EMPTY for exactly this window). Named after the
    // enclosing ScopedMutexHoldTimer's label on this thread
    // (Storage::thread_dispatch_label) and `site`, the constructing call
    // site's own file:line (defaulted, so no existing call site changes).
    // No span for a null db_mutex, same "deliberate no-op" as everything
    // else here. expect_up_to() declares a deliberately long window (a
    // build wait up to its own timeout) so the watchdog judges it against
    // that budget instead of alarming on routine work.
    //
    // About 200 call sites pass only (mutex,
    // note) — no holder_slot — so their unlocked window used to leave the
    // enclosing timer's dispatch_holder_ entry in place: a false
    // `dispatch_mutex STILL-HELD` line plus a spurious minidump for a mutex
    // that was actually free. A null `holder_slot` now falls back to the
    // thread-local binding above (thread_dispatch_holder()), which
    // Server::ScopedMutexHoldTimer publishes for its whole lifetime — but
    // ONLY when that binding's mutex IS `db_mutex` (the mutex being
    // released is the one the binding's timer holds). The slot is resolved
    // once, here, and the destructor uses that captured pointer — never a
    // re-read, so a timer nested inside the unlocked window (which pushes
    // and pops its own binding) cannot redirect the relock's re-publish.
    // Either way (explicit or bound) the slot is ended only if it currently
    // names THIS thread, and re-begun only if it was ended here: end/begin
    // stay strictly paired and another thread's entry is never touched.
    // The snapshot and span registration (the only steps that can throw)
    // run before end()/unlock(), so a throwing constructor leaves both the
    // slot and the mutex exactly as it found them. No change to when the
    // mutex itself is released or re-taken.
    class UnlockForSlowIo
    {
    public:
        UnlockForSlowIo(
            std::mutex* db_mutex, std::function<void(std::chrono::milliseconds)> note,
            Storage::ActivityMarker* holder_slot = nullptr, Storage::CallSiteLabel site = {})
            : db_mutex_(db_mutex), note_(std::move(note)), started_(std::chrono::steady_clock::now()),
              holder_slot_(holder_slot)
        {
            if (db_mutex_ != nullptr)
            {
                if (holder_slot_ == nullptr)
                {
                    const DispatchHolderBinding bound = thread_dispatch_holder();
                    if (bound.mutex == db_mutex_)
                    {
                        holder_slot_ = bound.slot;
                    }
                }
                if (holder_slot_ != nullptr)
                {
                    if (const auto info = holder_slot_->snapshot(); info.has_value() && info->tid == std::this_thread::get_id())
                    {
                        held_label_ = info->label;
                    }
                }
                const std::string* dispatch_label = Storage::thread_dispatch_label();
                std::string span_label = dispatch_label != nullptr ? *dispatch_label
                    : held_label_.has_value()                      ? *held_label_
                                                                   : std::string("unlocked dispatch");
                span_id_ = Storage::slow_io_spans().begin(std::move(span_label), site.value(), std::chrono::milliseconds{0});
                if (held_label_.has_value())
                {
                    holder_slot_->end();
                }
                db_mutex_->unlock();
            }
        }
        UnlockForSlowIo(const UnlockForSlowIo&) = delete;
        UnlockForSlowIo& operator=(const UnlockForSlowIo&) = delete;

        // See this class's own comment above.
        void expect_up_to(std::chrono::milliseconds budget)
        {
            if (span_id_ != 0)
            {
                Storage::slow_io_spans().set_budget(span_id_, budget);
            }
        }

        ~UnlockForSlowIo()
        {
            if (db_mutex_ != nullptr)
            {
                // The post-I/O re-lock
                // can queue behind a convoy of other dispatch_mutex_ users,
                // and that wait is in neither the enclosing timer's waitedMs
                // (entry only) nor its heldMs (the whole unlocked span,
                // re-lock included, is "excluded"). Two steady_clock reads
                // bracket it; nothing else runs on the fast path.
                const auto relock_started = std::chrono::steady_clock::now();
                db_mutex_->lock();
                const auto relocked = std::chrono::steady_clock::now();
                Storage::slow_io_spans().end(span_id_);
                if (holder_slot_ != nullptr && held_label_.has_value())
                {
                    holder_slot_->begin(*held_label_);
                }
                if (note_)
                {
                    // Unchanged meaning: the whole unlocked span, re-lock wait
                    // included (it is NOT subtracted again anywhere).
                    note_(std::chrono::duration_cast<std::chrono::milliseconds>(relocked - started_));
                }
                log_relock_wait(std::chrono::duration_cast<std::chrono::milliseconds>(relocked - relock_started).count());
            }
        }

    private:
        // The re-lock's own wait, in the shape of the existing
        // `dispatch_mutex long-wait` line (Server::ScopedMutexHoldTimer) with
        // the label prefixed `relock ` so a reader can tell it from the entry
        // wait; waitedMs/pid/transport/route fields are the same. The env read
        // behind lock_trace_threshold_ms() is skipped unless the wait reached
        // 1 ms, so an uncontended re-lock stays at two clock reads (a
        // KAARNE_LOCK_TRACE_MS of 0 therefore logs only waits of >= 1 ms).
        // append_lock_trace_log is enqueue-only (no I/O under the mutex),
        // never throws; a bad_alloc building the line is swallowed -- a
        // destructor must not throw and this is diagnostics only.
        void log_relock_wait(long long waited_ms) const noexcept
        {
            if (waited_ms < 1 || waited_ms < Storage::lock_trace_threshold_ms())
            {
                return;
            }
            try
            {
                const std::string* dispatch_label = Storage::thread_dispatch_label();
                const std::string& label = dispatch_label != nullptr ? *dispatch_label
                    : held_label_.has_value()                        ? *held_label_
                                                                     : std::string("unlocked dispatch");
                const std::string* route_sink = Storage::thread_route_sink();
                Storage::append_lock_trace_log(
                    "dispatch_mutex long-wait label=\"relock " + label + "\" waitedMs=" + std::to_string(waited_ms) + " pid="
                    + std::to_string(Storage::current_process_id()) + " transport=" + Storage::current_transport()
                    + (route_sink != nullptr ? Storage::route_log_suffix(*route_sink) : std::string()));
            }
            catch (...)
            {
            }
        }

        std::mutex* db_mutex_;
        std::function<void(std::chrono::milliseconds)> note_;
        std::chrono::steady_clock::time_point started_;
        Storage::ActivityMarker* holder_slot_;
        std::optional<std::string> held_label_;
        std::uint64_t span_id_ = 0;
    };

    // What a tool handler needs, and nothing else: handlers become free functions taking this instead of a
    // private-member `Server&`, so each tool file is independently
    // unit-testable against an in-memory Database and knows nothing about
    // Server's own existence (background-thread bookkeeping, the ingest
    // worker, dispatch serialization — none of it). Built once per call by
    // Server::handle_tools_call from its own members; the two static
    // handlers (`ping`, `parse`) take it for a uniform `Tool::handler`
    // signature but simply ignore it.
    struct ToolDeps
    {
        Storage::Database& db;

        // Every W/RW-hybrid
        // Storage call site a tool handler makes routes through this
        // instead of calling the Storage:: free function directly against
        // `db` above — see WriteQueue.hpp's own header comment for the
        // submit()/post() shape and Server::write_queue()'s own comment
        // (Server.hpp) for why this is always safe to bind here (Server
        // has already settled at its final address by the time
        // Server::tool_deps() — the only real constructor of a ToolDeps —
        // ever runs). `db` above stays the right handle for R methods,
        // which never go through the queue.
        Storage::WriteQueue& write_queue;

        // nullptr unless an embedding provider is configured — embeddings
        // stay fully optional (Storage Layer plan, Decision E) throughout.
        // The provider can now be swapped at runtime (Settings
        // reload), so this raw pointer is only valid while
        // `provider_keepalive` (below) — the snapshot Server::tool_deps()
        // took — is alive. Code that hands it to something outliving this
        // call (a queued DirectoryIndexJob) must go through
        // spawn_background_job, which carries the keep-alive with the job.
        const Embedding::Provider* provider;

        // nullptr unless KAARNE_ENABLE_THREADING; meaningful only then.
        Threadix::Threadpool* pool;

        Tasks::TaskRegistry& tasks;

        // The one genuinely Server-owned behavior a tool handler still
        // needs: `index_directory` handing a fully-built job to the FIFO
        // directory worker (one job at a time; see DirectoryQueueState in Server.hpp). Always set for
        // real dispatch; tests that call a handler directly without a
        // Server can supply a stub that runs the job inline or drops it,
        // whichever the test needs.
        std::function<void(Indexing::DirectoryIndexJob)> spawn_background_job;

        // The db serialization mutex (Server::dispatch_mutex_) for a
        // handler to thread into the background jobs it builds
        // (job.db_mutex) — the worker takes it per file so a bulk index
        // interleaves with tool calls instead of racing them. nullptr in
        // direct-handler tests (jobs then run lock-free, which is correct:
        // those tests are single-threaded).
        std::mutex* db_mutex = nullptr;

        // Paired with dispatch_mutex_held_by_caller below
        // via UnlockForSlowIo (this header, just above): reports elapsed
        // unlocked time back to whichever Server::ScopedMutexHoldTimer
        // (Server.hpp) is currently active, so a handler that releases the
        // lock mid-call for slow I/O doesn't make that timer's own
        // long-hold diagnostic misreport wall-clock time as held time. The
        // real wiring (Server::tool_deps())
        // now forwards straight to the static Server::ScopedMutexHoldTimer::
        // note_unlocked_ms, which is thread_local-routed to that timer
        // instance's own accumulator, not a single Server-wide one — see
        // that method's own comment for why the old shared-accumulator
        // design was unsafe across threads. Defaulted to a no-op for the
        // same reason every other Server-owned callback here is — existing
        // direct-handler tests keep compiling/behaving unchanged.
        std::function<void(std::chrono::milliseconds)> note_dispatch_unlocked_ms = [](std::chrono::milliseconds) {};

        // DELIBERATELY separate from db_mutex above, not a second name for the same
        // thing: db_mutex's whole contract is "safe to LOCK
        // unconditionally" (a caller acquires it fresh — job.db_mutex's
        // own per-file lock_db(), for instance — with no assumption about
        // prior state, safe from any thread at any time). UnlockForSlowIo
        // does the OPPOSITE: it assumes the mutex is ALREADY held by the
        // CALLING thread and releases it for the I/O's duration — true
        // only when this handler is running from inside a real
        // Server::dispatch() call (which acquires dispatch_mutex_ before
        // invoking any handler and holds it for the whole synchronous
        // call), and NOT true for a direct-handler test that built
        // ToolDeps via server->tool_deps() and calls a handler's own
        // .handler(...) directly without ever going through dispatch() —
        // several existing tests do exactly that (e.g.
        // tools_permission_test.cpp's own poll/decide test). Calling
        // unlock() on a std::mutex the current thread never locked is
        // undefined behavior, so this must stay nullptr unless the
        // caller can PROVE the lock is actually held right now.
        // tool_deps() itself has no way to distinguish "called from real
        // dispatch()" from "called directly by a test" (it's the SAME
        // function either way), so it always leaves this at its nullptr
        // default; Server::handle_tools_call — the only real caller,
        // which by construction runs from inside dispatch()'s own
        // held-lock scope — sets it explicitly, right after calling
        // tool_deps().
        std::mutex* dispatch_mutex_held_by_caller = nullptr;

        // Paired with
        // dispatch_mutex_held_by_caller above, same nullptr-until-proven
        // reasoning: the Server-owned Storage::ActivityMarker
        // (Server::dispatch_holder_) a handler's own UnlockForSlowIo passes
        // through so the watchdog's holder slot gets cleared/republished
        // around a handler-initiated unlocked window (see UnlockForSlowIo's
        // own header comment, just above, for the false-STILL-HELD bug this
        // closes). Set by Server::handle_tools_call right next to
        // dispatch_mutex_held_by_caller; stays nullptr for a direct-handler
        // test, where UnlockForSlowIo is already a deliberate no-op via the
        // null db_mutex.
        Storage::ActivityMarker* dispatch_holder_for_caller = nullptr;

        // nullopt for an ordinary kaarned (including this very orchestrator
        // session); set to AgentSessionRegistry's own minted session_id
        // when THIS process is the nested per-session Kaarne MCP server a
        // spawned `claude -p` session loaded (KAARNE_AGENT_SESSION_ID, read
        // once in Server::create — see Server.hpp's own comment). The
        // identity a permission-prompt tool call
        // needs to tag which orchestrator session it belongs to.
        std::optional<std::string> own_agent_session_id;

        // Set only by codex_memory_context,
        // for the length of its digest + recall (nullptr everywhere else, so
        // every other caller writes the served ledgers at once, as before). The
        // handlers collect what they would have marked here and treat it as
        // already served; the delivery worker writes it when the turn is
        // accepted. A field, not a tool argument: no client can skip a mark.
        Storage::DeferredServedMarks* deferred_served_marks = nullptr;

        // nullptr in direct-handler tests that never went through
        // Server::create (same convention as `pool` above). Set to
        // Server::agent_session_registry_.get() for real dispatch — the
        // `orchestrator` tool actions (sessions/get today; launch/
        // send/wait/interrupt/stop next) need the SAME live-process
        // signals (resumable/needsInput/runnerStale, and later find/
        // interrupt/stop themselves) the HTTP board routes already read
        // through this registry, not a second guess at them.
        Orchestrator::AgentSessionRegistry* agent_session_registry = nullptr;

        // The lookup for "where is the ONE process that actually spawns/holds every agent
        // process, and how do I reach it." It resolves the SAME way regardless
        // of whether THIS process happens to be the daemon or a nested
        // per-session kaarne.exe proxying to it: on the daemon itself, both
        // are the daemon's own address/secret (Server::http_bind_/
        // daemon_proxy_token_ — set once the dashboard's HTTP listener is
        // actually bound, and once at daemon startup, respectively); on a
        // nested process, both are whatever it learned from its own
        // environment at spawn time (KAARNE_DAEMON_URL/KAARNE_DAEMON_TOKEN,
        // read once in Server::create — see Server::nested_daemon_url_/
        // nested_daemon_token_'s own comments). A launch handler appends
        // both, unconditionally, into every child's own env_overrides
        // BEFORE spawning — this is what lets the SAME two lines correctly
        // reach the true daemon from any depth, not just depth 1. nullopt
        // on a direct-handler test (no Server at all) or, in the daemon's
        // own case, before run_http has bound a port (stdio-only daemon:
        // there is no HTTP surface for a descendant to reach). A handler
        // only proxies (RegistryProxyClient.hpp) when own_agent_session_id
        // above is ALSO set — the daemon itself always touches
        // agent_session_registry directly, never its own proxy routes.
        std::optional<std::string> daemon_url;
        std::optional<std::string> daemon_token;

        // Server::database_path_ verbatim (":memory:" in every direct-
        // handler test that never went through Server::create) — RoleProviderResolver
        // needs it to find this machine's LocalSecretStore (next to the db file) the same way
        // ApiRoutes.cpp's own routes already do.
        std::string database_path;

        // Another genuinely Server-owned piece of
        // bookkeeping a tool handler needs, same shape as
        // spawn_background_job above: POST /api/agent-sessions
        // (ApiRoutes.cpp) arms a freshly-launched session for external-
        // session-id capture by inserting into Server's own private
        // external_session_id_pending_capture_ set right after the row is
        // persisted — the SSE drain loop only scans a session's stdout for
        // the harness's own session_id when that set contains it
        // (Server.hpp's own comment on the set explains why: a session
        // that never emits an init line still needs its scan state
        // cleaned up). orchestrator(action="launch") persists the exact
        // same row shape via the exact same AgentSessionRegistry::start +
        // Storage::create_agent_session pair, but had no way to reach that
        // private set — a session launched this way could never resume,
        // no matter how long it ran. Defaulted to a no-op so every
        // existing direct-handler test that builds a ToolDeps by hand
        // (never went through Server::tool_deps()) keeps compiling and
        // behaving exactly as before; Server::tool_deps() below is the
        // only real wiring.
        std::function<void(const std::string&)> arm_external_session_id_capture = [](const std::string&) {};

        // Resumes a stopped session as the SAME session through the
        // daemon's one resume launcher (POST .../resume, Server::resume_route_body_,
        // resumeAnyway: the wake already decided against rotating). Set only where
        // the wake pass runs: the drain tick, which holds dispatch_mutex_ as that
        // route requires. Empty = no way to resume here, a wake failure.
        std::function<std::expected<void, Error>(const std::string& session_id)> resume_session_for_wake;

        // The wall clock a launch or a get reads the budget's UTC day
        // from. Empty outside a test. The wake pass has its own (WakeSchedulerState).
        std::function<std::int64_t()> budget_now_unix_for_testing;
        [[nodiscard]] std::int64_t budget_now_unix() const
        {
            return budget_now_unix_for_testing ? budget_now_unix_for_testing() : static_cast<std::int64_t>(std::time(nullptr));
        }

        // Lets orchestrator(launch)
        // pull a freshly-resolved daemon_url/daemon_token pair immediately
        // before building a child's env_overrides, instead of trusting only
        // the copy already frozen into daemon_url/daemon_token above at
        // whatever moment Server::tool_deps() built THIS dispatch's
        // ToolDeps (those two fields' own comment) — for a long-lived
        // nested process that survived a daemon restart since its own
        // startup, that frozen copy can be permanently wrong for the rest
        // of the process's life. Returns
        // nullopt when there is nothing newer to use — an ordinary daemon
        // process, a direct-handler test using the no-op default below, or
        // a nested process whose sidecar hasn't moved — so a caller always
        // knows to keep its already-frozen pair unchanged in that case
        // rather than being handed something to blindly overwrite with.
        // Defaulted to "nothing new, ever" so every existing direct-handler
        // test that builds a ToolDeps by hand (setting daemon_url/
        // daemon_token itself) keeps compiling and behaving exactly as
        // before; Server::tool_deps() is the only real wiring (calls
        // Server::refresh_nested_daemon_coords() and echoes back whatever
        // ends up cached).
        std::function<std::optional<std::pair<std::string, std::string>>()> refresh_daemon_coords =
            []() -> std::optional<std::pair<std::string, std::string>> { return std::nullopt; };

        // What `ping`
        // needs to report "who is the daemon" without a DB read:
        //  - is_daemon_process: THIS process is the dashboard/HTTP daemon
        //    (not a nested per-session process, not a plain stdio one), so
        //    the daemon's identity IS its own.
        //  - daemon_identity_url: for every other process, the daemon's base
        //    URL to GET /api/version from — the nested process's env/sidecar
        //    coordinates, or (a plain stdio process such as the Chief's) the
        //    KAARNE_DAEMON_URL env / daemon sidecar url. nullopt = no daemon
        //    known (ping then reports "daemon": null). Never carries the
        //    token: /api/version is public. Defaults (direct-handler tests
        //    that build a ToolDeps by hand): not the daemon, no url.
        bool is_daemon_process = false;
        // Server::snapshot_reader_
        // (Storage/SnapshotReader.hpp), for a handler whose read-only snapshot
        // belongs on a pooled reader connection, not on the single writer
        // thread (build action=status). nullptr in a direct-handler test that
        // never went through Server::create; a read() that answers
        // ReadUnavailable (in-memory db, Postgres, replaced file) sends the
        // caller back to its write_queue read.
        Storage::SnapshotReader* snapshot_reader = nullptr;
        std::function<std::optional<std::string>()> daemon_identity_url = []() -> std::optional<std::string> { return std::nullopt; };

        // Owns
        // `*provider` for this ToolDeps' whole lifetime: Server::tool_deps()
        // takes ONE snapshot of the swap-safe EmbeddingProviderHolder and
        // stores both the raw pointer (`provider`, unchanged for every
        // existing consumer) and this shared_ptr. Null whenever `provider`
        // is null, and in direct-handler tests that point `provider` at a
        // provider they own themselves.
        std::shared_ptr<const Embedding::Provider> provider_keepalive;

        // How a search embeds its query text. Called OUTSIDE
        // dispatch_mutex_ (ToolsSearch wraps it in UnlockForSlowIo).
        // Server::tool_deps() binds the holder's bounded variant (short
        // timeout, breaker, at most one abandoned call in flight) when
        // `provider` is the snapshot's own provider; the default here is
        // the plain untimed call, for ToolDeps built by hand.
        std::function<QueryEmbedResult(const Embedding::Provider&, std::string_view)> embed_query = embed_query_direct;

        // The Server-owned, in-memory,
        // per-session store of `debug` tool overrides (Tools/ToolsDebug.hpp).
        // Set by Server::tool_deps() only in a KAARNE_ENABLE_DEBUG_TOOLS build;
        // nullptr otherwise and in a ToolDeps built by hand. Declared
        // unconditionally (an opaque pointer) so this struct's layout never
        // depends on the option; nothing outside an `#if
        // KAARNE_ENABLE_DEBUG_TOOLS` block reads it.
        Tools::Debug::OverrideStore* debug_overrides = nullptr;
    };
} // namespace kaarne::Mcp
