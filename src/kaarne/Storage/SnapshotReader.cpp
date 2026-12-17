// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/SnapshotReader.hpp"

#include "kaarne/Platform/LogFile.hpp" // Platform::file_identity
#include "kaarne/Utf8Path.hpp"

#include <vector>

namespace kaarne::Storage
{
    namespace
    {
        // The reasons a config can never serve a snapshot read (see the header).
        [[nodiscard]] std::string disabled_reason_for(const StorageConfig& config)
        {
            if (config.backend != "sqlite")
            {
                return "backend " + config.backend + " reads stay on the writer";
            }
            if (config.target.empty() || config.target == ":memory:" || config.target.starts_with("file:"))
            {
                return "no database file (in-memory or URI target)";
            }
            if (config.pool_readers <= 0)
            {
                return "storage.pool.readers is 0";
            }
            return {};
        }
    } // namespace

    std::unique_ptr<SnapshotReader> SnapshotReader::create(StorageConfig config)
    {
        std::string reason = disabled_reason_for(config);
        std::optional<Platform::FileIdentity> identity;
        if (reason.empty())
        {
            identity = Platform::file_identity(path_from_utf8(config.target));
            if (!identity)
            {
                reason = "database file not found at create";
            }
        }
        std::unique_ptr<SnapshotReader> reader(new SnapshotReader(std::move(config), std::move(reason)));
        if (identity)
        {
            reader->identity_known_ = true;
            reader->identity_a_ = identity->a;
            reader->identity_b_ = identity->b;
        }
        return reader;
    }

    SnapshotReader::SnapshotReader(StorageConfig config, std::string disabled_reason)
        : config_(std::move(config)), disabled_reason_(std::move(disabled_reason))
    {
    }

    SnapshotReader::~SnapshotReader()
    {
        close();
    }

    void SnapshotReader::close()
    {
        {
            std::unique_lock lock(mutex_);
            closed_ = true;
            idle_.wait(lock, [this] { return in_flight_ == 0; });
        }
        // No read is in flight and none can start: nothing else touches pool_.
        const std::lock_guard open_lock(open_mutex_);
        pool_.reset(); // closes every reader connection
    }

    ReadUnavailable SnapshotReader::unavailable(std::string reason)
    {
        bool first = false;
        {
            const std::lock_guard lock(mutex_);
            first = last_unavailable_ != reason;
            last_unavailable_ = reason;
        }
        if (first)
        {
            append_lock_trace_log("sqlite-reader-unavailable pid=" + std::to_string(current_process_id()) + " transport="
                                  + current_transport() + " reason=\"" + reason + "\"");
        }
        return ReadUnavailable{std::move(reason)};
    }

    std::expected<SnapshotReader::Ticket, ReadUnavailable> SnapshotReader::acquire()
    {
        if (!disabled_reason_.empty())
        {
            return std::unexpected(ReadUnavailable{disabled_reason_}); // fixed for life: not logged per read
        }
        {
            const std::lock_guard lock(mutex_);
            if (closed_)
            {
                return std::unexpected(ReadUnavailable{"reader closed"});
            }
            ++in_flight_;
        }
        // From here every return path must give the count back: a Ticket does
        // it; before one exists, this guard does.
        struct Claim
        {
            SnapshotReader* owner;
            ~Claim()
            {
                if (owner != nullptr)
                {
                    owner->end_read();
                }
            }
        } claim{this};

        // The path must still name the file the daemon opened. Checked before
        // any connection is opened or used, so a replaced file is never read.
        const auto now = Platform::file_identity(path_from_utf8(config_.target));
        if (!now)
        {
            return std::unexpected(unavailable("database file missing at " + config_.target));
        }
        if (!identity_known_ || now->a != identity_a_ || now->b != identity_b_)
        {
            return std::unexpected(unavailable("database file replaced at " + config_.target + " since the daemon opened it"));
        }

        auto pool = ensure_pool();
        if (!pool)
        {
            return std::unexpected(std::move(pool.error()));
        }
        auto lease = (*pool)->acquire(); // waits for a free reader when all are leased
        if (!lease)
        {
            return std::unexpected(unavailable("the read pool is empty"));
        }
        Database& db = lease->db();
        if (db.in_transaction())
        {
            // A previous ROLLBACK failed; try once more, else refuse this read.
            (void)db.connection().rollback();
            if (db.in_transaction())
            {
                return std::unexpected(unavailable("a reader connection is stuck in a transaction"));
            }
        }
        claim.owner = nullptr; // the Ticket owns the count now
        return Ticket(this, std::move(*lease));
    }

    std::expected<ReaderPool*, ReadUnavailable> SnapshotReader::ensure_pool()
    {
        const std::lock_guard open_lock(open_mutex_);
        if (pool_)
        {
            return pool_.get();
        }
        auto opened = ReaderPool::open(config_);
        if (!opened)
        {
            return std::unexpected(unavailable("opening the read pool failed: " + opened.error().message));
        }
        if ((*opened)->size() == 0)
        {
            return std::unexpected(unavailable("the read pool is empty"));
        }
        // Every connection read-only at the SQLite level, with its own busy wait.
        std::vector<ReaderPool::Lease> leases;
        while (auto lease = (*opened)->try_acquire())
        {
            leases.push_back(std::move(*lease));
        }
        for (auto& lease : leases)
        {
            if (auto r = lease.db().execute("PRAGMA query_only=1;"); !r)
            {
                return std::unexpected(unavailable("PRAGMA query_only on a reader failed: " + r.error().message));
            }
            if (auto r = lease.db().set_busy_timeout(kReaderBusyTimeoutMs); !r)
            {
                return std::unexpected(unavailable("busy_timeout on a reader failed: " + r.error().message));
            }
        }
        leases.clear(); // back to the pool before it is published
        pool_ = std::move(*opened);
        return pool_.get();
    }

    void SnapshotReader::end_read()
    {
        {
            const std::lock_guard lock(mutex_);
            --in_flight_;
        }
        idle_.notify_all();
    }

    void SnapshotReader::report_hold(const std::string& label, std::chrono::steady_clock::time_point requested_at,
                                     std::chrono::steady_clock::time_point leased_at) const
    {
        const auto done = std::chrono::steady_clock::now();
        const auto held_ms = std::chrono::duration_cast<std::chrono::milliseconds>(done - leased_at).count();
        const auto wait_ms = std::chrono::duration_cast<std::chrono::milliseconds>(leased_at - requested_at).count();
        if (held_ms + wait_ms >= lock_trace_threshold_ms())
        {
            // The caller's ScopedRouteLabel names the route
            // pattern ("GET /api/work/questions"), appended last like the
            // writer's sqlite-write-hold line does.
            const std::string* route = thread_route_label();
            append_lock_trace_log("sqlite-read-hold pid=" + std::to_string(current_process_id()) + " transport=" + current_transport()
                                  + " label=\"" + label + "\" heldMs=" + std::to_string(held_ms)
                                  + " leaseWaitMs=" + std::to_string(wait_ms) + (route != nullptr ? route_log_suffix(*route) : std::string()));
        }
    }

    std::size_t SnapshotReader::open_connection_count_for_test()
    {
        const std::lock_guard open_lock(open_mutex_);
        return pool_ ? pool_->size() : 0;
    }

    std::size_t SnapshotReader::available_connection_count_for_test()
    {
        const std::lock_guard open_lock(open_mutex_);
        return pool_ ? pool_->available() : 0;
    }

    std::expected<void, ReadUnavailable> SnapshotReader::for_each_connection_for_test(const std::function<void(Database&)>& fn)
    {
        if (!disabled_reason_.empty())
        {
            return std::unexpected(ReadUnavailable{disabled_reason_});
        }
        {
            const std::lock_guard lock(mutex_);
            if (closed_)
            {
                return std::unexpected(ReadUnavailable{"reader closed"});
            }
            ++in_flight_;
        }
        struct Claim
        {
            SnapshotReader* owner;
            ~Claim()
            {
                owner->end_read();
            }
        } claim{this};
        auto pool = ensure_pool();
        if (!pool)
        {
            return std::unexpected(std::move(pool.error()));
        }
        std::vector<ReaderPool::Lease> leases;
        for (std::size_t i = 0; i < (*pool)->size(); ++i)
        {
            auto lease = (*pool)->acquire();
            if (!lease)
            {
                return std::unexpected(ReadUnavailable{"the read pool is empty"});
            }
            leases.push_back(std::move(*lease));
        }
        for (auto& lease : leases)
        {
            fn(lease.db());
        }
        return {};
    }

    std::size_t SnapshotReader::in_flight_for_test()
    {
        const std::lock_guard lock(mutex_);
        return in_flight_;
    }

    bool SnapshotReader::closed_for_test()
    {
        const std::lock_guard lock(mutex_);
        return closed_;
    }
} // namespace kaarne::Storage
