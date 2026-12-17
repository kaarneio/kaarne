// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace kaarne::Storage
{
    // Splits a query into lowercase words — used by
    // Storage::search (Search.cpp) to build its FTS phrase, and by the
    // PostToolUse failure nudge (ToolsMemory.cpp's handle_nudge_tool)
    // to compute a concrete suggested query from a failed
    // Grep pattern. See QueryNormalize.cpp for the full reasoning.
    [[nodiscard]] std::vector<std::string> split_query_words(std::string_view query);
} // namespace kaarne::Storage
