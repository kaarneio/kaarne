// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include "kaarne/Mcp/Server.hpp"

#include <vector>

namespace kaarne::Mcp::Tools
{
    // The `journal` tool: an
    // append-only friction/usability log, action-dispatched
    // (create/append/read) over Storage::JournalStore. Deliberately its
    // own tool rather than a `work`/`memory` action: unlike either, a
    // journal entry is genuinely UNREACHABLE from `digest`/`recall`/
    // `search` in every mode (see JournalStore.hpp's own header comment) —
    // action="read" is the ONLY path to entry content anywhere in Kaarne,
    // reached only by a deliberate call, never surfaced unprompted.
    // Registered via KAARNE_TOOL_GROUPS.
    void register_journal_tools(std::vector<Server::Tool>& tools);
} // namespace kaarne::Mcp::Tools
