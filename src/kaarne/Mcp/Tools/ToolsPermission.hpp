// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include "kaarne/Mcp/Server.hpp"

#include <vector>

// The MCP-side half of the confirmed
// --permission-prompt-tool contract (live-captured):
// a spawned session launches with
// --permission-prompt-tool mcp__<key>__permission_prompt, so the nested
// per-session kaarne.exe THIS tool runs inside is what Claude Code calls
// when a tool call needs approval. Deliberately a single plain tool, not
// action-dispatched like this codebase's other grouped tools — its
// calling contract (top-level `tool_name`/`input`/`tool_use_id` fields) is
// dictated by Claude Code itself, not by Kaarne's own action-enum
// convention.
namespace kaarne::Mcp::Tools
{
    // permission_prompt. Registered via KAARNE_TOOL_GROUPS.
    void register_permission_tools(std::vector<Server::Tool>& tools);
} // namespace kaarne::Mcp::Tools
