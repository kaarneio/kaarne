// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include "kaarne/Mcp/Server.hpp"

#include <vector>

namespace kaarne::Mcp::Tools
{
    // ping/parse — neither touches storage, so neither needs ToolDeps for
    // anything but a uniform Tool::handler signature.
    void register_core_tools(std::vector<Server::Tool>& tools);
} // namespace kaarne::Mcp::Tools
