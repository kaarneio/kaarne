// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The
// SHAPE of the read pool -- N reader connections opened through the
// driver registry with ConnectionRole::Reader, N = storage.pool.readers,
// owned next to the WriteQueue. Deliberately NOT wired into any read path:
// migrating the read methods onto it is a later task
// (hottest reads first).
//
// A backend whose features().read_pool is false (SQLite ":memory:": every
// connection is its own private database) gets an EMPTY pool, and acquire()
// answers nullopt at once -- the caller stays on the writer path. Never
// a blocking wait on a pool that can never hand anything out.
//
// Locking: mutex_ guards only the free list; no database call ever runs
// under it (opening happens in open(), before the pool exists).

#include "kaarne/Error.hpp"
#include "kaarne/Storage/Database.hpp"
#include "kaarne/Storage/DriverRegistry.hpp"

#include <condition_variable>
#include <cstddef>
#include <expected>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>

namespace kaarne::Storage
{
    class ReaderPool
    {
    public:
        // Opens min(config.pool_readers, kMaxReaders) reader connections; none when
        // pool_readers <= 0 or the backend has no read pool (probed on the first
        // connection, which is then dropped). Any open failure fails the whole pool.
        [[nodiscard]] static std::expected<std::unique_ptr<ReaderPool>, Error> open(const StorageConfig& config);

        static constexpr int kMaxReaders = 64; // RootsConfig's kMaxStoragePoolReaders

        ReaderPool(const ReaderPool&) = delete;
        ReaderPool& operator=(const ReaderPool&) = delete;

        // A borrowed reader; returned to the pool on destruction. Must not
        // outlive the pool.
        class Lease
        {
        public:
            Lease(Lease&& other) noexcept;
            Lease& operator=(Lease&&) = delete;
            Lease(const Lease&) = delete;
            Lease& operator=(const Lease&) = delete;
            ~Lease();

            [[nodiscard]] Database& db() const
            {
                return *db_;
            }

        private:
            friend class ReaderPool;
            Lease(ReaderPool* pool, Database* db) : pool_(pool), db_(db) {}
            ReaderPool* pool_ = nullptr;
            Database* db_ = nullptr;
        };

        // nullopt at once when the pool is empty (size() == 0); otherwise waits
        // for a free reader.
        [[nodiscard]] std::optional<Lease> acquire();

        // nullopt when no reader is free right now.
        [[nodiscard]] std::optional<Lease> try_acquire();

        [[nodiscard]] std::size_t size() const
        {
            return readers_.size();
        }

        [[nodiscard]] std::size_t available() const;

    private:
        explicit ReaderPool(std::vector<std::unique_ptr<Database>> readers);
        void release(Database* db);

        std::vector<std::unique_ptr<Database>> readers_; // fixed after open(); owns every connection
        mutable std::mutex mutex_;
        std::condition_variable freed_;
        std::vector<Database*> free_; // guarded by mutex_
    };
} // namespace kaarne::Storage
