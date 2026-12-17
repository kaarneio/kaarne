// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include "kaarne/Mcp/Server.hpp"
#include "kaarne/Storage/Provenance.hpp"

#include <nlohmann/json.hpp>

#include <vector>

namespace kaarne::Mcp::Tools
{
    // search/graph.
    void register_search_tools(std::vector<Server::Tool>& tools);

    // The "why does this code exist" trail as JSON --
    // {root:{kind,id}, direction,
    // nodes[], edges[], truncated{}, warnings[]}. One serializer for both
    // surfaces: GET /api/provenance/trail and graph(trail="why").
    [[nodiscard]] nlohmann::json provenance_trail_json(const Storage::ProvenanceTrail& trail);

    // Changed and impacted symbols since a ref --
    // one serializer for GET /api/provenance/changes and graph(trail="changes").
    [[nodiscard]] nlohmann::json provenance_changes_json(const Storage::ProvenanceChanges& changes);
} // namespace kaarne::Mcp::Tools
