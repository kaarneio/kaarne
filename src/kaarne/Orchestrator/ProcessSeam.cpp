// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Orchestrator/ProcessSeam.hpp"

#include <atomic>
#include <mutex>

namespace kaarne::Orchestrator
{
    namespace
    {
        std::atomic<bool> g_hook_installed{false};
        std::mutex g_hook_mutex;
        // Held by shared_ptr so a spawn that copied the hook just before a
        // test restored the previous one keeps a live callable until its
        // call returns.
        std::shared_ptr<const ProcessSpawnHook> g_hook; // guarded by g_hook_mutex
    } // namespace

    ProcessSpawnHook exchange_process_spawn_hook_for_test(ProcessSpawnHook hook)
    {
        std::shared_ptr<const ProcessSpawnHook> next = hook ? std::make_shared<const ProcessSpawnHook>(std::move(hook)) : nullptr;
        std::lock_guard<std::mutex> lock(g_hook_mutex);
        std::shared_ptr<const ProcessSpawnHook> previous = std::exchange(g_hook, std::move(next));
        g_hook_installed.store(g_hook != nullptr, std::memory_order_release);
        return previous ? *previous : ProcessSpawnHook{};
    }

    namespace detail
    {
        SpawnHookResult try_spawn_via_hook(const SpawnRequest& request)
        {
            if (!g_hook_installed.load(std::memory_order_acquire))
            {
                return std::nullopt;
            }
            std::shared_ptr<const ProcessSpawnHook> hook;
            {
                std::lock_guard<std::mutex> lock(g_hook_mutex);
                hook = g_hook;
            }
            if (!hook || !*hook)
            {
                return std::nullopt;
            }
            return (*hook)(request);
        }
    } // namespace detail
} // namespace kaarne::Orchestrator
