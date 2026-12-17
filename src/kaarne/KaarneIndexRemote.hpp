// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include <string>

namespace kaarne
{
    // negotiate/upload-blobs/commit against a
    // running Kaarne server's ingest wire, then bounded-poll task_status
    // until the commit job reaches a terminal state. A plain HTTP/JSON
    // client of the wire — never touches kaarne::Mcp types (this CLI links
    // kaarne_core only, never kaarne_mcp; see KaarneIndex.cpp's own comment).
    // Returns the process exit code (0 = success, 1 = any failure).
    [[nodiscard]] int run_remote_index(
        const std::string& server_url,
        const std::string& token,
        const std::string& workspace,
        const std::string& repo,
        const std::string& extension,
        const std::string& language,
        const std::string& path);
} // namespace kaarne
