// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include "kaarne/Storage/Database.hpp"
#include "kaarne/Storage/LockTrace.hpp"
#include "kaarne/Storage/Retry.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <exception>
#include <expected>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <stop_token>
#include <string>
#include <thread>

namespace kaarne::Storage
{
    // The real writer thread. This class first
    // shipped in INLINE MODE -- submit(fn) ran fn(db_)
    // synchronously on the caller's own thread, under whatever lock the
    // caller already held, and every W/RW-hybrid call site in the codebase
    // was converted to go through submit()/post() while that was still
    // true. The flip: after it, Server holds no write-capable
    // Storage::Database member at all. WriteQueue now OWNS the Database
    // (moved in at construction, not a reference to a Server subobject),
    // runs a real std::jthread that pops a std::deque<Job> under a
    // std::mutex + std::condition_variable_any, and submit()/post() enqueue
    // instead of calling fn(db_) directly. submit()/post()/stop_and_drain()
    // keep their EXACT PRE-EXISTING signatures -- every one of the 86 call
    // sites converted earlier keeps compiling and behaving observably the same (a caller doing
    // `submit(fn).get()` still gets fn's own std::expected result or
    // exception back; a caller doing `post(fn, on_error)` still gets
    // fire-and-forget with a mandatory error sink) -- only WHICH THREAD
    // actually runs fn changes.
    //
    // Ownership/ordering follows this same jthread+cv+deque pattern
    // Mcp::Server's own ingest/directory workers already established
    // (Server.cpp's run_ingest_worker/run_directory_worker) -- not a new
    // idiom invented for this class.
    //
    // The writer thread's own busy-wait
    // budget, split into two independently-tunable knobs -- the PER-ATTEMPT
    // SQLite-level `PRAGMA busy_timeout` (set on the connection itself,
    // Server.cpp overrides it on `db` right before moving it in here, NOT
    // ensure_schema's own 5000ms default every OTHER connection keeps) and
    // the NUMBER of attempts retry_on_busy (Retry.hpp) loops through inside
    // submit()/post() below. Retry.hpp's own header comment (§70-76)
    // recommends exactly this shape when the default 3x5000ms budget isn't
    // paying off: "a SHORTER busy_timeout at the connection level (so more
    // contention surfaces here, where a bounded retry is cheap) rather than
    // a shorter max_attempts". With the default budget,
    // dispatch_mutex long-holds cluster at 16-18s -- exactly
    // max_attempts(3) x busy_timeout(5000ms) -- because every attempt's own
    // opaque, unobservable SQLite-internal wait ran to completion before
    // retry_on_busy's own loop (and this class's own instrumentation)
    // ever got a chance to see anything. Budget math, worst case (every
    // attempt genuinely contended, jitter at Retry.hpp's own max):
    //   old: 3 x 5000ms + 2 x 250ms jitter = 15500ms
    //   new: kWriterRetryMaxAttempts x kWriterBusyTimeoutMs +
    //        (kWriterRetryMaxAttempts - 1) x 250ms jitter
    //      = 15 x 1000 + 14 x 250 = 18500ms
    // Deliberately >= the old worst case (never regress a write that used
    // to eventually succeed into a new failure), with headroom rather than
    // shaving it to the wire -- and each individual attempt's own blocking
    // stretch shrinks 5x (5000ms -> 1000ms), which is the actual point:
    // BUSY now surfaces at retry_on_busy's own jittered, between-attempts
    // granularity instead of being buried inside one long opaque wait.
    // Named constants, not inlined literals, so this comment's own math
    // stays checkable against the values actually used below and at every
    // call site that references them (Server.cpp).
    inline constexpr int kWriterBusyTimeoutMs = 1000;
    inline constexpr int kWriterRetryMaxAttempts = 15;

    // The Error a post()'d job's
    // thrown exception reaches its on_error as. A std::bad_alloc is reported
    // with SQLite's SQLITE_NOMEM code (7), so is_transient_write_failure()
    // (Database.hpp) treats it like any other out-of-memory write failure --
    // a caller that holds and retries a transient failure within a bound
    // (the transcript persist) holds this one too. Any other exception gets
    // kErrorJobThrew, which is no SQLite code and is never transient.
    inline constexpr int kErrorJobOutOfMemory = 7;
    inline constexpr int kErrorJobThrew = -1;

    // Call ONLY inside a catch handler: the exception being handled, as an
    // Error (codes above). Never throws: under memory exhaustion the message
    // may come back empty rather than a second bad_alloc escaping.
    [[nodiscard]] inline Error error_from_current_exception()
    {
        Error error{.code = kErrorJobThrew, .message = {}};
        try
        {
            throw;
        }
        catch (const std::bad_alloc&)
        {
            error.code = kErrorJobOutOfMemory;
            try
            {
                error.message = "job threw std::bad_alloc (out of memory)";
            }
            catch (...)
            {
            }
        }
        catch (const std::exception& e)
        {
            try
            {
                error.message = std::string("job threw: ") + e.what();
            }
            catch (...)
            {
            }
        }
        catch (...)
        {
            try
            {
                error.message = "job threw a non-std exception";
            }
            catch (...)
            {
            }
        }
        return error;
    }

    class WriteQueue
    {
    public:
        // Takes ownership of `db` -- moved in, not referenced. Starts the
        // writer jthread immediately (same "safe before Server reaches its
        // final address" reasoning Server.hpp already gives
        // ingest_worker_thread_/directory_worker_thread_: the thread only
        // ever touches this object's own heap-stable members, and jobs are
        // only ever pushed at real call time, well after construction
        // completes) -- unlike the earlier inline-mode constructor, there is
        // no reason to defer this: WriteQueue no longer binds a reference
        // into a Server subobject that could move out from under it, so
        // eager construction (right in Mcp::Server's own constructor, next
        // to the other two worker threads) is both safe and the natural
        // match for "start the writer thread".
        //
        // `retry_max_attempts`: threaded
        // straight into every submit()/post() call's own retry_on_busy
        // invocation below (this object's OWN attempts budget, not
        // Retry.hpp's free-function default that every OTHER retry_on_busy
        // call site in the codebase still uses unchanged). Defaults to
        // Retry.hpp's own default (3) -- every existing direct construction
        // of this class (every test in write_queue_test.cpp,
        // drain_and_reap_sessions_test.cpp, etc.) keeps its exact prior
        // timing/attempt-count behavior unless it opts in. Mcp::Server::
        // create is the one real caller that opts in, passing
        // kWriterRetryMaxAttempts, paired with the busy_timeout override it
        // applies to `db` before this constructor ever sees it.
        //
        // `idle_maintenance`
        // ("do it when idle"): optional bounded
        // storage maintenance. EMPTY BY DEFAULT -- then run() takes exactly
        // the plain wait path (cv_.wait, no timer), so every existing
        // construction is unchanged. Mcp::Server's constructor is the one
        // production caller that opts in (Storage::reap_delivery_attempts).
        // Contract when set:
        //   - foreground first: a pass starts only after run() has observed
        //     jobs_ EMPTY under mutex_ AND `idle_interval` has elapsed since
        //     the previous pass (a steady backlog therefore starves the pass,
        //     never the other way round). A job enqueued while a pass is
        //     already running waits for at most that one bounded pass.
        //   - it runs ON this writer thread, on db_ (the writer connection),
        //     WITHOUT mutex_ held, inside the same try/catch + current_job_
        //     marker + sqlite-write-hold timing as any job. It must be
        //     bounded (one small batch), must not submit()/post() to this
        //     queue (assert_not_reentrant() throws -- caught and logged), and
        //     must not take any other lock (dispatch_mutex_, registry
        //     mutexes): it is a Storage-only function of the connection.
        //   - an Error or exception is logged once per failure streak and the
        //     pass is retried on a later idle opportunity, never counted
        //     against a foreground job's retry budget; the writer survives.
        //   - not counted by job_count_for_test() (it never goes through
        //     enqueue()); counted by idle_pass_count_for_test().
        using IdleMaintenance = std::function<std::expected<void, Error>(Database&)>;
        explicit WriteQueue(Database db, int retry_max_attempts = 3, IdleMaintenance idle_maintenance = {},
                            std::chrono::milliseconds idle_interval = std::chrono::seconds(1));

        WriteQueue(const WriteQueue&) = delete;
        WriteQueue& operator=(const WriteQueue&) = delete;
        WriteQueue(WriteQueue&&) = delete;
        WriteQueue& operator=(WriteQueue&&) = delete;

        // std::jthread's own destructor already requests a stop and joins
        // (and that join happens-after every queued job has been drained --
        // see run()'s own loop below), so an explicit ~WriteQueue() body is
        // not required for correctness. Declared anyway (out-of-line, empty)
        // so this header does not need <iostream>/logging machinery visible
        // just to satisfy an implicit inline destructor, and so a future
        // reader has one obvious place to look for "what happens when this
        // object dies" instead of needing to know that fact lives entirely
        // in std::jthread's own contract.
        ~WriteQueue();

        // fn: (Database&) -> std::expected<T, Error>. Enqueues a job and
        // returns a future a caller waits on via .get() -- the same
        // "sync via future" contract the class-shape comment
        // describes, and the same shape every real call site already uses
        // (`write_queue.submit(...).get()`). The job itself now runs on the
        // writer thread, wrapped in retry_on_busy by run()'s own executor
        // (the same wrapping as before, unchanged in spirit -- just moved
        // from "wraps fn(db_) right here" to "wraps fn(db_) over there, on
        // the writer thread").
        //
        // Reentrancy (the sharpest
        // hazard real threading introduces): a job
        // running ON the writer thread must never call submit().get() on
        // THIS SAME queue -- there is exactly one writer thread, so the
        // inner submit() would enqueue a job that can only ever be serviced
        // by the very thread that is now blocked waiting for it: a
        // self-deadlock by construction. assert_not_reentrant() below
        // compares the calling thread's id against the writer thread's own
        // fixed id (captured once, right after the jthread starts, since
        // that id never changes for the life of this object) and throws
        // std::logic_error (catchable/testable, not std::abort()) rather
        // than actually deadlocking. UNCONDITIONAL -- deliberately NOT
        // gated behind NDEBUG like <cassert>'s own assert()
        // (hardening a residual risk
        // flagged by static review): a Release
        // build compiling this check out would make the self-deadlock it
        // guards against silent in exactly the builds that ship, trading a
        // hang with zero CPU and no trace for a catchable exception. The
        // check itself is one std::thread::id comparison per submit()/
        // post() call -- negligible next to the SQLite write each call
        // already wraps -- so there is no real performance case for
        // NDEBUG-gating it the way an actual hot-path assert() would need.
        // `label` defaults to this call's OWN
        // call site (CallSiteLabel, LockTrace.hpp) — every existing
        // submit() call site gets a distinct, meaningful "<file>:<line>"
        // label for free, with zero call-site edits; a caller may also pass
        // an explicit std::string/`const char*` (including `__func__`) when
        // the auto-generated label isn't descriptive enough. run()
        // (WriteQueue.cpp) times this job's execution against the label and
        // reports it via the same `sqlite-write-hold` line
        // Database.cpp's own Transaction::commit() uses.
        template <typename Fn>
        [[nodiscard]] auto submit(Fn fn, CallSiteLabel label = {}) -> std::future<decltype(fn(std::declval<Database&>()))>
        {
            using Result = decltype(fn(std::declval<Database&>()));
            assert_not_reentrant();

            auto promise = std::make_shared<std::promise<Result>>();
            auto future = promise->get_future();
            const int retry_max_attempts = retry_max_attempts_;
            enqueue(Job{
                label.value(),
                [fn = std::move(fn), promise, retry_max_attempts](Database& db) mutable {
                    try
                    {
                        promise->set_value(retry_on_busy([&]() { return fn(db); }, retry_max_attempts));
                    }
                    catch (...)
                    {
                        promise->set_exception(std::current_exception());
                    }
                },
                current_route_label_copy()});
            return future;
        }

        // Fire-and-forget. on_error is NOT optional -- makes
        // today's (void)-dropped writes honest instead of silent. UNLIKE
        // the earlier inline mode, this is now a REAL behavior/timing change:
        // post() enqueues and returns
        // immediately, without waiting for the job to run at all -- fn and
        // on_error both execute LATER, asynchronously, on the writer
        // thread, once it actually gets to this job. A caller that assumed
        // "the write already happened by the time post() returns" (true
        // under the earlier inline mode, where fn(db_) ran synchronously
        // right here) is now WRONG -- every existing post() call site was
        // re-audited for exactly this assumption (the
        // by-reference captures were fixed: a lambda that captured a caller-local by reference,
        // safe when fn ran before post() returned, becomes a dangling
        // reference once fn can run after the caller's own stack frame is
        // gone -- every real post() call site now captures what it needs
        // BY VALUE instead).
        // Same `label` default/override contract
        // as submit() above.
        template <typename Fn, typename ErrFn>
        void post(Fn fn, ErrFn on_error, CallSiteLabel label = {})
        {
            assert_not_reentrant();
            const int retry_max_attempts = retry_max_attempts_;
            enqueue(Job{
                label.value(),
                [fn = std::move(fn), on_error = std::move(on_error), retry_max_attempts](Database& db) mutable {
                    // A fn that THROWS is a failure too, and
                    // on_error is its only report -- before this catch the
                    // throw skipped on_error and ended in run()'s own catch
                    // (a log line), so a caller whose on_error releases
                    // state (the transcript persist's in-flight mark) was
                    // left holding it forever. on_error runs outside the
                    // try: a throw from on_error itself still lands in
                    // run()'s catch, never re-enters on_error.
                    std::optional<Error> failure;
                    try
                    {
                        auto result = retry_on_busy([&]() { return fn(db); }, retry_max_attempts);
                        if (!result.has_value())
                        {
                            failure.emplace(std::move(result.error()));
                        }
                    }
                    catch (...)
                    {
                        failure.emplace(error_from_current_exception());
                    }
                    if (failure)
                    {
                        on_error(*failure);
                    }
                },
                current_route_label_copy()});
        }

        // A synchronous flush
        // point: enqueues a no-op job and blocks until the writer thread
        // has actually serviced it. run()'s own loop (WriteQueue.cpp) is
        // strictly FIFO, single-consumer, so once this call returns, every
        // job enqueued by ANY thread (via submit() or post()) strictly
        // before this call was made is GUARANTEED to have already run to
        // completion (including whatever DB commit it performed) — this is
        // the one honest way to ask "has everything queued so far actually
        // landed?" without a caller needing to know which specific job(s)
        // it's waiting on.
        //
        // Built for the SSE events provider's own race (ApiRoutes.cpp,
        // GET /api/agent-sessions/:id/events): that provider decides a
        // session has nothing left to say once its own process/registry
        // snapshot says `!still_running`, but a row relevant to THIS
        // session can still be sitting queued-but-uncommitted at that exact
        // moment (posted by this same tick's own persist call, a
        // concurrent POST handler, or the background transcript-drain
        // thread) — closing the stream right then can silently ship a
        // response that never included it. Calling drain_barrier()
        // immediately before that close decision, then re-reading once
        // more, closes that window: anything already queued gets a real
        // chance to commit before "nothing here and never will be" is
        // treated as final.
        //
        // Named "barrier" rather than "flush": there is nothing to flush in
        // this design (submit()/post() already enqueue synchronously, no
        // client-side buffering) — this purely waits for a point in the
        // FIFO order, the same meaning std::atomic_thread_fence's "barrier"
        // language carries, just applied to a job queue instead of memory
        // operations.
        void drain_barrier();

        // request_stop the writer thread, drain every job still
        // queued to completion (a clean stop must still drain -- only a
        // hard kill loses queued work, same as today's in-memory buffers),
        // THEN return -- the caller (Mcp::Server's own destructor) is then
        // free to close the underlying connection via database().close_now()
        // knowing nothing can touch it anymore. Idempotent: calling this
        // twice, or letting ~WriteQueue() run afterward, is safe -- both
        // just see an already-stopped, already-joined jthread and no-op
        // (std::jthread's own request_stop()/join() contract).
        void stop_and_drain();

        // The one connection this process's writer thread owns. Exposed
        // for two reasons, both deliberate: (1) the "R methods
        // never go through the queue" carve-out -- Mcp::ToolDeps::db (and
        // every plain read call site in ApiRoutes.cpp/HttpServer.cpp) still
        // needs a `Storage::Database&` to read through, and a
        // separately-scheduled later step is what
        // eventually moves reads onto their own read-only connection pool
        // -- until then, reads keep going through this SAME connection,
        // exactly as they always have, just reached via this accessor
        // instead of a `Server::db_` member. (2) Mcp::Server's own
        // destructor needs to call close_now() on this exact connection,
        // AFTER stop_and_drain() has returned, to keep the
        // "explicit, logged database close" invariant. Not const-qualified
        // (read call sites need a mutable Database& for Statement binding,
        // same as today) -- this is a discipline boundary, not a
        // compiler-enforced one, exactly like ToolDeps::db already is.
        [[nodiscard]] Database& database() noexcept
        {
            return db_;
        }

        // The hang watchdog's own read side for
        // "write-queue STILL-RUNNING" -- a snapshot of whatever job run()
        // (WriteQueue.cpp) is CURRENTLY executing, published via
        // current_job_'s own begin()/end() around the job.fn(db_) call.
        // Safe to call from any thread INCLUDING the watchdog's own
        // (never takes mutex_/cv_, only ActivityMarker's own tiny internal
        // mutex) — see ActivityMarker's own LockTrace.hpp comment for why
        // that matters.
        [[nodiscard]] std::optional<ActivityMarker::Info> current_job_snapshot() const
        {
            return current_job_.snapshot();
        }

        // The daemon attaches its write queue's
        // job marker to the trap's lock-free writer slot.
        void attach_freeze_slot(int holder_index) noexcept
        {
            current_job_.attach_freeze_slot(holder_index);
        }

        // The same std::thread::id comparison assert_not_reentrant() above
        // already makes internally for submit()/post(), exposed publicly
        // so code OUTSIDE this class can make the identical check before
        // taking a lock of its own. AgentSessionRegistry::mutex_ is the
        // motivating caller: a lock helper there asserts every acquisition
        // is NOT on this queue's writer thread, closing off the exact
        // AB-BA shape behind a past hang (a writer job blocked trying to
        // take that mutex_ while some other thread already held it and was
        // itself blocked on write_queue.submit(...).get(), so neither side
        // could ever make progress) at the type/assertion level instead of
        // relying on every future writer-job author to remember the rule
        // by hand. One std::thread::id compare — negligible next to a
        // mutex acquisition, safe to leave unconditional in every build
        // (same reasoning as assert_not_reentrant()'s own comment on why
        // it isn't NDEBUG-gated).
        [[nodiscard]] bool is_writer_thread() const noexcept
        {
            return std::this_thread::get_id() == writer_thread_id_;
        }

        // Test seam — counts jobs enqueued on THIS queue instance (submit() or
        // post(), either one) since construction or the last reset. Exists
        // so a test can assert "the board enrichment pass submits exactly
        // ONE job per request" (not one per row) without inferring it from
        // timing. Per-instance rather than a global atomic like
        // AgentSessionToolCall's own test seams — a test typically owns its
        // own WriteQueue instance, and a global counter would also pick up
        // unrelated jobs from any other WriteQueue alive in the same test
        // binary. Plain atomic — enqueue() (WriteQueue.cpp) already runs
        // under mutex_ for the deque push, but this counter is read from
        // the test's own thread while the writer thread may still be
        // touching other state, so it gets its own relaxed atomic rather
        // than leaning on that unrelated lock.
        [[nodiscard]] std::size_t job_count_for_test() const noexcept
        {
            return job_count_for_test_.load(std::memory_order_relaxed);
        }
        void reset_job_count_for_test() noexcept
        {
            job_count_for_test_.store(0, std::memory_order_relaxed);
        }

        // Seams for the idle-maintenance contract (constructor
        // comment). pending_job_count() takes mutex_ briefly -- safe from ANY
        // thread, including from inside an idle pass on the writer thread,
        // which never holds mutex_ while a pass runs. The pass counter is
        // bumped on the writer thread as each pass starts.
        [[nodiscard]] std::size_t pending_job_count()
        {
            const std::lock_guard lock(mutex_);
            return jobs_.size();
        }
        [[nodiscard]] std::uint64_t idle_pass_count_for_test() const noexcept
        {
            return idle_pass_count_.load(std::memory_order_acquire);
        }

    private:
        // `label` carries the submit()/post()
        // call site (or explicit override) through to run() (WriteQueue.cpp),
        // which times `fn`'s own execution (including whatever retry_on_busy
        // looping submit()/post() wrapped it in) and reports it against this
        // label.
        struct Job
        {
            std::string label;
            std::function<void(Database&)> fn;
            // The submitting thread's ScopedRouteLabel
            // (LockTrace.hpp), copied at enqueue time; "" when none.
            std::string route;
        };

        void enqueue(Job job);
        void run(std::stop_token stop_token);
        void run_idle_maintenance(Database& db);
        void assert_not_reentrant() const;

        // Declared FIRST so it's destroyed LAST (reverse order) -- but the
        // real safety invariant is writer_'s own destructor (a jthread)
        // running BEFORE db_'s, which reverse-declaration-order gives us
        // automatically as long as writer_ is declared after db_, below.
        Database db_;

        // Set once at construction from
        // the constructor's own `retry_max_attempts` argument, read by every
        // submit()/post() call to build that call's own job closure (a
        // plain int copy, not a reference — cheap, and avoids any lifetime
        // question about the closure outliving `this`). See the class-level
        // comment above (kWriterBusyTimeoutMs/kWriterRetryMaxAttempts) for
        // the full budget-math reasoning.
        int retry_max_attempts_;

        // See the constructor comment. idle_maintenance_ and
        // idle_interval_ are set once in the constructor before writer_
        // starts and never written again; idle_failure_streak_ is touched
        // only by the writer thread (inside run_idle_maintenance()).
        IdleMaintenance idle_maintenance_;
        std::chrono::milliseconds idle_interval_;
        bool idle_failure_streak_ = false;
        std::atomic<std::uint64_t> idle_pass_count_{0};

        std::mutex mutex_;
        std::condition_variable_any cv_;
        std::deque<Job> jobs_;

        // Test seam — see job_count_for_test()'s own header comment above.
        // Incremented once per enqueue() call (WriteQueue.cpp), i.e. once
        // per submit()/post() call, regardless of how many retry_on_busy
        // attempts the job itself takes once it actually runs.
        std::atomic<std::size_t> job_count_for_test_{0};

        // Published by run() around job.fn(db_)
        // (WriteQueue.cpp) — see current_job_snapshot()'s own comment
        // above. Declared here (own internal mutex, no lifetime dependency
        // on db_/mutex_/cv_/jobs_/writer_) so its position relative to
        // them carries no ordering hazard of its own.
        ActivityMarker current_job_;

        // Fixed for the life of this object once the writer thread starts
        // (set once, in the constructor, right after constructing writer_)
        // -- never touched by the writer thread itself, only read by
        // assert_not_reentrant() from whatever thread calls submit()/
        // post(). No synchronization needed to read it: it is written
        // exactly once, before writer_ is handed to any other thread
        // (i.e. before any caller could possibly observe it), and never
        // written again.
        std::thread::id writer_thread_id_{};

        // LAST on purpose -- same reverse-destruction-order discipline
        // Mcp::Server.hpp's own directory_worker_thread_/ingest_worker_
        // thread_ comment documents: destroying this (jthread's own
        // destructor: request_stop + join, draining whatever run() still
        // has queued) must happen BEFORE db_/mutex_/cv_/jobs_ are torn
        // down, and members are destroyed in REVERSE declaration order.
        std::jthread writer_;
    };
} // namespace kaarne::Storage
