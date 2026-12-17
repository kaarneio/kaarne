// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/HangHealth.hpp"

#include <chrono>
#include <utility>

namespace kaarne::Storage
{
    namespace
    {
        long long unix_ms_now()
        {
            return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
        }
    } // namespace

    void HangHealth::set_stalls(std::vector<HangStall> stalls)
    {
        const std::lock_guard lock(mutex_);
        state_.stalls = std::move(stalls);
        state_.sampled_at_unix_ms = unix_ms_now();
    }

    void HangHealth::set_leads(std::vector<LeadStall> leads)
    {
        const std::lock_guard lock(mutex_);
        state_.leads = std::move(leads);
    }

    HangHealthSnapshot HangHealth::snapshot() const
    {
        const std::lock_guard lock(mutex_);
        return state_;
    }

    void HangHealth::clear_for_test()
    {
        const std::lock_guard lock(mutex_);
        state_ = HangHealthSnapshot{};
    }

    HangHealth& hang_health()
    {
        static HangHealth* instance = new HangHealth(); // never destroyed: the watchdog may outlive static teardown
        return *instance;
    }
} // namespace kaarne::Storage
