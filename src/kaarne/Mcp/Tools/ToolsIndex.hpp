// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include "kaarne/Error.hpp"
#include "kaarne/Indexing/EmbedBackfillJob.hpp"
#include "kaarne/Mcp/Server.hpp"
#include "kaarne/Mcp/ToolDeps.hpp"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <expected>
#include <optional>
#include <vector>

namespace kaarne::Mcp::Tools
{
    // index/forget_file/index_directory/task_status.
    void register_index_tools(std::vector<Server::Tool>& tools);

    // The embed
    // backfill's three operations as structured JSON, one wire shape shared by
    // index(action="embed"|"embed_status"|"embed_purge") and the
    // /api/embeddings/backfill|purge routes. Each expects to run on a
    // dispatching thread that holds dispatch_mutex_ when
    // `deps.dispatch_mutex_held_by_caller` says so (it releases it only
    // around the purge's WriteQueue wait); none makes a network call.
    [[nodiscard]] std::expected<nlohmann::json, Error> start_embed_backfill_json(
        ToolDeps& deps, int batch_size, std::optional<std::int64_t> creator_principal_id);
    [[nodiscard]] std::expected<nlohmann::json, Error> embed_backfill_status_json(ToolDeps& deps);
    [[nodiscard]] std::expected<nlohmann::json, Error> embed_purge_json(ToolDeps& deps, const Indexing::EmbedPurgeRequest& request);
} // namespace kaarne::Mcp::Tools
