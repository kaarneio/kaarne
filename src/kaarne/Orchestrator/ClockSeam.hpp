// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The FakeClock seam for orchestrator/session wait loops.
//
// Clock::now() and Clock::sleep() are std::chrono::steady_clock::now() and
// std::this_thread::sleep_for() -- byte-for-byte the same calls -- unless a
// TEST installed a Clock::Source through exchange_clock_source_for_test().
// Production never installs one, so the only cost there is one relaxed
// atomic load per call. A deadline/poll loop written against these two
// functions can be driven by a fake clock in a logic test: a 5 s bound
// elapses in microseconds of real time, and nothing sleeps.
//
// Which loops use it is a deliberate, listed choice:
// AgentSessionRegistry::wait_for_exit (stop()'s bound) and the
// orchestrator(action="wait") poll loop. Converting another loop is the
// same two-call substitution; do it when a test needs it, never in bulk.
//
// A Source is shared (std::shared_ptr) so a background thread that read it
// just before a test restored the previous source keeps a live object until
// its call returns -- no use-after-free window.

#include <chrono>
#include <memory>

namespace kaarne::Orchestrator::Clock
{
    using TimePoint = std::chrono::steady_clock::time_point;

    class Source
    {
    public:
        virtual ~Source() = default;
        [[nodiscard]] virtual TimePoint now() = 0;
        virtual void sleep(std::chrono::nanoseconds duration) = 0;
    };

    // steady_clock::now(), or the installed test source's now().
    [[nodiscard]] TimePoint now();

    // this_thread::sleep_for(duration), or the installed test source's
    // sleep(). A non-positive duration returns at once either way.
    void sleep(std::chrono::nanoseconds duration);

    // Installs `source` (nullptr = the real clock again) and returns the
    // previously installed one, so an RAII owner can restore it. Test-only:
    // no production caller.
    std::shared_ptr<Source> exchange_clock_source_for_test(std::shared_ptr<Source> source);
} // namespace kaarne::Orchestrator::Clock
