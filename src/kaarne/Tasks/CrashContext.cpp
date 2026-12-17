// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Tasks/CrashContext.hpp"

#include "kaarne/Tasks/TaskRegistry.hpp"

#include <sstream>
#include <thread>

namespace kaarne::Diagnostics
{
    namespace
    {
        // Bounded on purpose: a crash.log line is meant to be skimmed, and
        // an operator with dozens of concurrent bulk-index jobs running
        // (not the steady-state auto-repair-trickle case Server.hpp's own
        // comment describes) shouldn't turn one crash into a wall of text.
        constexpr std::size_t kMaxActiveTasksShown = 3;
    } // namespace

    std::string crash_context_suffix()
    {
        std::ostringstream out;
        out << " [thread=" << std::this_thread::get_id() << "]";

        Tasks::TaskRegistry* registry = Tasks::TaskRegistry::current_for_crash_diagnostics();
        if (registry == nullptr)
        {
            return out.str();
        }

        auto active = registry->try_list_active_for_crash();
        if (!active.has_value())
        {
            // Contended — say nothing rather than guess or wait.
            return out.str();
        }
        if (active->empty())
        {
            out << " [no active background tasks]";
            return out.str();
        }

        out << " [active:";
        std::size_t shown = 0;
        for (const auto& task : *active)
        {
            if (shown >= kMaxActiveTasksShown)
            {
                out << " +" << (active->size() - shown) << " more";
                break;
            }
            out << " {kind=" << (task.progress.kind.empty() ? "?" : task.progress.kind)
                << " repo=" << (task.progress.repo.empty() ? "?" : task.progress.repo)
                << " file=" << (task.progress.current_file.empty() ? "?" : task.progress.current_file) << "}";
            ++shown;
        }
        out << "]";
        return out.str();
    }
} // namespace kaarne::Diagnostics
