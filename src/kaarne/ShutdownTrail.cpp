// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/ShutdownTrail.hpp"

#include <atomic>

namespace kaarne::ShutdownTrail
{
    namespace
    {
        // Constant-initialized (no dynamic initializer), so these are
        // usable from any handler at any point in the process's life,
        // including during static destruction.
        constinit std::atomic<const char*> g_stop_reason{nullptr};
        constinit std::atomic<bool> g_stopped_line{false};
    } // namespace

    void record_stop_reason(const char* reason) noexcept
    {
        const char* expected = nullptr;
        g_stop_reason.compare_exchange_strong(expected, reason);
    }

    const char* stop_reason() noexcept
    {
        return g_stop_reason.load();
    }

    void mark_stopped_line_written() noexcept
    {
        g_stopped_line.store(true);
    }

    bool claim_stopped_line() noexcept
    {
        return !g_stopped_line.exchange(true);
    }

    bool stopped_line_written() noexcept
    {
        return g_stopped_line.load();
    }
} // namespace kaarne::ShutdownTrail
