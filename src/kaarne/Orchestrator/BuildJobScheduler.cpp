// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Orchestrator/BuildJobScheduler.hpp"

#include <algorithm>

namespace kaarne::Orchestrator
{
    BuildJobScheduler& BuildJobScheduler::instance()
    {
        static BuildJobScheduler scheduler;
        return scheduler;
    }

    bool BuildJobScheduler::try_start_or_enqueue(BuildJobClass cls, const std::string& key, QueuedEntry entry, int capacity)
    {
        const int effective_capacity = std::max(capacity, 1);
        std::function<void()> to_run;
        bool started_now = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            Bucket& bucket = buckets_[Key{cls, key}];
            if (bucket.occupied < effective_capacity)
            {
                ++bucket.occupied;
                started_now = true;
                to_run = std::move(entry.start);
            }
            else
            {
                bucket.pending.push_back(std::move(entry));
            }
        }
        if (started_now && to_run)
        {
            to_run();
        }
        return started_now;
    }

    void BuildJobScheduler::release_slot(BuildJobClass cls, const std::string& key)
    {
        std::function<void()> to_run;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            auto it = buckets_.find(Key{cls, key});
            if (it == buckets_.end())
            {
                // Shouldn't happen -- release_slot is only ever called
                // for a (cls, key) that had a slot occupied via a prior
                // try_start_or_enqueue/release_slot hand-off in the first
                // place. Never worth crashing over.
                return;
            }
            Bucket& bucket = it->second;
            if (!bucket.pending.empty())
            {
                to_run = std::move(bucket.pending.front().start);
                bucket.pending.pop_front();
                // Occupied count unchanged -- the SAME slot, new occupant.
            }
            else
            {
                if (bucket.occupied > 0)
                {
                    --bucket.occupied;
                }
                // Prune an empty, unoccupied bucket -- this map otherwise
                // grows one entry per distinct (class, repo-key) this
                // daemon lifetime ever built, forever.
                if (bucket.occupied == 0 && bucket.pending.empty())
                {
                    buckets_.erase(it);
                }
            }
        }
        if (to_run)
        {
            to_run();
        }
    }

    bool BuildJobScheduler::remove_from_queue(BuildJobClass cls, const std::string& key, const std::string& job_id)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = buckets_.find(Key{cls, key});
        if (it == buckets_.end())
        {
            return false;
        }
        auto& pending = it->second.pending;
        for (auto entry_it = pending.begin(); entry_it != pending.end(); ++entry_it)
        {
            if (entry_it->job_id == job_id)
            {
                pending.erase(entry_it);
                return true;
            }
        }
        return false;
    }

    int BuildJobScheduler::queue_position(BuildJobClass cls, const std::string& key, const std::string& job_id) const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = buckets_.find(Key{cls, key});
        if (it == buckets_.end())
        {
            return 0;
        }
        int position = 0;
        for (const auto& entry : it->second.pending)
        {
            ++position;
            if (entry.job_id == job_id)
            {
                return position;
            }
        }
        return 0;
    }

    void BuildJobScheduler::reset_for_test()
    {
        std::lock_guard<std::mutex> lock(mutex_);
        buckets_.clear();
    }
} // namespace kaarne::Orchestrator
