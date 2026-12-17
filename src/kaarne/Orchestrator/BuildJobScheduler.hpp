// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <utility>

// "The queue IS the lock": the machine-wide .gate-lock (a
// single machine-wide mkdir-based lock file every gate run used to
// contend for, one lock for every repo/action combined) is retired: the
// `build` tool now ignores it entirely. In its place: an IN-DAEMON, PER-REPO,
// PER-CLASS queue. Two independent knobs (RootsConfig.hpp's own
// test_concurrency/build_concurrency) bound how many `test`
// jobs, and separately how many configure|build|all jobs, for the SAME
// repo may be running at once -- a `test` job never queues behind a
// `build` job, even for the same repo (they're two entirely separate
// buckets, see BuildJobClass below), and a job for one repo never queues
// behind a job for a different repo (buckets are keyed by repo too).
//
// Deliberately the same non-owning, process-wide-singleton, "this class
// knows nothing about AgentProcess/Storage/ToolsBuild.cpp's own job
// shape" design as BuildJobRegistry (same directory):
// ToolsBuild.cpp hands this class a plain job_id plus a `start` closure
// that already captures everything (the WriteQueue pointer, the
// BuildJobSpawnContext, the real spawn call) it needs to actually run the
// job; this class only ever decides WHEN that closure runs, never HOW.
namespace kaarne::Orchestrator
{
    // "a test job on a repo waits while another test job on
    // the SAME repo is running (test_concurrency)... configure|build jobs
    // share build_concurrency" -- Test and Build are the only two
    // classes. `action="all"` (configure+build+test run together as ONE
    // kaarne-build.bat/.sh invocation, this codebase's own existing mode)
    // is scheduled as Build, per the task body's own "configure|build
    // jobs share build_concurrency" wording -- only a plain `action=
    // "test"` job is ever Test-class (see ToolsBuild.cpp's own
    // job_class_for_action).
    //
    // A third class, `Web`, for `action=webtest`
    // (the profile's web test command, a ~2 s `node --test` run). Its own
    // bucket and its own capacity (RootsConfig.hpp's resolve_web_test_
    // concurrency), so a web job never queues behind a `test` or a `build`
    // job and never holds a slot either of them needs.
    enum class BuildJobClass
    {
        Test,
        Build,
        Web,
    };

    class BuildJobScheduler
    {
    public:
        // One process-wide instance -- mirrors BuildJobRegistry::
        // instance()'s own shape exactly, for the same reason: nothing
        // about this scheduler's own state (a (class, repo-key) -> bucket
        // map) is per-request or per-Server.
        [[nodiscard]] static BuildJobScheduler& instance();

        struct QueuedEntry
        {
            std::string job_id;
            // Spawns this job's own background thread (ToolsBuild.cpp's
            // own run_build_job_in_background, wrapped in a detached
            // std::jthread by the closure itself) -- called with NO lock
            // of this class's own held, either synchronously inside
            // try_start_or_enqueue (a slot was free right away) or later
            // from release_slot (a slot just freed up, on whatever thread
            // the finishing job's own run_build_job_in_background is
            // running on). Never called more than once for a given entry,
            // never silently dropped once accepted here.
            std::function<void()> start;
        };

        // Always takes ownership of `entry`. Under this scheduler's own
        // internal mutex (held only for the bookkeeping decision itself,
        // never across entry.start()): if the (cls, key) bucket's own
        // occupied-slot count is below `capacity`, occupies one slot and
        // returns true -- entry.start() is then invoked (AFTER the
        // internal mutex is released) before this call returns. Otherwise
        // appends `entry` to the (cls, key) FIFO and returns false
        // without ever invoking anything -- see release_slot for when it
        // eventually runs, and remove_from_queue for how a cancel keeps
        // it from ever running at all.
        //
        // `capacity` is read fresh by the CALLER every time it calls this
        // (RootsConfig.hpp's own resolve_test_concurrency/resolve_build_
        // concurrency, env > config.json > default) -- this class caches
        // nothing about it, by design, so a config change takes effect
        // for the very next scheduling decision without a daemon restart.
        // A `capacity` below 1 (should never happen -- RootsConfig.hpp's
        // own resolvers never produce one, but a corrupt config.json is
        // always possible) is floored to 1 here, never allowed to wedge a
        // whole repo/class permanently: a bucket that could never start
        // anything would be indistinguishable from a silent hang to
        // anyone waiting on it.
        bool try_start_or_enqueue(BuildJobClass cls, const std::string& key, QueuedEntry entry, int capacity);

        // A running slot for (cls, key) has just been vacated -- the job
        // that held it reached a terminal status (see ToolsBuild.cpp's
        // own run_build_job_in_background, which calls this exactly once
        // per job it ever actually started running, right after its own
        // finish_build_job write). If the (cls, key) FIFO has a waiting
        // entry, hands the SAME slot straight to it (pops the front,
        // invokes its start() after releasing the internal mutex,
        // occupied-count unchanged -- a hand-off, not a release-then-
        // reacquire) -- otherwise decrements the occupied count so the
        // NEXT try_start_or_enqueue call for (cls, key) sees room. A
        // (cls, key) this scheduler has never heard of (release_slot
        // called with no matching try_start_or_enqueue ever having run)
        // is a silent no-op -- should never happen by construction, but
        // never worth a crash over.
        void release_slot(BuildJobClass cls, const std::string& key);

        // Removes `job_id` from the (cls, key) FIFO WITHOUT ever granting
        // it a slot or invoking its start() -- the one thing that makes
        // "a cancelled queued job never runs" true. ToolsBuild.cpp's own
        // cancel_build_job calls this for a still-'queued' row BEFORE
        // either of its own two cancel tiers, since neither tier has a
        // live process or a meaningful pid to act on for a job that was
        // never started in the first place. Returns true iff an entry was
        // actually removed -- false is a benign, already-tolerated race
        // (the job was already popped and started, by a concurrent
        // release_slot, in the brief window between the caller reading
        // the row's 'queued' status and reaching this call) -- the
        // caller's own fallback tiers already handle that race for the
        // row itself.
        bool remove_from_queue(BuildJobClass cls, const std::string& key, const std::string& job_id);

        // 1-based position of `job_id` in the (cls, key) FIFO right now --
        // 0 for "not waiting" (already running, already terminal, already
        // cancelled-and-removed, or never queued through THIS scheduler
        // instance at all -- e.g. this process just started and hasn't
        // re-enqueued a 'queued' row surviving a restart yet). Read-only,
        // used only by ToolsBuild.cpp's own build_job_row_json for the
        // `queuePosition` field on a status response -- never mutates
        // anything, so a status poll can call this as often as it likes.
        [[nodiscard]] int queue_position(BuildJobClass cls, const std::string& key, const std::string& job_id) const;

        // Test-only: drops every bucket's own state (occupied counts AND
        // pending FIFOs). This is a process-wide singleton shared by every
        // TEST_CASE in the same doctest binary -- without this, a prior
        // case's own leftover occupied slot (one it never released, e.g.
        // because it asserted and returned before its job finished) could
        // make an unrelated LATER case's own capacity=1 check spuriously
        // see "already full". Every test that exercises this scheduler
        // calls this first.
        void reset_for_test();

    private:
        BuildJobScheduler() = default;

        struct Bucket
        {
            int occupied = 0;
            std::deque<QueuedEntry> pending;
        };

        using Key = std::pair<BuildJobClass, std::string>;

        mutable std::mutex mutex_;
        std::map<Key, Bucket> buckets_;
    };
} // namespace kaarne::Orchestrator
