// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include "kaarne/Mcp/Error.hpp"

#include <algorithm>
#include <cctype>
#include <expected>
#include <string>
#include <string_view>
#include <vector>

namespace kaarne::Mcp::Tools
{
    // Only hex ids with at least eight characters may be abbreviated. The
    // caller supplies candidates of the expected kind and authorized scope.
    [[nodiscard]] inline bool is_id_prefix(std::string_view id)
    {
        return id.size() >= 8 && std::ranges::all_of(id, [](unsigned char c) { return std::isxdigit(c) != 0; });
    }

    [[nodiscard]] inline std::expected<std::string, Error> choose_id_prefix(
        std::string_view prefix, const std::vector<std::string>& candidates, std::string_view tool)
    {
        if (candidates.empty())
        {
            return std::unexpected(Error{.code = ErrorCode::InvalidParams,
                .message = std::string(tool) + ": no id matching `" + std::string(prefix) + "`"});
        }
        if (candidates.size() > 1)
        {
            std::string names;
            for (const auto& candidate : candidates)
            {
                names += (names.empty() ? "" : ", ") + candidate;
            }
            return std::unexpected(Error{.code = ErrorCode::InvalidParams,
                .message = std::string(tool) + ": id prefix `" + std::string(prefix) + "` is ambiguous; matches " + names});
        }
        return candidates.front();
    }
}
