// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/ReaderPool.hpp"

#include <algorithm>
#include <utility>

namespace kaarne::Storage
{
    std::expected<std::unique_ptr<ReaderPool>, Error> ReaderPool::open(const StorageConfig& config)
    {
        const int wanted = std::clamp(config.pool_readers, 0, kMaxReaders);
        std::vector<std::unique_ptr<Database>> readers;
        for (int i = 0; i < wanted; ++i)
        {
            auto db = open_storage(config, ConnectionRole::Reader);
            if (!db)
            {
                return std::unexpected(db.error());
            }
            if (i == 0 && !db->features().read_pool)
            {
                break; // e.g. SQLite ":memory:" -- a second connection would be a different, empty database
            }
            readers.push_back(std::make_unique<Database>(std::move(*db)));
        }
        return std::unique_ptr<ReaderPool>(new ReaderPool(std::move(readers)));
    }

    ReaderPool::ReaderPool(std::vector<std::unique_ptr<Database>> readers) : readers_(std::move(readers))
    {
        free_.reserve(readers_.size());
        for (const auto& reader : readers_)
        {
            free_.push_back(reader.get());
        }
    }

    std::optional<ReaderPool::Lease> ReaderPool::acquire()
    {
        if (readers_.empty())
        {
            return std::nullopt;
        }
        std::unique_lock lock(mutex_);
        freed_.wait(lock, [this] { return !free_.empty(); });
        Database* db = free_.back();
        free_.pop_back();
        return Lease(this, db);
    }

    std::optional<ReaderPool::Lease> ReaderPool::try_acquire()
    {
        const std::lock_guard lock(mutex_);
        if (free_.empty())
        {
            return std::nullopt;
        }
        Database* db = free_.back();
        free_.pop_back();
        return Lease(this, db);
    }

    std::size_t ReaderPool::available() const
    {
        const std::lock_guard lock(mutex_);
        return free_.size();
    }

    void ReaderPool::release(Database* db)
    {
        {
            const std::lock_guard lock(mutex_);
            free_.push_back(db);
        }
        freed_.notify_one();
    }

    ReaderPool::Lease::Lease(Lease&& other) noexcept
        : pool_(std::exchange(other.pool_, nullptr)), db_(std::exchange(other.db_, nullptr))
    {
    }

    ReaderPool::Lease::~Lease()
    {
        if (pool_ != nullptr && db_ != nullptr)
        {
            pool_->release(db_);
        }
    }
} // namespace kaarne::Storage
