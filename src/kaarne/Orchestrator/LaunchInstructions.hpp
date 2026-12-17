// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include <string>
#include <string_view>

namespace kaarne::Orchestrator
{
    enum class InstructionMode
    {
        Replace,
        Append,
    };

    struct ResolvedLaunchInstructions
    {
        std::string base;
        std::string developer;
    };

    [[nodiscard]] inline ResolvedLaunchInstructions resolve_launch_instructions(
        InstructionMode mode, std::string_view endpoint_base, std::string_view role,
        std::string_view launch_context = {})
    {
        const auto join = [](std::string_view first, std::string_view second) {
            std::string result(first);
            if (!second.empty())
            {
                if (!result.empty()) result += "\n\n";
                result += second;
            }
            return result;
        };
        if (mode == InstructionMode::Replace)
            return {.base = join(join(launch_context, endpoint_base), role)};
        return {.base = std::string(endpoint_base), .developer = join(launch_context, role)};
    }
} // namespace kaarne::Orchestrator
