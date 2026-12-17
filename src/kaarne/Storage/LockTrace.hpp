// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <source_location>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace kaarne::Storage
{
    // The shared low-level lock-trace primitives -- named so Database.cpp (Transaction begin->commit),
    // WriteQueue.cpp (job execution), and Mcp::Server.hpp's
    // ScopedMutexHoldTimer (dispatch_mutex wait/hold) can all report the
    // SAME four facts (threshold, pid, transport, "who/where") the same way,
    // and so nested kaarne.exe processes can land these NEW lines in the
    // daemon's own shared log instead of their own per-worktree one. Lives
    // in Storage:: (not Mcp::) because Database.cpp/WriteQueue.cpp need it
    // and must not gain an Mcp:: dependency to log -- Mcp::Server.hpp
    // already depends on Storage:: extensively, so it reaches this the same
    // way.

    // Env override for every threshold this instrumentation gates
    // on (sqlite-write-hold, dispatch_mutex long-wait, and -- folded in,
    // unchanged in the default case -- the pre-existing dispatch_mutex
    // long-hold check, whose own hardcoded 1000ms constant this replaces).
    // Read fresh on every call (cheap: one getenv + integer parse, same
    // "no caching" policy Mcp::Server.cpp's own has_valid_http_port_env()
    // already documents) -- a doctest binary runs many TEST_CASEs in one
    // process, each wanting its own threshold via ScopedEnv, not whatever
    // the first caller happened to cache. Default 1000ms when
    // KAARNE_LOCK_TRACE_MS is unset or unparsable -- matches every one of
    // these checks' own prior hardcoded value exactly, so an unset env var
    // changes nothing about today's behavior.
    [[nodiscard]] long long lock_trace_threshold_ms();

    // This process's own OS pid -- GetCurrentProcessId()/getpid(), the same
    // value every other "pid=" log line in this codebase already reports
    // (ProcessSupervisor.cpp, AgentSessionStore.cpp).
    [[nodiscard]] long long current_process_id();

    // "http" when KAARNE_HTTP_PORT resolves to a real 1-65535 port, else
    // "stdio" -- mirrors Mcp::Server.cpp's own has_valid_http_port_env()
    // check byte-for-byte. Deliberately duplicated, not shared: that
    // function is private to Server.cpp's own anonymous namespace, and
    // Storage:: must not gain an Mcp:: dependency just to ask "am I the
    // dashboard process" -- the exact trade that function's own comment
    // already documents for itself (vs. main.cpp's http_port_from_env()).
    [[nodiscard]] std::string current_transport();

    // "<filename>:<line>" from a std::source_location -- directory
    // component stripped (file_name() embeds the full build-time source
    // path, which would make every log line needlessly long and
    // machine-specific; lines are kept short).
    [[nodiscard]] std::string format_source_location(const std::source_location& loc);

    // The standard implicit-conversion idiom
    // for "a caller-suppliable parameter that silently defaults to ITS OWN
    // call site when omitted" -- cppreference's own std::source_location
    // example shows exactly this wrapper shape. A caller may pass nothing
    // (gets "<file>:<line>" of wherever the call itself is written), an
    // explicit std::string/`const char*` (a hand-picked meaningful label,
    // or literally `__func__` -- both forms are accepted), or rely on the
    // default. WriteQueue::submit()/post() and
    // Transaction::begin() all take one of these as their trailing,
    // defaulted parameter, so every existing call site
    // gets a distinct, meaningful label for free, with zero call-site
    // edits required.
    class CallSiteLabel
    {
    public:
        CallSiteLabel(std::string label) : value_(std::move(label))
        {
        }

        CallSiteLabel(const char* label) : value_(label != nullptr ? label : "")
        {
        }

        CallSiteLabel(std::source_location loc = std::source_location::current()) : value_(format_source_location(loc))
        {
        }

        [[nodiscard]] const std::string& value() const
        {
            return value_;
        }

    private:
        std::string value_;
    };

    // Nested kaarne.exe processes today log to their OWN
    // per-worktree kaarne-server.log (Mcp::Server::write_lifecycle_log and
    // Storage::WriteQueue.cpp's own write_queue_log both resolve
    // ".kaarne/server.log" relative to cwd, which for a nested process is
    // its own worktree, not the daemon's KAARNE_PROJECT_ROOT) -- useless for
    // correlating a nested process's own sqlite-write-hold/dispatch_mutex
    // long-wait/startup line against the daemon's own timeline, since
    // nothing else ever reads that per-worktree file. This resolves the
    // real project root via the SAME KAARNE_REPO_ROOT > KAARNE_PROJECT_ROOT >
    // CLAUDE_PROJECT_DIR precedence Server::create's own database path
    // resolution already uses (own_repo_root_env, ProjectRoot.hpp) and
    // appends to THAT root's .kaarne/server.log -- the daemon's own log
    // file, wherever this process happens to be running from. Falls back
    // to the process's own log (".kaarne/server.log" relative to cwd, then
    // "kaarne-server.log" next to it) when the root can't be resolved, the
    // shared directory doesn't exist, or the file can't be opened for any
    // other reason (locked, permissions, ...) -- this is a diagnostic
    // appender: it must never throw, and it must never be the reason a
    // caller's real work fails.
    void append_lock_trace_log(std::string_view line);

    // The hang watchdog's own
    // read side needs to know WHO is currently holding dispatch_mutex_ /
    // running the current WriteQueue job WITHOUT ever taking either of
    // those locks itself (a watchdog that can block on the very thing it
    // is watching for is not a watchdog). ActivityMarker is the shared
    // "who's doing this right now" slot both publishers (Mcp::Server's
    // ScopedMutexHoldTimer, Storage::WriteQueue::run) publish into on
    // their own already-owned lock/job, guarded by its OWN tiny,
    // effectively-uncontended mutex (never the resource's own).
    //
    // Nested begin() calls (same logical activity re-entering itself)
    // keep the OUTERMOST label/since/tid — only the matching number of
    // end() calls actually clears the slot. Defensive, not load-bearing
    // for either of today's two real publishers: dispatch_mutex_ is a
    // plain, non-recursive std::mutex (a second, real nested hold would
    // deadlock before ever reaching a second begin()), and WriteQueue's
    // own run() loop is strictly single-job-at-a-time. Kept anyway so a
    // FUTURE caller that genuinely can nest doesn't silently get a slot
    // that reports the wrong (innermost, about-to-end) episode instead
    // of refusing to compile or corrupting the watchdog's own view — one
    // extra int is cheap insurance.
    class ActivityMarker
    {
    public:
        struct Info
        {
            std::string label;
            std::chrono::steady_clock::time_point since;
            std::thread::id tid;
        };

        void begin(std::string label);
        void end();
        [[nodiscard]] std::optional<Info> snapshot() const;

        // When attached (an index into
        // FreezeSignals::block().holders; -1 = detached), the outermost
        // begin()/end() also publish into that lock-free slot (atomics
        // only), which the freeze trap reads. Only the daemon's own
        // dispatch_holder_ and write-queue marker are attached.
        void attach_freeze_slot(int holder_index) noexcept
        {
            freeze_slot_.store(holder_index, std::memory_order_release);
        }

    private:
        mutable std::mutex mutex_;
        std::optional<Info> info_;
        int depth_ = 0;
        std::atomic<int> freeze_slot_{-1};
    };

    // KAARNE_HANG_WATCHDOG_MS env override for "how long is too
    // long" — default 30000, same "read fresh every call" policy as
    // lock_trace_threshold_ms() above (a doctest binary runs many
    // TEST_CASEs in one process, each wanting its own threshold via
    // ScopedEnv). Shared by all three of the watchdog's own checks
    // (dispatch_mutex STILL-HELD, write-queue STILL-RUNNING, http-pool
    // STILL-SATURATED) — one knob, not three, since they're all answering
    // the same underlying question ("has this been stuck too long").
    [[nodiscard]] long long hang_watchdog_threshold_ms();

    // KAARNE_HANG_WATCHDOG_SAMPLE_MS env override for the
    // watchdog's own polling cadence — default 5000 (one sample
    // every 5 s). Exists so a doctest can shrink the
    // sampling interval instead of the production default and get a
    // deterministic STILL-HELD line within a couple of seconds; unset
    // changes nothing about production behavior.
    [[nodiscard]] long long hang_watchdog_sample_ms();

    // Test seam, same shape as Orchestrator::set_slow_build_dir_
    // walk_for_test (Worktree.hpp): when set, Mcp::Server::run_hang_
    // watchdog waits up to ~300ms (cut short by its own stop request, after
    // which the sample still runs) right after waking from its own
    // interruptible sleep, before touching anything else — widens the "server destroyed
    // while the watchdog is mid-sample" window wide enough that a 20x
    // destroy loop reliably lands inside it (tests/hang_watchdog_test.cpp).
    // Off by default; global and test-only, like every other _for_test
    // seam in this codebase — never read outside a doctest binary.
    void set_slow_hang_watchdog_sample_for_test(bool slow);
    [[nodiscard]] bool slow_hang_watchdog_sample_for_test();

    // Test seam, same shape as Orchestrator::build_dir_walk_
    // count_for_test: incremented once per tick by Mcp::Server::run_hang_
    // watchdog, right after waking from its own interruptible sleep and
    // BEFORE the slow-sample-for-test hook above — so a test can
    // `wait_until(hang_watchdog_sample_count_for_test() >= 1)` to know a
    // sample is genuinely in flight (about to enter, or already inside,
    // the 300ms slow-sleep) before acting on that knowledge (destroying a
    // Server mid-sample, or asserting the watchdog kept ticking while
    // something else holds an unrelated lock for seconds). Test-only,
    // never read outside a doctest binary.
    void reset_hang_watchdog_sample_count_for_test();
    [[nodiscard]] int hang_watchdog_sample_count_for_test();
    void increment_hang_watchdog_sample_count_for_test();

    // The vendored cpp-httplib ThreadPool (httplib.h)
    // exposes no worker-occupancy introspection at all (jobs_/
    // threads_/idle_thread_count_ are private, no getter). The hang watchdog's own "http-pool STILL-SATURATED" line
    // therefore can't ask httplib "how many workers are busy"; instead
    // HttpServer.cpp instruments the daemon's own request entry/exit
    // (set_pre_routing_handler/set_logger) into a Server-owned counter,
    // and compares it against THIS number as "total" — the exact formula
    // CMakeLists.txt's own CPPHTTPLIB_THREAD_POOL_COUNT override
    // (target_compile_definitions(kaarne_mcp ...)) sets httplib's REAL base
    // worker count to, so the two stay in sync by construction rather than
    // by two people remembering to update two places. max(8, hardware_
    // concurrency()) — no "-1" fudge some vendored defaults apply; simple
    // and documented beats implicit, same posture HttpServer.cpp already
    // takes for payload_max_length/read_timeout.
    [[nodiscard]] unsigned http_thread_pool_total();

    // The daemon's httplib pool is
    // DYNAMIC (httplib.h's ThreadPool(base, max)): http_thread_pool_total()
    // above is its BASE worker count, this is its CEILING — 4x base, the
    // same formula httplib's own CPPHTTPLIB_THREAD_POOL_MAX_COUNT default
    // uses. HttpServer.cpp now builds the pool itself (http.new_task_queue)
    // from these two runtime values instead of the compile-time macros, so
    // a test can shrink it (set_http_thread_pool_for_test below) without a
    // second build flavor.
    [[nodiscard]] unsigned http_thread_pool_max();

    // Test-only: override (base, max) for every pool built AFTER this call;
    // (0, 0) restores the production formulas. Never called outside a
    // doctest binary.
    void set_http_thread_pool_for_test(unsigned base, unsigned max);

    // true WORKER occupancy of the daemon's httplib pool:
    // incremented/decremented around each whole connection job the pool
    // runs (HttpServer.cpp's counting TaskQueue), so an idle keep-alive
    // connection holding a worker counts, unlike the per-REQUEST
    // http_in_flight_ counter the self-check already had. Process-global
    // (one daemon HTTP server per process in production; a test binary
    // running several servers sees their sum, which no test asserts on).
    void note_http_worker_job_begin();
    void note_http_worker_job_end();
    [[nodiscard]] int http_workers_busy();

    // True on a thread the daemon's httplib pool owns (set once by the
    // counting TaskQueue's own job wrapper). A long-poll running on such a
    // thread occupies a pool worker for its whole duration; the same wait
    // loop running in a nested stdio kaarne.exe occupies none.
    [[nodiscard]] bool current_thread_is_http_worker();
    void set_current_thread_is_http_worker(bool value);

    // Long-poll admission. Every
    // server-side long-poll (orchestrator wait, build wait) holds one of
    // these for its whole duration. It counts ONLY when constructed on an
    // http worker thread (current_thread_is_http_worker()); anywhere else
    // (a nested stdio process, a direct-handler test) it is inert and
    // always admitted. At most http_long_poll_budget() long-polls are
    // admitted at once — the rest get admitted()==false, and their caller
    // cuts that one call's deadline to kLongPollYieldSlice and tells the
    // agent to re-issue (`yielded: true`), so long-polls can never occupy
    // more than `budget` of the pool's `max` workers and a launch/report
    // always finds one. Budget = base (http_thread_pool_total()), leaving
    // the pool's whole dynamic headroom (max - base = 3x base) for
    // everything else.
    [[nodiscard]] unsigned http_long_poll_budget();
    [[nodiscard]] int http_long_polls_in_flight();
    // 1 s: short enough that a launch queued behind several rounds of
    // yielded waits (each holding a worker for one slice) still lands in
    // a few seconds, long enough that an over-budget wait still does real
    // polling instead of answering instantly.
    inline constexpr std::chrono::milliseconds kLongPollYieldSlice{1000};

    class LongPollSlot
    {
    public:
        LongPollSlot();
        ~LongPollSlot();
        LongPollSlot(const LongPollSlot&) = delete;
        LongPollSlot& operator=(const LongPollSlot&) = delete;

        [[nodiscard]] bool admitted() const { return admitted_; }

    private:
        bool counted_ = false;
        bool admitted_ = true;
    };

    // How long past its own limit a slow-io
    // span or a stalled periodic thread may run before the hang watchdog
    // escalates from a log line to a minidump — 10x hang_watchdog_
    // threshold_ms() (300 s by default). Derived rather than its own env
    // knob: a slow-io span is ALLOWED to be slow (a big index, a reap
    // deleting a multi-GB build dir), so dumping at the 30 s line
    // threshold would dump on routine work; one knob still scales both.
    [[nodiscard]] long long hang_watchdog_escalate_ms();

    // The enclosing dispatch_mutex_ label on
    // THIS thread — set/restored by Mcp::Server::ScopedMutexHoldTimer for
    // its whole lifetime, read by Mcp::UnlockForSlowIo so a slow-io span
    // is named after the tool call / route that opened it even at the
    // ~200 call sites that pass no holder_slot. nullptr when no timer is
    // active on this thread. The pointee is owned by that timer, which
    // outlives every read (UnlockForSlowIo always runs strictly inside
    // it, on the same thread).
    void set_thread_dispatch_label(const std::string* label) noexcept;
    [[nodiscard]] const std::string* thread_dispatch_label() noexcept;

    // The request route a long hold belongs to. A shared submit helper
    // (serve_work_board is the first) cannot be told apart by file:line --
    // 7 routes share one submit line -- so the helper opens a
    // ScopedRouteLabel("GET /api/work/questions") around its work:
    //   * WriteQueue::submit()/post() copy thread_route_label() at ENQUEUE
    //     time (the caller's thread) into the job, and run() appends
    //     ` route="<label>"` to the `sqlite-write-hold` line;
    //   * a Mcp::Server::ScopedMutexHoldTimer registers itself as the
    //     thread's route sink, so a scope opened inside it is also named on
    //     its `dispatch_mutex long-hold`/`long-wait` lines.
    // The label is the registered route PATTERN with a method ("GET
    // /api/work/plans/:id"): never req.path with real ids, never query
    // values. Reusable by any path, including a NON-writer read path (the
    // read-only connection): wrap the read in a ScopedRouteLabel and call
    // append_lock_trace_log(... + route_log_suffix(label)) when its own
    // duration reaches lock_trace_threshold_ms().
    [[nodiscard]] const std::string* thread_route_label() noexcept;
    [[nodiscard]] std::string current_route_label_copy();
    void set_thread_route_sink(std::string* sink) noexcept;
    [[nodiscard]] std::string* thread_route_sink() noexcept;
    // ` route="<route>"`, or "" when route is empty -- appended AFTER the
    // existing fields so every `heldMs=`/`waitedMs=` parser keeps working.
    [[nodiscard]] std::string route_log_suffix(const std::string& route);

    class ScopedRouteLabel
    {
    public:
        explicit ScopedRouteLabel(std::string label);
        ~ScopedRouteLabel();
        ScopedRouteLabel(const ScopedRouteLabel&) = delete;
        ScopedRouteLabel& operator=(const ScopedRouteLabel&) = delete;

    private:
        std::string label_;
        const std::string* previous_;
    };

    // A process-global registry of
    // in-flight "slow I/O" spans — every Mcp::UnlockForSlowIo unlocked
    // window and every bounded Orchestrator::AgentProcess::wait — so the
    // hang watchdog can see a thread wedged OUTSIDE dispatch_mutex_ (a
    // silent hang: none of the three original categories could
    // see a thread blocked in the /api/worktrees git sweep, which runs
    // deliberately unlocked). Process-global, not Server-owned, because
    // the publishers live in layers no Server pointer reaches
    // (AgentProcess, Orchestrator::run_git).
    //
    // Same discipline as ActivityMarker: the registry's own mutex is held
    // only for a map insert/erase/copy, never across I/O or while holding
    // anything else, so the watchdog's snapshot() can never block on the
    // work it watches. Unlike ActivityMarker, many spans may be in flight
    // at once across threads (concurrent route sweeps, nested
    // UnlockForSlowIo -> AgentProcess::wait on one thread), so each gets
    // its own id.
    //
    // `budget` is how long the span is EXPECTED to run: the watchdog
    // judges it against budget + threshold, so a deliberately long wait
    // (build wait up to its own timeout, a bounded child wait) is silent
    // until it overruns its own promise.
    class SlowIoSpans
    {
    public:
        struct Info
        {
            std::uint64_t id = 0;
            std::string label;
            std::string site;
            std::chrono::steady_clock::time_point since;
            std::chrono::milliseconds budget{0};
            std::thread::id tid;
        };

        [[nodiscard]] std::uint64_t begin(std::string label, std::string site, std::chrono::milliseconds budget);
        void set_budget(std::uint64_t id, std::chrono::milliseconds budget);
        void end(std::uint64_t id);
        [[nodiscard]] std::vector<Info> snapshot() const;

    private:
        mutable std::mutex mutex_;
        std::uint64_t next_id_ = 1;
        std::map<std::uint64_t, Info> spans_;
    };

    [[nodiscard]] SlowIoSpans& slow_io_spans();

    // RAII registration in slow_io_spans(). Non-copyable, non-movable —
    // a span belongs to the scope that opened it.
    class ScopedSlowIoSpan
    {
    public:
        explicit ScopedSlowIoSpan(
            std::string label, std::chrono::milliseconds budget = std::chrono::milliseconds{0}, CallSiteLabel site = {})
            : id_(slow_io_spans().begin(std::move(label), site.value(), budget))
        {
        }
        ~ScopedSlowIoSpan()
        {
            slow_io_spans().end(id_);
        }
        ScopedSlowIoSpan(const ScopedSlowIoSpan&) = delete;
        ScopedSlowIoSpan& operator=(const ScopedSlowIoSpan&) = delete;

        void set_budget(std::chrono::milliseconds budget)
        {
            slow_io_spans().set_budget(id_, budget);
        }

    private:
        std::uint64_t id_;
    };

    // A process-global progress
    // tripwire. Every genuinely periodic thread (census refresh,
    // transcript drain, periodic backup, worktree reap, main.cpp's
    // heartbeat) registers a slot for its own lifetime and tick()s it
    // every time its interruptible sleep wakes; the hang watchdog alarms
    // when a slot's last tick is older than max(3 x cadence, threshold).
    // tick()/set_cadence() are lock-free atomics — a periodic thread
    // never touches the registry mutex after registering. The registry
    // mutex (register/unregister/snapshot) is held only for a vector
    // push/erase/copy.
    class ProgressTripwire
    {
    public:
        struct Slot
        {
            std::string name;
            std::atomic<long long> cadence_ms{0};
            std::atomic<long long> last_tick_ns{0}; // steady_clock::now().time_since_epoch()
        };

        struct Info
        {
            std::string name;
            std::chrono::milliseconds cadence{0};
            std::chrono::steady_clock::time_point last_tick;
            const void* identity = nullptr; // the Slot's own address — stable for its registration
        };

        [[nodiscard]] std::shared_ptr<Slot> register_slot(std::string name, std::chrono::milliseconds cadence);
        void unregister_slot(const std::shared_ptr<Slot>& slot);
        [[nodiscard]] std::vector<Info> snapshot() const;

    private:
        mutable std::mutex mutex_;
        std::vector<std::shared_ptr<Slot>> slots_;
    };

    [[nodiscard]] ProgressTripwire& progress_tripwire();

    // RAII slot in progress_tripwire(): registered (and ticked once — a
    // freshly started thread is not "stale") on construction, removed on
    // destruction. Construct it INSIDE the thread function so it lives
    // exactly as long as the loop does.
    class ScopedProgressSlot
    {
    public:
        ScopedProgressSlot(std::string name, std::chrono::milliseconds cadence);
        ~ScopedProgressSlot();
        ScopedProgressSlot(const ScopedProgressSlot&) = delete;
        ScopedProgressSlot& operator=(const ScopedProgressSlot&) = delete;

        void tick() noexcept;
        void set_cadence(std::chrono::milliseconds cadence) noexcept;

    private:
        std::shared_ptr<ProgressTripwire::Slot> slot_;
    };

    // The escalation from "a periodic
    // thread has stopped ticking" to "stop this daemon so the record is
    // bounded". The hang watchdog lives in kaarne_mcp; the
    // shutdown source (main.cpp's request_daemon_stop) lives in the
    // executable — so main.cpp registers a plain function pointer here
    // and the watchdog calls through it. Lock-free (one atomic pointer).
    // Only ever invoked when hang_exit_after_seconds is enabled
    // (RootsConfig; default OFF).
    using HangStopHandler = void (*)(const char* reason);
    void set_hang_stop_handler(HangStopHandler handler) noexcept;
    // Calls the registered handler with `reason` and returns true, or
    // returns false when none is registered (a stdio sidecar, a test).
    [[nodiscard]] bool invoke_hang_stop_handler(const char* reason);
} // namespace kaarne::Storage
