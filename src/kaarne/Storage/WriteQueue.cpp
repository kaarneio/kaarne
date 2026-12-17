// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/WriteQueue.hpp"

#include "kaarne/LogPath.hpp"

#include <chrono>
#include <cstdio>
#include <ctime>
#include <stdexcept>
#include <string>

namespace kaarne::Storage
{
    namespace
    {
        // Same fopen/fprintf/fclose shape as Mcp::Server::write_lifecycle_log
        // and Storage::PeriodicBackup.cpp's own write_backup_log -- Storage::
        // must not gain an Mcp:: dependency just to log (PeriodicBackup.cpp's
        // own comment on write_backup_log is the established precedent this
        // follows, not a new pattern). Used for two things: (1)
        // queue-depth-above-threshold logging, mirroring
        // Mcp::Server::ScopedMutexHoldTimer's own long-hold-warning idiom;
        // (2) job-granularity exception catching -- a job that
        // throws must not kill the writer thread, but it also must not
        // vanish with zero trace.
        void write_queue_log(const std::string& line)
        {
            // Routed through the shared root
            // resolver (kaarne/LogPath.hpp) instead of a bare cwd-relative
            // fopen(".kaarne/server.log").
            kaarne::append_server_log_line(line);
        }

        // Design: an unbounded deque plus a depth warning to server.log
        // above a threshold. An overflow/drop policy would be a brand-new
        // failure class, so the queue itself never refuses work; this is
        // purely observability. A round, generous number -- no data says
        // where "worth a log line" begins; same "state the choice, don't
        // bury it" posture as the N=4/priority lanes.
        constexpr std::size_t kQueueDepthWarnThreshold = 100;
    } // namespace

    WriteQueue::WriteQueue(Database db, int retry_max_attempts, IdleMaintenance idle_maintenance,
                           std::chrono::milliseconds idle_interval)
        : db_(std::move(db)), retry_max_attempts_(retry_max_attempts), idle_maintenance_(std::move(idle_maintenance)),
          idle_interval_(idle_interval)
    {
        if (idle_maintenance_ && idle_interval_ <= std::chrono::milliseconds::zero())
        {
            throw std::invalid_argument("WriteQueue: idle maintenance interval must be positive");
        }
        writer_ = std::jthread([this](std::stop_token stop_token) { run(stop_token); });
        writer_thread_id_ = writer_.get_id();
    }

    WriteQueue::~WriteQueue() = default;

    void WriteQueue::run(std::stop_token stop_token)
    {
        // Byte-for-byte the same wait/pop/run shape Mcp::Server's own
        // run_ingest_worker/run_directory_worker already establish
        // -- strictly FIFO, drains whatever is still queued
        // when a stop is requested rather than abandoning it
        // ("a clean stop must still drain").
        //
        // With idle_maintenance_ set, the wait is bounded by
        // next_idle, and an expiry with jobs_ still empty runs ONE bounded
        // maintenance pass as a synthetic job (outside mutex_, through the
        // same try/catch/marker/timing below). Foreground jobs always win:
        // a pass is chosen only when jobs_ was observed empty under mutex_,
        // and foreground work does not push next_idle back, so the pass
        // happens at the first empty moment after the interval elapsed.
        // With idle_maintenance_ empty no idle pass ever runs.
        auto next_idle = std::chrono::steady_clock::now() + idle_interval_;
        while (true)
        {
            Job job;
            {
                std::unique_lock lock(mutex_);
                if (!idle_maintenance_)
                {
                    cv_.wait(lock, stop_token, [this] { return !jobs_.empty(); });
                }
                else
                {
                    cv_.wait_until(lock, stop_token, next_idle, [this] { return !jobs_.empty(); });
                }
                if (jobs_.empty())
                {
                    if (!idle_maintenance_ || stop_token.stop_requested())
                    {
                        return; // stop requested and nothing left to drain
                    }
                    if (std::chrono::steady_clock::now() < next_idle)
                    {
                        continue; // defensive: woke before the deadline with nothing queued -- wait again
                    }
                    next_idle = std::chrono::steady_clock::now() + idle_interval_;
                    job.label = "storage idle maintenance";
                    job.fn = [this](Database& db) { run_idle_maintenance(db); };
                }
                else
                {
                    job = std::move(jobs_.front());
                    jobs_.pop_front();
                }
            }

            // Job-granularity exception handling: the executor
            // catches at job granularity, fails that job's future, and
            // keeps consuming. A dead writer thread with live callers is
            // strictly worse than a failed job. submit()'s own
            // lambda (WriteQueue.hpp) already wraps fn in its own try/catch
            // to fulfill the promise with set_exception() -- so in the
            // ordinary case this outer catch never fires for a submit()'d
            // job. It exists as the actual safety net for: (a) a post()'d
            // job's fn throwing (post() has no promise to report an
            // exception through -- there is nothing else to catch it), and
            // (b) defense in depth against anything unexpected escaping a
            // submit() job's own try/catch. Either way, this thread must
            // survive to keep consuming the next job.
            //
            // job.fn's wall-clock execution time
            // (retry_on_busy's own looping runs INSIDE fn -- submit()/
            // post()'s lambda calls it -- so this captures the full
            // retry budget, not just a single attempt) is measured
            // regardless of whether it threw, and reported against
            // job.label via the same `sqlite-write-hold` line
            // Database.cpp's own Transaction::commit() uses.
            const auto job_started = std::chrono::steady_clock::now();
            // Published for the hang watchdog's
            // own "write-queue STILL-RUNNING" check (current_job_snapshot())
            // -- begin() right before, end() right after, covering exactly
            // the same span job_started/held_ms below measures, including
            // the exception paths (end() runs regardless of how job.fn
            // returns, same as held_ms's own measurement just below).
            current_job_.begin(job.label);
            try
            {
                job.fn(db_);
            }
            catch (const std::exception& e)
            {
                write_queue_log(std::string("WriteQueue: job threw an uncaught exception (writer thread survives): ") + e.what());
            }
            catch (...)
            {
                write_queue_log("WriteQueue: job threw a non-std uncaught exception (writer thread survives)");
            }
            current_job_.end();

            const auto held_ms =
                std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - job_started).count();
            if (held_ms >= lock_trace_threshold_ms())
            {
                append_lock_trace_log(
                    "sqlite-write-hold pid=" + std::to_string(current_process_id()) + " transport=" + current_transport()
                    + " label=\"" + job.label + "\" heldMs=" + std::to_string(held_ms) + route_log_suffix(job.route));
            }
        }
    }

    void WriteQueue::run_idle_maintenance(Database& db)
    {
        // Writer thread only, mutex_ NOT held (run() released it before
        // invoking any job). An Error and an exception are both a failed
        // pass: logged on the first failure of a streak only (an unmigrated
        // or foreign connection would otherwise log once per idle interval
        // forever), the streak cleared by the next successful pass.
        idle_pass_count_.fetch_add(1, std::memory_order_acq_rel);
        std::string failure;
        try
        {
            if (auto result = idle_maintenance_(db); !result)
            {
                failure = result.error().message;
            }
        }
        catch (const std::exception& e)
        {
            failure = std::string("threw: ") + e.what();
        }
        catch (...)
        {
            failure = "threw a non-std exception";
        }
        if (failure.empty())
        {
            idle_failure_streak_ = false;
            return;
        }
        if (!idle_failure_streak_)
        {
            write_queue_log("WriteQueue: idle maintenance failed (writer thread survives; retried on a later idle pass, "
                            "further failures in this streak not logged): " + failure);
        }
        idle_failure_streak_ = true;
    }

    void WriteQueue::enqueue(Job job)
    {
        std::size_t depth = 0;
        {
            const std::lock_guard lock(mutex_);
            jobs_.push_back(std::move(job));
            depth = jobs_.size();
        }
        job_count_for_test_.fetch_add(1, std::memory_order_relaxed);
        cv_.notify_one();

        if (depth >= kQueueDepthWarnThreshold)
        {
            write_queue_log("WriteQueue: queue depth=" + std::to_string(depth) + " at/above warn threshold=" + std::to_string(kQueueDepthWarnThreshold));
        }
    }

    void WriteQueue::drain_barrier()
    {
        // submit() already gives every caller "enqueue, then block until
        // this specific job has run" via its returned future -- a no-op
        // job whose only purpose is standing at the back of the FIFO line
        // is exactly a barrier. assert_not_reentrant() (inside submit())
        // still applies: calling this FROM the writer thread itself would
        // be the same self-deadlock-by-construction submit()/post() already
        // guard against, so it throws std::logic_error there too, not
        // silently hangs.
        submit([](Database&) -> std::expected<void, Error> { return {}; }).get();
    }

    void WriteQueue::stop_and_drain()
    {
        // request_stop() alone is sufficient to wake run()'s own
        // cv_.wait(lock, stop_token, pred) -- the stop_token-aware overload
        // registers a stop_callback that notifies the SAME condition
        // variable internally (no manual notify_all() needed here, same as
        // Mcp::Server's own run_ingest_worker/run_directory_worker never
        // needing one for their own shutdown path). join() then blocks
        // until run()'s loop has drained every remaining queued job and
        // returned -- the "drain remaining jobs to completion"
        // requirement, satisfied by the exact same loop shape that already
        // proved itself for the ingest/directory workers.
        writer_.request_stop();
        if (writer_.joinable())
        {
            writer_.join();
        }
    }

    void WriteQueue::assert_not_reentrant() const
    {
        // Unconditional -- see the class-level comment on assert_not_reentrant()
        // in WriteQueue.hpp for why this is no
        // longer NDEBUG-gated like <cassert>'s own assert(). One
        // std::thread::id comparison per submit()/post() call; negligible
        // next to the SQLite write it guards.
        if (std::this_thread::get_id() == writer_thread_id_)
        {
            throw std::logic_error(
                "WriteQueue: submit()/post() called reentrantly from the writer thread itself -- self-deadlock by "
                "construction: the writer thread cannot service a job it enqueues to itself "
                "while it is busy running the outer job");
        }
    }
} // namespace kaarne::Storage
