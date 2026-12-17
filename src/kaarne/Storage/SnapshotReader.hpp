// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// Runs a read-only function on a pooled reader connection inside ONE read
// transaction, never on the WriteQueue's writer thread. The first user is
// serve_work_board (ApiRoutes.cpp): the GET /api/work/* routes used to run
// their whole-board read as a writer job, so every write, the
// /api/agent-sessions enrichment and the drains waited behind a long read.
//
// CONNECTIONS. ReaderPool (ReaderPool.hpp, storage.pool.readers, default 4)
// opened LAZILY on the first read, so a process that never serves a board
// read (every nested stdio kaarne.exe) never opens one. Each connection gets
// `PRAGMA query_only=1` (SQLite refuses every write on it) and its own
// busy_timeout. Never `immutable=1` (Database::open_read_only's no-sidecar
// mode): an immutable reader would not see the writer's commits.
//
// SNAPSHOT. read() runs BEGIN (deferred) -> `hook` -> fn(db) -> ROLLBACK on
// one leased connection: every statement fn runs reads the same WAL snapshot
// (taken at its first statement), so a commit that lands between two of
// them is not seen half. retry_on_busy re-runs the whole transaction on
// SQLITE_BUSY, so fn must be safe to re-run (each run builds a fresh result).
//
// SCHEMA STEPS. Only Server::create runs ensure_schema, before this object
// exists. A schema step committed by ANOTHER process (a newer nested
// kaarne.exe, the admin CLI) needs no reopen: SQLite re-reads the schema
// cookie at the start of every read transaction and re-prepares; a read
// already inside its transaction finishes on its old snapshot.
//
// REPLACEMENT. The database file's identity (volume + file index on
// Windows, dev + inode on POSIX) is captured at create(); every read checks
// the path still names that file. Replaced or missing -> the read is
// REFUSED (ReadUnavailable, logged once per reason) and no connection is
// opened or used: the caller stays on the writer path, so a board never
// reads a different file than the one writes go to.
//
// UNAVAILABLE. read() answers ReadUnavailable{reason} -- never runs fn --
// when: the backend is not sqlite (a Postgres snapshot needs REPEATABLE
// READ; out of scope), the target is ":memory:"/a URI/empty, pool_readers
// <= 0, the file was replaced or is missing, opening the pool failed, or
// close() ran. The caller falls back to its writer-queue read.
//
// SHUTDOWN. close() refuses new reads, waits until every read in flight
// has returned its connection, then closes every connection. The daemon
// calls it in ~Server BEFORE write_queue_->stop_and_drain() and the
// writer's close_now(), so the readers close before the database.
//
// LOCKS. mutex_ guards closed_/in_flight_/last_unavailable_ only; open_mutex_
// serialises the lazy pool open. No database call runs under mutex_; the
// pool open runs under open_mutex_ only (no other lock is held there). A
// read never touches the WriteQueue, dispatch_mutex_ or any registry.
//
// SLOW READS. A read whose lease wait + hold reaches lock_trace_threshold_ms()
// writes one `sqlite-read-hold pid=.. transport=.. label="<call site>" heldMs=..
// leaseWaitMs=.. route="<METHOD pattern>"` line (append_lock_trace_log), the
// reader twin of the writer's sqlite-write-hold line; route= comes from the
// caller's ScopedRouteLabel (LockTrace.hpp), absent without one.

#include "kaarne/Error.hpp"
#include "kaarne/Storage/Database.hpp"
#include "kaarne/Storage/DriverRegistry.hpp"
#include "kaarne/Storage/LockTrace.hpp"
#include "kaarne/Storage/ReaderPool.hpp"
#include "kaarne/Storage/Retry.hpp"

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <expected>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>

namespace kaarne::Storage
{
    // Why read() did not run fn. The caller keeps its writer-queue path.
    struct ReadUnavailable
    {
        std::string reason;
    };

    inline constexpr int kReaderBusyTimeoutMs = 5000;

    class SnapshotReader
    {
    public:
        // Never fails: a config that cannot serve snapshot reads yields a
        // reader whose read() always answers ReadUnavailable (see above).
        // Opens no connection.
        [[nodiscard]] static std::unique_ptr<SnapshotReader> create(StorageConfig config);

        ~SnapshotReader();
        SnapshotReader(const SnapshotReader&) = delete;
        SnapshotReader& operator=(const SnapshotReader&) = delete;

        // fn: (Database&) -> std::expected<T, Error>, read-only. `hook` (may be
        // empty) runs inside the transaction, before fn: the test seam
        // work_board_read_hook. `label` names the read on the slow line.
        template <typename Fn>
        [[nodiscard]] auto read(Fn fn, const std::function<void()>& hook, CallSiteLabel label = {})
            -> std::expected<decltype(fn(std::declval<Database&>())), ReadUnavailable>
        {
            using Result = decltype(fn(std::declval<Database&>()));
            const auto requested_at = std::chrono::steady_clock::now();
            auto ticket = acquire();
            if (!ticket)
            {
                return std::unexpected(std::move(ticket.error()));
            }
            const auto leased_at = std::chrono::steady_clock::now();
            Database& db = ticket->db();
            Result result = retry_on_busy([&]() -> Result {
                if (auto begun = db.connection().begin(TxMode::Deferred); !begun)
                {
                    return std::unexpected(begun.error());
                }
                const SnapshotEnd end{db}; // ROLLBACK on every path, exceptions included
                if (hook)
                {
                    hook();
                }
                return fn(db);
            });
            report_hold(label.value(), requested_at, leased_at);
            return result;
        }

        // Refuse new reads, wait for every read in flight, close every
        // connection. Idempotent.
        void close();

        [[nodiscard]] bool enabled() const noexcept
        {
            return disabled_reason_.empty();
        }

        // Test seams: connections open now (0 before the first read and
        // after close()), reads between acquire and release, closed flag.
        [[nodiscard]] std::size_t open_connection_count_for_test();
        // Connections free in the pool right now
        // (0 before the first read); read-only, never waits -- a leaked lease
        // shows as fewer free than open.
        [[nodiscard]] std::size_t available_connection_count_for_test();
        // Opens the pool if needed and runs `fn` on EVERY reader connection,
        // each leased (so none is mid-read) -- e.g. a test that installs a
        // statement trace on the connections board reads now run on. Refused
        // like read() when the reader cannot serve.
        [[nodiscard]] std::expected<void, ReadUnavailable> for_each_connection_for_test(const std::function<void(Database&)>& fn);
        [[nodiscard]] std::size_t in_flight_for_test();
        [[nodiscard]] bool closed_for_test();

    private:
        explicit SnapshotReader(StorageConfig config, std::string disabled_reason);

        // Ends the read transaction. A failed ROLLBACK leaves the connection
        // in a transaction; acquire() rolls it back again before the next
        // read, or refuses it.
        struct SnapshotEnd
        {
            Database& db;
            ~SnapshotEnd()
            {
                if (db.in_transaction())
                {
                    (void)db.connection().rollback();
                }
            }
        };

        // One read's claim: a pool lease plus its in-flight count. The
        // lease goes back BEFORE the count drops, so close() never destroys
        // the pool under a live lease.
        class Ticket
        {
        public:
            Ticket(SnapshotReader* owner, ReaderPool::Lease lease) : owner_(owner)
            {
                lease_.emplace(std::move(lease));
            }
            Ticket(Ticket&& other) noexcept : owner_(std::exchange(other.owner_, nullptr))
            {
                if (other.lease_)
                {
                    lease_.emplace(std::move(*other.lease_));
                    other.lease_.reset();
                }
            }
            Ticket(const Ticket&) = delete;
            Ticket& operator=(const Ticket&) = delete;
            Ticket& operator=(Ticket&&) = delete;
            ~Ticket()
            {
                lease_.reset();
                if (owner_ != nullptr)
                {
                    owner_->end_read();
                }
            }
            [[nodiscard]] Database& db() const
            {
                return lease_->db();
            }

        private:
            SnapshotReader* owner_ = nullptr;
            std::optional<ReaderPool::Lease> lease_;
        };

        [[nodiscard]] std::expected<Ticket, ReadUnavailable> acquire();
        void end_read();
        [[nodiscard]] ReadUnavailable unavailable(std::string reason);
        [[nodiscard]] std::expected<ReaderPool*, ReadUnavailable> ensure_pool();
        void report_hold(const std::string& label, std::chrono::steady_clock::time_point requested_at,
                         std::chrono::steady_clock::time_point leased_at) const;

        const StorageConfig config_;
        const std::string disabled_reason_; // empty = enabled
        bool identity_known_ = false;
        std::uint64_t identity_a_ = 0;
        std::uint64_t identity_b_ = 0;

        std::mutex mutex_;
        std::condition_variable idle_;
        bool closed_ = false;
        std::size_t in_flight_ = 0;
        std::string last_unavailable_;

        std::mutex open_mutex_;
        std::unique_ptr<ReaderPool> pool_; // written under open_mutex_ while a read is in flight, or by close() once none is
    };
} // namespace kaarne::Storage
