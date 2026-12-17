// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

// Process ownership for `build` jobs (ToolsBuild.cpp/BuildJobStore). Every
// job that actually spawns a subprocess runs its own AgentProcess::wait()
// loop on a detached std::jthread (ToolsBuild.cpp's own run_build_job_in_
// background) — that thread, and ONLY that thread, owns the AgentProcess
// unique_ptr for the process's whole lifetime. `cancel`
// needs a way to reach that live handle from a COMPLETELY
// different call (the `build` tool's own action="cancel", a session-stop
// route, drain_and_reap_sessions's own reap pass) without owning it —
// this registry is that one seam, the build-job analogue of
// AgentSessionRegistry (which does the same job for agent sessions, one
// module up the same Orchestrator:: layer).
//
// Deliberately NOT AgentSessionRegistry itself, and deliberately not a
// change to ProcessSupervisor.hpp/.cpp (kill_descendant_tree/
// collect_descendant_pids are reused as they are, not modified: their
// guarded API is what this registry builds on top of via
// AgentProcess::kill()).
// A build job is not an agent_session — it has no work-graph identity of
// its own beyond build_job.job_id — so it gets its own small, single-
// purpose registry rather than being shoehorned into the session one.
//
// Ownership/lifetime discipline: `process` here is a NON-OWNING pointer —
// this registry never constructs, destroys, or extends the lifetime of
// an AgentProcess. The registering thread (run_build_job_in_background)
// must call unregister_job with the SAME Entry register_job handed back
// BEFORE its own unique_ptr<AgentProcess> is destroyed; unregister_job's
// own per-entry mutex lock (shared with cancel_if_present's) is what
// makes that hand-off race-free — see each method's own comment below.
namespace kaarne::Orchestrator
{
    class AgentProcess;

    // ======================================================================
    // The live case counter of a running test job, parsed from its log.
    // kaarne_tests.exe (tests/support/case_progress.hpp) prints
    // `[n/total] <case name>` when each case starts; a phased job's log also
    // carries `Kaarne: GATE-SLICES phase K/2 "<name>" ...` banners. The
    // newest counter AFTER the newest banner is the running phase's
    // progress; a banner with no counter after it yet is "phase started,
    // nothing done" (has_counter=false) -- a finished phase's stale counter
    // is never shown for the next one.
    // ======================================================================
    struct CaseProgress
    {
        std::string phase;       // "concurrent" | "exclusive" | "" (no banner: whole-suite job)
        bool has_counter = false;
        int done = 0;            // n of the newest `[n/total]` line
        int total = 0;
    };

    // Folds `text` -- COMPLETE lines only (each ending in '\n') -- into
    // `progress`. Pure; tests feed it fixture logs.
    void scan_case_progress(std::string_view text, CaseProgress& progress);

    // phaseEtaSec: `per_case_sec` (median seconds per case, from the phase-
    // level history) x the cases still to run, rounded; nullopt when there is
    // no per-case figure or no counter yet. Never negative.
    [[nodiscard]] std::optional<int> case_phase_eta_sec(std::optional<double> per_case_sec, int total, int done);

    // The median of `values` (nullopt when empty) -- the history reducer for
    // per-case seconds.
    [[nodiscard]] std::optional<double> median_of(std::vector<double> values);

    class BuildJobRegistry
    {
    public:
        // One process-wide instance — mirrors AgentSessionRegistry's own
        // "one true registry per process" shape, just without needing a
        // Server-owned member: nothing about this registry's own state
        // (a job_id -> live-process map) is per-request or per-Server,
        // and every caller (ToolsBuild.cpp, ToolsOrchestrator.cpp,
        // ApiRoutes.cpp) reaches it identically regardless of which of
        // those layers it's called from.
        [[nodiscard]] static BuildJobRegistry& instance();

        struct Entry
        {
            // Guards `process` below — held for the FULL duration of a
            // cancel_if_present() call (including its own process->kill()),
            // and again (separately) by unregister_job when it clears
            // `process` to nullptr right before the owning thread destroys
            // the real AgentProcess. Because both hold this SAME mutex,
            // "clear the pointer" and "read the pointer and call kill()
            // through it" can never interleave: either cancel_if_present
            // sees a live, genuinely-still-valid pointer and finishes its
            // whole kill() call before unregister_job's clear can proceed,
            // or unregister_job's clear already ran and cancel_if_present
            // sees nullptr — never a torn, mid-destruction pointer.
            std::mutex mutex;
            AgentProcess* process = nullptr;
            // Set by cancel_if_present (under `mutex`, alongside the
            // process pointer check), read by the job's own background
            // thread (via the SAME shared_ptr<Entry> register_job handed
            // it — never a second registry lookup) after its wait() loop
            // observes a real exit, to tell "the operator asked for this"
            // apart from an ordinary succeeded/failed exit. Atomic (not
            // guarded by `mutex` on the READ side): the reading thread
            // must NOT take `mutex` itself for this one plain flag check —
            // doing so could deadlock against a concurrent cancel_if_
            // present call already holding it while blocked inside its own
            // process->kill() (which can run for real wall-clock time).
            std::atomic<bool> cancel_requested{false};
            // Why the cancel
            // happened ("session-deleted", "session-ended", ...; "" = an
            // ordinary action="cancel"/shutdown/linger kill). Written ONLY
            // by the FIRST cancel_if_present call (under `mutex`, strictly
            // BEFORE cancel_requested flips true) and never again, so the
            // job thread may read it without `mutex` once it has observed
            // cancel_requested == true (the atomic store/load orders it).
            std::string cancel_reason;
            // A
            // PHASED job (concurrent phase, then the exclusive phase under
            // the gate lock) runs several processes one after another under
            // ONE registration: `process` is attached per step
            // (attach_process) and detached between steps, when it is
            // legitimately null while the job is still alive (waiting for
            // the gate lock). `spans_steps` tells cancel_if_present that a
            // null process then means "between steps -- flag it", not "torn
            // down". `closed` is set by unregister_job, under `mutex`.
            bool spans_steps = false;
            bool closed = false;
        };

        // Called by run_build_job_in_background right after AgentProcess::
        // spawn succeeds, before entering its wait() loop. `process` must
        // stay valid until the matching unregister_job call. Returns a
        // shared_ptr the caller keeps for its own natural lifetime (its
        // wait loop checks ->cancel_requested after breaking out, then
        // passes the SAME shared_ptr to unregister_job) — never re-looked-
        // up by job_id, so a job_id reused after this one's own
        // unregister_job (shouldn't happen — job_id is a fresh random
        // primary key — but never assumed) can't be confused with it.
        [[nodiscard]] std::shared_ptr<Entry> register_job(const std::string& job_id, AgentProcess* process);

        // A multi-step registration (Entry::spans_steps) with
        // no process yet. The owning thread attaches each step's process
        // with attach_process (false = a cancel already landed: the caller
        // must kill the process it just spawned itself and stop) and
        // detaches it with detach_process BEFORE destroying that process.
        [[nodiscard]] std::shared_ptr<Entry> register_multi_step_job(const std::string& job_id);
        [[nodiscard]] static bool attach_process(const std::shared_ptr<Entry>& entry, AgentProcess* process);
        static void detach_process(const std::shared_ptr<Entry>& entry);

        // The in-process view of a phased job's progress for
        // `build action=status` (no DB round trip, no file I/O): the phase
        // running right now ("concurrent" | "exclusive-queued" |
        // "exclusive" | "rerun" | "") and the finished/started phase records
        // as a JSON array TEXT (ToolsBuild owns the shape; this registry
        // stays JSON-free). Never held across anything but the map access.
        struct JobPhaseState
        {
            std::string current;
            std::string detail; // why it waits, when it waits ("" otherwise)
            std::string phases_json;
        };
        void set_job_phase(const std::string& job_id, JobPhaseState state);
        void clear_job_phase(const std::string& job_id);
        [[nodiscard]] std::optional<JobPhaseState> job_phase(const std::string& job_id);

        // The newest
        // `[n/total] <case>` counter of a RUNNING test job's log, per phase,
        // read incrementally: each call reads only the bytes appended since
        // the previous call (a per-job cursor; a bounded tail window when a
        // huge burst arrived at once), never the whole file again. Cheap
        // enough for every status/wait tick. Returns the state so far
        // (has_counter=false before the first counter line of the current
        // phase). clear_job_phase() drops the job's cursor too.
        [[nodiscard]] CaseProgress poll_case_progress(const std::string& job_id, const std::filesystem::path& log_path);

        // Clears `entry->process` (under `entry->mutex`, see Entry's own
        // comment above) THEN removes job_id from the map. Safe to call
        // even if a concurrent cancel_if_present is mid-flight for this
        // exact job_id — this call simply blocks on `entry->mutex` until
        // that finishes, same as any other mutex.
        void unregister_job(const std::string& job_id, const std::shared_ptr<Entry>& entry);

        // The live-handle half of the two-tier cancel discipline (see
        // ToolsBuild.cpp's own cancel_build_job for the other half —
        // Storage::stop_build_job_by_pid, the fallback for when this
        // returns false). Looks `job_id` up (briefly holding the registry's
        // own map mutex, released before touching the entry itself), then
        // — ONLY if a live entry is still registered — sets
        // cancel_requested and calls process->kill() through it (the SAME
        // kill_descendant_tree-backed, settle-budgeted teardown
        // AgentProcess::kill()'s own header comment documents; this
        // registry never calls TerminateProcess or walks a process tree
        // itself). Returns true iff a live entry was found and kill() was
        // requested through it — false means "no live handle for this
        // job_id in THIS process," the caller's own signal to fall back to
        // the pid+image guard instead of ever guessing at a bare pid here.
        // `reason` is recorded on the Entry (see
        // Entry::cancel_reason) only by the first cancel of this job.
        [[nodiscard]] bool cancel_if_present(const std::string& job_id, std::string_view reason = {});

        // Whether `job_id` still has a registered entry in
        // THIS process (its job thread has not reached its EntryGuard yet).
        [[nodiscard]] bool has_job(const std::string& job_id);

        // Whether `job_id`'s entry holds a live child
        // process right now (false: no entry, or a multi-step job between
        // children / past its last child).
        [[nodiscard]] bool has_live_process(const std::string& job_id);

        // run_build_job_in_background's
        // own std::jthread (ToolsBuild.cpp, both the direct-start and
        // BuildJobScheduler deferred-start sites) must not be `.detach()`ed
        // at spawn — if nothing ever joined it, it could still
        // be mid-flight, about to dereference its captured raw
        // Storage::WriteQueue*, while the owning Server tore that WriteQueue
        // down. This file's own header comment above (Entry) already
        // established the "reach a live handle without owning it" pattern
        // for cancellation; track_thread/join_all_threads/cancel_all extend
        // the SAME registry to also own the job threads' own lifetime hand-
        // off — the join/cancellation hook.
        //
        // Called by run_build_job_in_background's caller right after
        // constructing the std::jthread, INSTEAD of `.detach()`. Ownership
        // of the thread object moves here; the caller keeps nothing to join
        // itself.
        void track_thread(std::jthread thread);

        // Server::~Server() calls this BEFORE write_queue_->stop_and_drain()
        // — mirrors build_profile_refresh_thread_'s own placement (Server.
        // cpp destructor comment): a still-running job thread's own
        // write_queue->submit(...).get() calls need the writer thread alive
        // to be serviced; joining any later would deadlock a job thread
        // against a writer that will never service it again. Sweeps every
        // tracked thread (moving the whole vector out under the lock first,
        // so a job thread calling track_thread for a DIFFERENT job mid-
        // sweep never blocks on this call, or vice versa) and joins each —
        // already-finished ones return immediately, still-running ones
        // block until their own wait() loop notices the process exit
        // cancel_all() (below) is what makes that prompt rather than open-
        // ended.
        //
        // Deliberately grows unbounded for the life of the process between
        // calls (there is no cheap, portable "has this jthread's function
        // already returned" query short of a second atomic flag per job) —
        // acceptable at today's build/test job volumes; not reaped until
        // shutdown. A future improvement, not needed for correctness.
        void join_all_threads();

        // Kills the live AgentProcess behind every currently-registered job
        // (the same TIER-1 path cancel_if_present already uses for one job
        // at a time, action="cancel"'s own call) so join_all_threads above
        // returns promptly at shutdown instead of blocking on a build/test
        // subprocess that could otherwise run for the whole shutdown's
        // duration. Snapshots job_ids under jobs_mutex_ then releases it
        // before calling cancel_if_present per id — same reasoning as that
        // function's own header comment on why the map mutex must never be
        // held across a process->kill() call. Best-effort: a job that
        // already went terminal between this snapshot and its own
        // cancel_if_present call is simply a no-op (that function's own
        // race tolerance).
        void cancel_all();

        // action="status"'s own machine-wide `kaarneTests[]` listing wants a
        // `sessionId` for a kaarne_tests.exe pid THIS daemon itself spawned
        // (through the `build` tool), when it can name one, without a
        // second, divergent process-tracking mechanism of its own -- this
        // reuses the SAME Job Object tracker
        // (AgentProcess::job_members()) every registered job's own live
        // handle already exposes. Walks every currently-registered job
        // (briefly holding jobs_mutex_ to snapshot the map, then each
        // entry's own `mutex` one at a time -- same discipline as
        // cancel_if_present, never the whole registry held across a
        // job_members() call), collects every live member whose image
        // basename matches `test_image` (case-insensitive; the caller
        // passes gate_lock_test_image_name() so a test never has to fight
        // the production literal), keyed by that member's own pid. A pid
        // with NO entry here is not a gap in the listing itself (the
        // caller's own machine-wide Toolhelp scan already found it) --
        // it just means no LIVE registered job in THIS process claims it
        // (a manual run outside the daemon, or a job from a prior kaarned
        // lifetime with no live AgentProcess left) -- the caller reports
        // it with no sessionId rather than guessing one.
        [[nodiscard]] std::unordered_map<long long, std::string> map_test_process_pids_to_job_ids(std::string_view test_image);

        // ------------------------------------------------------------------
        // GATE
        // WAITERS. A top-level test|all job whose scheduler slot came up
        // while the machine-wide gate-lock dir (resolve_gate_lock_dir(),
        // RootsConfig.hpp) is held by someone else stays 'queued' and
        // re-checks every gate_lock_poll_interval() (5 s) -- a TIMED wait
        // on this waiter's own condition variable, never a spin. The
        // condition variable exists so the things that must end such a
        // wait promptly can: a cancel of THIS job (cancel_gate_waiter,
        // called by ToolsBuild.cpp's cancel_build_job) and shutdown
        // (cancel_all/join_all_threads) -- without them a job queued
        // behind a 40-minute manual gate would hold Server::~Server()'s
        // join_all_threads for those 40 minutes too.
        //
        // No process, no Storage, no AgentSessionRegistry: a waiter is a
        // mutex + cv + two flags. `committed` closes the check-then-start
        // race: the job thread flips it (commit_gate_waiter) under the
        // SAME mutex cancel_gate_waiter takes, right after it created the
        // lock dir and before it spawns anything -- so a cancel either
        // lands first (the thread sees `cancelled`, gives its own lock dir
        // back and never spawns) or lands after (cancel_gate_waiter
        // returns false and the ordinary TIER 1/TIER 2 cancel of a running
        // job takes over, unchanged).
        // ------------------------------------------------------------------
        struct GateWaiter
        {
            std::mutex mutex;
            std::condition_variable cv;
            bool cancelled = false;
            bool committed = false;
        };

        // Registers `job_id` as waiting for the gate. Born already
        // cancelled while join_all_threads is draining (a job thread
        // handed a slot mid-shutdown must never start a new wait).
        [[nodiscard]] std::shared_ptr<GateWaiter> register_gate_waiter(const std::string& job_id);
        void unregister_gate_waiter(const std::string& job_id, const std::shared_ptr<GateWaiter>& waiter);

        // Cancels a job that is still WAITING for the gate (not yet
        // committed) and wakes it. True iff such a waiter existed in THIS
        // process and was cancelled by this call.
        bool cancel_gate_waiter(const std::string& job_id);

        // One timed wait: blocks up to `interval`, returning early when
        // the waiter is cancelled. Returns false when the waiter should
        // abandon (cancelled, or the registry is draining for shutdown).
        [[nodiscard]] bool wait_gate_tick(const std::shared_ptr<GateWaiter>& waiter, std::chrono::milliseconds interval);

        // See GateWaiter's own comment: false = cancelled/draining, the
        // caller must give its freshly-created lock dir back and never
        // spawn; true = committed, later cancels go through TIER 1/2.
        [[nodiscard]] bool commit_gate_waiter(const std::shared_ptr<GateWaiter>& waiter);

        // 5 s in production; a test seam
        // shortens it so the collision tests don't sleep 5 s per re-check.
        // A value <= 0 restores the default.
        [[nodiscard]] std::chrono::milliseconds gate_lock_poll_interval() const;
        void set_gate_lock_poll_interval_for_test(std::chrono::milliseconds interval);

    private:
        BuildJobRegistry() = default;

        void cancel_all_gate_waiters();

        std::mutex jobs_mutex_;
        std::unordered_map<std::string, std::shared_ptr<Entry>> jobs_;

        std::mutex threads_mutex_;
        std::vector<std::jthread> job_threads_;

        std::mutex gate_waiters_mutex_;
        std::unordered_map<std::string, std::shared_ptr<GateWaiter>> gate_waiters_;

        std::mutex phases_mutex_;
        std::unordered_map<std::string, JobPhaseState> phases_;

        // The per-job incremental log cursor behind
        // poll_case_progress (offset = bytes already folded in).
        struct CaseProgressCursor
        {
            std::uint64_t offset = 0;
            CaseProgress progress;
        };
        std::mutex case_progress_mutex_;
        std::unordered_map<std::string, CaseProgressCursor> case_progress_;
        std::atomic<bool> draining_{false};
        std::atomic<long long> gate_poll_interval_ms_{0};
    };

    // ======================================================================
    // The machine-wide
    // gate-lock DIRECTORY protocol, the daemon's half of "either mechanism,
    // one lock". The manual GATE PROTOCOL is:
    //   if mkdir <dir>; then echo "<who> ... pid=$$ winpid=$(cat /proc/$$/winpid)" > <dir>/owner.txt;
    //      <run kaarne_tests.exe>; rm -rf <dir>; else LOCK-BUSY; cat owner.txt; fi
    // and its stale rule is "owner pid dead AND no kaarne_tests.exe running
    // -> the lock is stale, remove it". Everything below speaks exactly that
    // protocol, so a manual runner and a `build` job see each other:
    //   * acquisition is ONE atomic directory creation (create_directory's
    //     own "false = already existed" answer is the whole decision --
    //     never check-then-create);
    //   * owner.txt = format_daemon_gate_lock_owner(): "daemon job <jobId>
    //     session <sid> <utc> pid=<pid> winpid=<pid>" -- the pid is the job's CHILD
    //     process while one runs (rewritten atomically, tmp+rename), and
    //     the hosting kaarne.exe's own pid between children, so the manual
    //     stale rule never sees a dead pid for a live daemon gate;
    //   * a daemon job only ever removes a dir whose owner.txt names ITS OWN
    //     job id (release_gate_lock_if_owned) -- strict if/else ownership,
    //     never a trailing unconditional rm;
    //   * reclaim_stale_gate_lock applies the manual stale rule with BOTH
    //     conditions, plus: an owner.txt that is missing (a runner between
    //     its mkdir and its echo) or carries no pid= is stale only past a
    //     60 s grace with no test image running, and a
    //     pid it cannot resolve to a Windows pid (no winpid=, not a daemon
    //     line) is UNKNOWN, never dead (see below).
    // Paths are always passed in (never resolved here) so tests drive every
    // function against their own scratch dir -- production callers pass
    // resolve_gate_lock_dir().value.
    // ======================================================================

    inline constexpr std::string_view kGateLockOwnerFileName = "owner.txt";
    // The one image name the manual stale rule checks ("no kaarne_tests.exe
    // process is running at all"). Flipped together with
    // image_rule_key's key; a test binary under any other
    // name has another key and never counts as running.
    inline constexpr std::string_view kGateLockTestImageName = "kaarne_tests.exe";

    // The image name the PRODUCTION call sites (the job thread's wait loop,
    // the daemon-startup reconcile) hand reclaim_stale_gate_lock --
    // kGateLockTestImageName unless a test overrode it. A test binary is
    // itself always a running kaarne_tests.exe, so without this seam no test
    // could ever drive the startup reconcile down its "reclaimed" path.
    // An empty name restores the default.
    [[nodiscard]] std::string gate_lock_test_image_name();
    void set_gate_lock_test_image_name_for_test(std::string name);

    // The match key for an image path's file name: ASCII lower case, a
    // trailing ".exe" dropped. Every image-name comparison (gate-lock stale
    // rule, BUILD ETIQUETTE ninja/kaarne_tests counts, foreign-load sampler,
    // test-child watch) compares through this on BOTH sides, so "ninja" and
    // "ninja.exe" -- or "kaarne_tests" and "kaarne_tests.exe" -- match alike
    // on Linux (where binaries carry no extension) and Windows.
    // The key of the test binary is the new name, kaarne_tests,
    // only; an old-named binary is not a running test binary. A stand-in a
    // test installed never matches either.
    [[nodiscard]] std::string image_rule_key(std::string_view image);

    // True when `image` (a process image path or name) and `rule_image` (the rule's
    // one name, e.g. gate_lock_test_image_name()) have the same image_rule_key.
    // The one comparison map_test_process_pids_to_job_ids and the orchestrator
    // stop-guard's tests_running share (the same POSIX ".exe"
    // bug class).
    [[nodiscard]] bool image_matches_rule_name(std::string_view image, std::string_view rule_image);

    // This process's own pid (GetCurrentProcessId / getpid).
    [[nodiscard]] long long current_process_pid();

    // "daemon job <jobId> session <sessionId or '-'> <UTC ISO-8601> pid=<pid> winpid=<pid>"
    // -- `pid` is always a native (on Windows: a Windows) pid this process
    // took from the OS itself, so winpid= repeats it explicitly:
    // every reader resolves a daemon owner's liveness from
    // winpid= exactly as it does a manual owner that supplies one.
    // A non-empty `phase` appends " phase=<phase>" (after
    // winpid=, so every pid parser below is unaffected) -- a phased job's
    // lock names the exclusive phase it is held for.
    [[nodiscard]] std::string format_daemon_gate_lock_owner(
        const std::string& job_id, const std::string& session_id, long long pid, std::string_view phase = {});

    // "daemon job <jobId> " -- how release_gate_lock_if_owned (and the
    // queueReason reader) recognise a dir this job itself owns.
    [[nodiscard]] std::string daemon_gate_lock_owner_marker(const std::string& job_id);

    // owner.txt's content, trimmed (whitespace/CR/LF). nullopt when the
    // file does not exist or cannot be read. Never throws.
    [[nodiscard]] std::optional<std::string> read_gate_lock_owner(const std::filesystem::path& dir);

    // The LAST standalone "pid=<digits>" token in `owner` (at the start or
    // after whitespace -- never the tail of "winpid="). nullopt when
    // absent/unparseable.
    [[nodiscard]] std::optional<long long> parse_gate_lock_owner_pid(std::string_view owner);

    // The LAST standalone "winpid=<digits>" token in `owner` -- the manual
    // protocol's `winpid=$(cat /proc/$$/winpid)` and every daemon owner
    // line. nullopt when absent/unparseable.
    [[nodiscard]] std::optional<long long> parse_gate_lock_owner_winpid(std::string_view owner);

    // The pid whose liveness a process snapshot can actually CONFIRM, or
    // nullopt when there is none: winpid= when present;
    // else, for a format_daemon_gate_lock_owner() line, its pid=; else (on
    // Windows) nullopt -- a bare manual "pid=$$" from Git Bash is an MSYS
    // pid, never a Windows pid, so it is UNKNOWN, never "dead". Off Windows there is no such
    // split and pid= resolves as-is.
    [[nodiscard]] std::optional<long long> resolve_gate_lock_owner_os_pid(std::string_view owner);

    // Atomic acquisition: true iff THIS call created `dir` (owner.txt is
    // then written with `owner_text`). false = it already existed (busy) or
    // could not be created -- the caller stays queued either way and never
    // touches the dir. The parent directory is created if missing.
    [[nodiscard]] bool try_create_gate_lock(const std::filesystem::path& dir, const std::string& owner_text);

    // Rewrites owner.txt via owner.txt.tmp + rename (a reader never sees a
    // half-written file). Best-effort: false on failure.
    bool write_gate_lock_owner(const std::filesystem::path& dir, const std::string& owner_text);

    // Removes `dir` iff its owner.txt contains daemon_gate_lock_owner_
    // marker(job_id). Returns true iff removed.
    bool release_gate_lock_if_owned(const std::filesystem::path& dir, const std::string& job_id);

    // Whether `pid` names a live process RIGHT NOW, judged on the pid itself
    // (OpenProcess + WaitForSingleObject(0)), never an image-name scan.
    // "No such process" (OpenProcess -> ERROR_INVALID_PARAMETER) is dead; a
    // process that exists but cannot be opened (access denied) is ALIVE --
    // the conservative answer. pid <= 0 is dead. Off Windows: kill(pid, 0).
    [[nodiscard]] bool os_process_is_alive(long long pid);

    enum class GateLockJobRelease
    {
        NotOwned,     // no dir, no owner.txt, or owner.txt does not name this job -- untouched
        OwnerAlive,   // names this job, but its recorded pid is alive (or unresolvable) -- kept
        Released,     // names this job, recorded pid dead -- removed
        RemoveFailed, // stale, but it changed under us / could not be removed -- left in place
    };

    [[nodiscard]] std::string gate_lock_job_release_label(GateLockJobRelease result);

    // The finalisation a job's OWN thread normally performs (GateLockHold::
    // release) when that thread -- or the whole process hosting it -- is
    // gone: a session's `build` jobs run inside that session's nested stdio
    // kaarne.exe, so deleting/stopping the session kills the job thread with
    // it and nothing ever released the lock. The
    // cancel path (ToolsBuild.cpp cancel_build_job) calls this after the
    // job's row is terminal. Removes `dir` ONLY when owner.txt contains
    // daemon_gate_lock_owner_marker(job_id) AND the pid it names
    // (resolve_gate_lock_owner_os_pid) is confirmed dead by
    // os_process_is_alive -- a live host between children (owner pid = the
    // hosting kaarne.exe) or a live gate-rerun child keeps it. Same rename-
    // aside + re-verify removal as reclaim_stale_gate_lock, so a dir re-taken
    // in between is put back, never deleted. Every decision except NotOwned
    // is appended to the shared server.log.
    GateLockJobRelease release_gate_lock_if_owned_by_dead_job(const std::filesystem::path& dir, const std::string& job_id);

    enum class GateLockStaleCheck
    {
        Absent,           // no lock dir at all
        NoOwnerRecord,    // owner.txt missing or without pid= and the lock younger than kUnparseableGateLockOwnerGrace (or owner.txt unreadable) -- kept
        OwnerAlive,       // the recorded pid is a live process
        TestImageRunning, // pid dead, but a `test_image` process is running
        Reclaimed,        // pid dead AND no `test_image` process -- the dir was removed
        RemoveFailed,     // stale, but it changed under us / could not be removed -- left in place
        UnresolvedOwnerRecent, // owner pid UNKNOWN (resolve_gate_lock_owner_os_pid nullopt) and owner.txt younger than kUnresolvedGateLockStaleAge -- kept
    };

    // How old an UNKNOWN-pid lock
    // (resolve_gate_lock_owner_os_pid nullopt: a manual "pid=$$" with no
    // winpid=) must be before it can be reclaimed at all. Its pid can
    // never be confirmed dead, so only age (plus "no test image running")
    // may call it stale -- far past any real manual gate, so a live manual
    // holder between its mkdir and its kaarne_tests.exe launch, or between
    // that exit and its own rm -rf, is never taken over. The age is 60
    // minutes.
    inline constexpr std::chrono::minutes kUnresolvedGateLockStaleAge{60};

    // An owner.txt with NO pid=/winpid= token at all (empty, NUL-filled after
    // a power loss, truncated, garbage) or a lock dir with no owner.txt is a
    // DEAD holder once the lock is this old and no test image runs: every
    // legitimate holder (daemon job, `gate take`, the manual protocol) writes
    // owner.txt with a pid= within milliseconds of its mkdir. The lock's age
    // is the YOUNGER of the dir's and owner.txt's mtimes (unreadable =
    // recent, never reclaimed); an owner.txt that exists but cannot be read
    // is never judged at all.
    inline constexpr std::chrono::seconds kUnparseableGateLockOwnerGrace{60};

    // True when `owner` carries a pid= or winpid= token (the only thing any
    // stale rule can judge). False for "", NUL bytes, any pid-less text.
    [[nodiscard]] bool gate_lock_owner_parses(std::string_view owner);

    // How every reader renders an owner line: as-is when it parses,
    // "<unparseable, N bytes>" otherwise (never raw NULs/garbage in JSON,
    // queueReasons or logs).
    [[nodiscard]] std::string gate_lock_owner_display(std::string_view owner);

    // What reclaim_stale_gate_lock removed, when it returned Reclaimed.
    struct GateLockReclaimInfo
    {
        bool unparseable_owner = false; // owner.txt missing or without any pid token
        bool owner_missing = false;     // no owner.txt in the dir at all
        std::uintmax_t owner_bytes = 0; // owner.txt's raw size (unparseable only)
        long long age_sec = 0;          // the lock age judged (unparseable only)
        // "gate lock reclaimed: unparseable owner (<N> bytes, age <s>s)" /
        // "gate lock reclaimed: unparseable owner (missing owner.txt, age <s>s)" /
        // "gate lock reclaimed: owner pid <p> dead, no <image> running" --
        // the line appended to server.log and kept in the reclaim record.
        std::string message;
    };

    // The cross-process record of the LAST reclaim:
    // `<gate_lock_dir>.last-reclaim` (a file beside the dir, like .queue /
    // .slots), rewritten tmp+rename by every Reclaimed decision. `build
    // status` shows it (gateLock.lastReclaim); the next job that takes the
    // lock claims it once and writes the line into its own log.
    struct GateLockReclaimRecord
    {
        std::string at;          // UTC ISO-8601 of the reclaim
        std::string message;     // GateLockReclaimInfo::message
        std::string reported_to; // the job id that wrote it into its log; "" = not yet
    };
    [[nodiscard]] std::filesystem::path gate_lock_reclaim_record_path(const std::filesystem::path& gate_lock_dir);
    [[nodiscard]] std::optional<GateLockReclaimRecord> read_gate_lock_reclaim_record(const std::filesystem::path& gate_lock_dir);
    // The record's message if no job reported it yet (then marked reported
    // to `job_id`); nullopt otherwise. Called only by the job that just
    // acquired the lock, so there is one claimer at a time.
    [[nodiscard]] std::optional<std::string> claim_unreported_gate_lock_reclaim(const std::filesystem::path& gate_lock_dir, const std::string& job_id);

    // True when `owner` is a line format_daemon_gate_lock_owner() wrote
    // ("daemon job <jobId> session ..."); false for every manual owner.
    [[nodiscard]] bool is_daemon_gate_lock_owner(std::string_view owner);

    [[nodiscard]] std::string gate_lock_stale_check_label(GateLockStaleCheck check);

    // The manual stale rule, both halves, one process snapshot. The owner's
    // pid is RESOLVED first (resolve_gate_lock_owner_os_pid):
    //   * resolved -> removed ONLY when that pid is not a live process AND no
    //     process named `test_image` is running;
    //   * UNKNOWN (bare manual pid=$$) -> never "dead": removed ONLY when
    //     owner.txt is at least kUnresolvedGateLockStaleAge old AND no
    //     `test_image` process is running (and, conservatively, the raw pid=
    //     value is not by chance a live process either -- OwnerAlive then);
    //     otherwise UnresolvedOwnerRecent. An unreadable mtime is "recent".
    // `test_image` is matched case-insensitively on the file name only. Every
    // decision other than Absent is appended to the shared server.log with
    // the owner line it was judged on (a repeat of the same decision for the
    // same dir+owner is logged once per process, not every poll). The
    // removal first renames the dir to a unique sibling and re-verifies the
    // owner text there, so a dir re-taken by someone else between the check
    // and the removal is renamed back instead of deleted. `test_image` is a
    // parameter only so tests can prove both halves (a test binary is itself
    // always a running kaarne_tests.exe).
    //   * An UNPARSEABLE owner (owner.txt missing, or no pid=/
    //     winpid= token) is removed ONLY when the lock is at least
    //     kUnparseableGateLockOwnerGrace old AND no `test_image` process is
    //     running (NoOwnerRecord / TestImageRunning otherwise); the removal
    //     re-checks the renamed copy's owner AND age, so a dir freshly
    //     re-created in between is put back. `info` (optional) is filled on
    //     Reclaimed; every reclaim also rewrites the reclaim record.
    [[nodiscard]] GateLockStaleCheck reclaim_stale_gate_lock(
        const std::filesystem::path& dir, std::string_view test_image = kGateLockTestImageName, GateLockReclaimInfo* info = nullptr);

    // Gives " -- stale (owner pid dead)" when `owner` resolves to an OS
    // pid (resolve_gate_lock_owner_os_pid) that os_process_is_alive says is
    // gone; "" otherwise (live, or unresolvable -- an UNKNOWN pid is never
    // called dead). Reporting only: whether the lock is actually reclaimed
    // is still reclaim_stale_gate_lock's dual rule.
    [[nodiscard]] std::string gate_lock_owner_stale_note(std::string_view owner);

    enum class ManualGateRelease
    {
        Absent,       // no lock dir -- nothing to do
        NoOwnerRecord, // owner.txt missing/empty -- ownership cannot be verified, untouched
        DaemonOwner,  // a daemon job's lock -- never released by hand, untouched
        NotOwner,     // owner.txt does not start with the given owner text -- untouched
        Released,     // owner.txt started with it -- removed
        RemoveFailed, // it changed under us / could not be renamed or removed -- left in place
    };

    // `kaarne.exe gate release --owner "<who>"` (AdminCli run_gate): removes
    // `dir` only when owner.txt starts with `who` followed by end-of-line or
    // whitespace (the `gate take` owner line is "<who> <utc> pid=..."), and
    // never a daemon job's lock. Same rename-aside + re-verify removal as
    // reclaim_stale_gate_lock, so a dir re-taken between the check and the
    // removal is renamed back, never deleted. `owner_out` (optional) gets
    // the owner line judged. Every decision except Absent goes to server.log.
    [[nodiscard]] ManualGateRelease release_manual_gate_lock(
        const std::filesystem::path& dir, std::string_view who, std::string* owner_out = nullptr);

    // ======================================================================
    // The machine-wide
    // TICKET LEDGER in front of the gate-lock dir. Before this, every waiter
    // (a `build` job in any nested kaarne.exe, a bare operator's job, a manual
    // runner) re-tried the mkdir on its own clock, so the lock went to
    // whoever polled first after it freed -- a queued job could starve.
    //
    // Shape: `<gate_lock_dir>.queue/` (gate_ticket_dir), one file per waiter,
    // named `<key>-<pid>-<nonce>.ticket`, written tmp+rename (a lister only
    // ever sees whole files). key = queuedAt as 17 UTC digits
    // yyyymmddHHMMSSmmm (gate_ticket_key_from_utc) -- a daemon job's own
    // build_job.queued_at, a manual `gate take`'s "now". Order = (key, file
    // name). Content = one owner line ending "pid=<p> winpid=<p> start=<t>"
    // (start = the holder's OS creation time, the pid-reuse guard).
    //
    // Invariants: (I1) no ticket -> no lock: a waiter may create the lock
    // dir only while its own ticket is the HEAD (lowest live ticket); (I2) a
    // dead holder never blocks: every lister may prune a ticket whose holder
    // is gone (gate_ticket_holder_state); (I3) a legacy raw-mkdir holder is
    // never broken -- the lock-dir stale rule above is unchanged.
    //
    // Dead-ticket rule: dead iff the recorded pid is CONFIRMED gone, or is a
    // live process whose creation time differs from start= (pid reuse).
    // Unknown (access denied, no start=) = alive. A complete but unparseable
    // ticket is dropped only once older than kUnresolvedGateLockStaleAge --
    // the lock rule's own unknown-pid age half. Deliberately NOT the lock
    // rule's "AND no kaarne_tests.exe running" half: that half exists because
    // a LOCK owner's pid may be a shell whose child test process is the real
    // holder; a ticket holder never owns a test process, and requiring it
    // would let a dead head ticket block the queue whenever any
    // kaarne_tests.exe runs -- the exact starvation (I2) forbids.
    // ======================================================================

    inline constexpr std::string_view kGateTicketSuffix = ".ticket";

    // Every waiter touches its own ticket on every tick (<= 5 s apart); a
    // ticket not touched for this long is dropped even though its pid lives
    // (a leaked or wedged waiter must not block the queue for good). A
    // waiter that was merely slow re-creates it with the SAME key.
    inline constexpr std::chrono::seconds kGateTicketHeartbeatStaleAge{120};

    // `<gate_lock_dir>.queue` -- a sibling of the lock dir, so every scratch
    // gate dir (KAARNE_GATE_LOCK_DIR) gets a scratch queue by construction.
    [[nodiscard]] std::filesystem::path gate_ticket_dir(const std::filesystem::path& gate_lock_dir);

    // "2026-09-27T18:15:03.123Z" (build_job.queued_at) -> "20260927181503123":
    // the digits, right-padded with '0' / truncated to 17. Empty when the
    // text has fewer than 14 digits (not a timestamp).
    [[nodiscard]] std::string gate_ticket_key_from_utc(std::string_view iso_utc);

    // Now (UTC, ms) as a key, plus the matching ISO text.
    [[nodiscard]] std::string gate_ticket_key_now();
    [[nodiscard]] std::string utc_now_iso_millis();

    // This process's own creation time in the same units
    // TrackedProcess::start_time uses (FILETIME as u64 on Windows); 0 when
    // unavailable.
    [[nodiscard]] unsigned long long current_process_start_time();

    // The parent pid of this process (Toolhelp), or nullopt.
    [[nodiscard]] std::optional<long long> current_parent_process_pid();

    enum class GateTicketHolder
    {
        Alive,
        Dead,
        Unknown, // treated as alive
    };

    // Confirmed-dead check for one (pid, start) pair -- see the rule above.
    [[nodiscard]] GateTicketHolder gate_ticket_holder_state(long long pid, unsigned long long start_time);

    struct GateTicket
    {
        std::filesystem::path path;
        std::string key;
        std::string owner; // the whole line
        std::optional<long long> pid;
        unsigned long long start_time = 0;
        bool daemon = false;              // "daemon job <id> ..."
        std::string job_id;               // daemon tickets only
        std::string session_id;           // daemon tickets only ("-" -> "")
        std::string action;               // daemon tickets only
        std::string queued_at;            // queuedAt= value
        std::string phase;                // phase= value ("" = a whole-suite waiter)
    };

    // "daemon job <jobId> session <sid> action=<a> queuedAt=<iso>" -- the
    // ticket owner text for a build job (pid/winpid/start are appended by
    // create_gate_ticket). A non-empty `phase` adds
    // " phase=<phase>" (a phased job queues only for its exclusive phase).
    [[nodiscard]] std::string format_daemon_gate_ticket_owner(const std::string& job_id, const std::string& session_id, const std::string& action,
        const std::string& queued_at, std::string_view phase = {});

    // Parses one ticket file's content (+ its path/key from the file name).
    [[nodiscard]] GateTicket parse_gate_ticket(const std::filesystem::path& path, std::string_view content);

    // Creates `<key>-<pid>-<nonce>.ticket` in `ticket_dir` (created if
    // missing) with `owner_text + " pid=<pid> winpid=<pid> start=<start>"`.
    // `pid`/`start` default to this process. Returns the path, or nullopt
    // when it could not be written.
    [[nodiscard]] std::optional<std::filesystem::path> create_gate_ticket(const std::filesystem::path& ticket_dir, const std::string& key,
        const std::string& owner_text, std::optional<long long> pid = std::nullopt, std::optional<unsigned long long> start_time = std::nullopt);

    // Every ticket in `ticket_dir`, sorted (key, file name). With `prune`,
    // tickets whose holder is Dead (or unparseable and older than
    // kUnresolvedGateLockStaleAge) are removed from disk AND from the result
    // (each drop logged once to server.log); `keep` (if non-empty) is never
    // pruned -- the caller's own ticket.
    [[nodiscard]] std::vector<GateTicket> list_gate_tickets(
        const std::filesystem::path& ticket_dir, bool prune, const std::filesystem::path& keep = {});

    // 1-based position of `own` in `tickets` (compared by file name), or 0.
    [[nodiscard]] int gate_ticket_position(const std::vector<GateTicket>& tickets, const std::filesystem::path& own);

    // How many tickets sort strictly before a ticket with this key (a key
    // tie sorts the other ticket first unless `own` names it). The machine-
    // wide position of a waiter with that key is this + 1.
    [[nodiscard]] int gate_tickets_ahead_of_key(
        const std::vector<GateTicket>& tickets, const std::string& key, const std::filesystem::path& own = {});

    // RAII: one waiter's ticket. The destructor removes the file. ensure()
    // re-creates it (same key -> same place) if something pruned it.
    class GateTicketHold
    {
    public:
        GateTicketHold() = default;
        GateTicketHold(std::filesystem::path ticket_dir, std::string key, std::string owner_text);
        ~GateTicketHold();
        GateTicketHold(const GateTicketHold&) = delete;
        GateTicketHold& operator=(const GateTicketHold&) = delete;

        // true when a ticket file exists (creating it again if needed).
        bool ensure();
        void release();
        [[nodiscard]] bool active() const { return active_; }
        [[nodiscard]] const std::filesystem::path& path() const { return path_; }
        [[nodiscard]] const std::filesystem::path& dir() const { return dir_; }
        [[nodiscard]] const std::string& key() const { return key_; }

    private:
        std::filesystem::path dir_;
        std::string key_;
        std::string owner_text_;
        std::filesystem::path path_;
        bool active_ = false;
    };

    // The head's re-check cadence: min(500 ms, gate_lock_poll_interval()).
    [[nodiscard]] std::chrono::milliseconds gate_head_poll_interval();
    // A non-head's cheap re-check cadence: min(1 s, gate_lock_poll_interval()).
    [[nodiscard]] std::chrono::milliseconds gate_waiter_poll_interval();

    // The manual `kaarne.exe gate take` loop (AdminCli) -- also what tests use
    // as a cross-process / fast-re-submitter waiter. Takes a ticket, waits
    // until it is the head AND the lock dir can be created, creates it with
    // `lock_owner_text` and drops the ticket. `key` empty = now.
    struct GateTakeOptions
    {
        std::filesystem::path gate_dir;
        std::string lock_owner_text;
        std::string ticket_owner_text;
        std::string key;
        std::chrono::milliseconds timeout{std::chrono::minutes(9)};
        std::string test_image = std::string(kGateLockTestImageName); // for the unchanged lock stale rule
        // Optional: polled every tick; true = give up (Cancelled).
        std::function<bool()> cancelled;
        // Optional: called when the position changes (1 = you are next).
        std::function<void(int position, int total, const std::string& head_owner)> on_position;
    };
    enum class GateTakeResult
    {
        Acquired,
        TimedOut,
        Cancelled,
        Unavailable, // the ticket could not be written
    };
    [[nodiscard]] GateTakeResult take_gate_lock_fifo(const GateTakeOptions& options);

    // ======================================================================
    // machine-wide
    // CONCURRENT-PHASE SLOTS: the reader half of a reader/writer lock whose
    // writer half is the gate-lock dir above.
    //
    // A phased test job runs its concurrent-safe phase (no gate lock) while
    // holding one slot: `<gate_lock_dir>.slots/slot-<i>.slot`, i in
    // [0, capacity), created with an EXCLUSIVE create (CREATE_NEW / O_EXCL)
    // -- the file name is the whole decision, like the lock dir's mkdir.
    // Content = owner line + " pid=<p> winpid=<p> start=<t>" (the ticket
    // format; parse_gate_ticket reads it).
    //
    // Rules (writer preference, so an exclusive phase is never starved):
    //   * a READER takes a slot only while the gate-lock dir does not exist
    //     AND no live ticket is queued; it re-checks both AFTER creating its
    //     slot and gives the slot back if either appeared (reader order:
    //     slot, then check; writer order: lock, then count -- one of the two
    //     always sees the other);
    //   * a WRITER (the exclusive phase) takes its ticket and the lock dir
    //     exactly as take_gate_lock_fifo does, then DRAINS: it spawns nothing until no
    //     live slot remains (scope=cases and touched-exclusive
    //     drain FIRST on their priority ticket, take the lock only when clear,
    //     count once more under it and give it back if a reader got in);
    //   * a slot whose holder is dead (pid gone / start mismatch) is pruned
    //     by any lister; an unparseable one only once older than
    //     kUnresolvedGateLockStaleAge. No heartbeat: the holder is the
    //     hosting kaarne.exe, alive for as long as the phase runs.
    // ======================================================================

    inline constexpr std::string_view kGateSlotSuffix = ".slot";

    // `<gate_lock_dir>.slots` -- a sibling, so a scratch gate dir gets a
    // scratch slot dir by construction.
    [[nodiscard]] std::filesystem::path gate_slot_dir(const std::filesystem::path& gate_lock_dir);

    // The machine-wide WEB-TEST slots: the same
    // exclusive-create slot files, in their own sibling dir
    // `<gate_lock_dir>.web-slots`, named `web-slot-<i>.slot`, i in
    // [0, resolve_web_test_concurrency()). Taken by every web run (a `webtest`
    // job and the `web` phase of test/all/scoped jobs) for the node run only;
    // no gate lock is involved and the exclusive phase never drains them.
    inline constexpr std::string_view kWebSlotPrefix = "web-slot-";
    [[nodiscard]] std::filesystem::path web_slot_dir(const std::filesystem::path& gate_lock_dir);

    // "daemon job <jobId> session <sid> action=<a> phase=<phase>" ("concurrent" for the gate slots, "web" for a web slot).
    [[nodiscard]] std::string format_daemon_gate_slot_owner(
        const std::string& job_id, const std::string& session_id, const std::string& action, std::string_view phase = "concurrent");

    // Every slot file in `slot_dir` (sorted by name), parsed with
    // parse_gate_ticket. With `prune`, dead/abandoned ones are removed from
    // disk and from the result (each drop logged once to server.log).
    [[nodiscard]] std::vector<GateTicket> list_gate_slots(const std::filesystem::path& slot_dir, bool prune);

    // RAII: one held slot; the destructor gives it back.
    class GateSlotHold
    {
    public:
        GateSlotHold() = default;
        ~GateSlotHold();
        GateSlotHold(const GateSlotHold&) = delete;
        GateSlotHold& operator=(const GateSlotHold&) = delete;

        // One attempt: prunes dead slots, then tries <prefix>0 .. <prefix>(capacity-1)
        // ("slot-" by default, kWebSlotPrefix for the web slots) with an
        // exclusive create. True = a slot is held (path()).
        bool try_acquire(const std::filesystem::path& slot_dir, int capacity, const std::string& owner_text, std::string_view prefix = "slot-");
        void release();
        [[nodiscard]] bool held() const { return !path_.empty(); }
        [[nodiscard]] const std::filesystem::path& path() const { return path_; }

    private:
        std::filesystem::path path_;
    };

    // Why a reader may NOT start its concurrent phase right now (empty =
    // it may): the gate-lock dir exists (someone runs an exclusive phase or
    // a whole-suite gate), or a live ticket is queued for it.
    [[nodiscard]] std::string gate_reader_block_reason(const std::filesystem::path& gate_lock_dir);

    // ======================================================================
    // A SCOPED (light) job's two waits.
    //
    // FIFO READER: the scoped quick step queues as a reader WITH its own
    // ticket (key = its row's queued_at, phase=quick) and yields only to the
    // gate lock and to tickets OLDER than its own (an older writer, or an
    // older reader) -- never to a full gate's exclusive ticket queued after
    // it. Its own ticket keeps a younger writer from becoming head (and so
    // from taking the lock) until the reader holds its slot; the reader
    // then drops the ticket and the writer takes the lock and DRAINS it as
    // usual. Exclusivity is untouched: it rests on the lock-then-drain /
    // slot-then-recheck order above, never on the ticket rule, which only
    // decides who goes first. `own_key` empty = the unchanged rule (any
    // live ticket blocks); `own_ticket` is never counted against itself.
    // A FULL gate's concurrent phase is the same FIFO reader
    // (phase=concurrent ticket, key = its row's queued_at) -- unticketed it
    // yielded to every ticket and starved while the queue never emptied.
    [[nodiscard]] std::string gate_reader_block_reason(
        const std::filesystem::path& gate_lock_dir, std::string_view own_key, const std::filesystem::path& own_ticket = {});

    // PRIORITY WRITER: the touched-exclusive step's ticket key -- "0" + the
    // row's key. Every timestamp key starts with a year digit >= 1, so it
    // sorts ahead of every ordinary ticket (string order, the only thing
    // any kaarne.exe compares, older binaries included), and in queued_at order
    // among priority tickets. It still waits for the CURRENT holder and
    // still drains: only the queue order changes, never the exclusivity.
    inline constexpr std::string_view kGatePriorityKeyPrefix = "0";
    [[nodiscard]] std::string gate_priority_ticket_key(std::string_view key);
} // namespace kaarne::Orchestrator
