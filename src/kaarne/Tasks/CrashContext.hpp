// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include <string>

namespace kaarne::Diagnostics
{
    // Best-effort " [thread=...] [active: ...]" suffix appended to a
    // crash.log line (main.cpp's terminate/SIGABRT/SEH handlers) — split
    // out of main.cpp into its own header/source specifically so it's
    // reachable from a unit test without linking main()'s translation
    // unit (main.cpp's own crash handlers stay untestable free functions;
    // this is the part of "what happened" worth asserting on directly).
    //
    // Thread id is always cheap and safe to capture. The active-task
    // summary comes from TaskRegistry::current_for_crash_diagnostics() +
    // try_list_active_for_crash(): silently omitted (never blocks, never
    // throws) when no TaskRegistry is currently live, or its mutex is
    // contended — a wounded process is exactly the situation where "say
    // nothing" beats "wait for a lock that may never come."
    [[nodiscard]] std::string crash_context_suffix();
} // namespace kaarne::Diagnostics
