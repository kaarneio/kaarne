// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Orchestrator/ClockSeam.hpp"

#include <atomic>
#include <mutex>
#include <thread>
#include <utility>

namespace kaarne::Orchestrator::Clock
{
    namespace
    {
        std::atomic<bool> g_installed{false};
        std::mutex g_mutex;
        std::shared_ptr<Source> g_source; // guarded by g_mutex

        [[nodiscard]] std::shared_ptr<Source> installed_source()
        {
            if (!g_installed.load(std::memory_order_acquire))
            {
                return nullptr;
            }
            std::lock_guard<std::mutex> lock(g_mutex);
            return g_source;
        }
    } // namespace

    TimePoint now()
    {
        if (auto source = installed_source())
        {
            return source->now();
        }
        return std::chrono::steady_clock::now();
    }

    void sleep(std::chrono::nanoseconds duration)
    {
        if (auto source = installed_source())
        {
            source->sleep(duration);
            return;
        }
        std::this_thread::sleep_for(duration);
    }

    std::shared_ptr<Source> exchange_clock_source_for_test(std::shared_ptr<Source> source)
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        std::shared_ptr<Source> previous = std::exchange(g_source, std::move(source));
        g_installed.store(g_source != nullptr, std::memory_order_release);
        return previous;
    }
} // namespace kaarne::Orchestrator::Clock
