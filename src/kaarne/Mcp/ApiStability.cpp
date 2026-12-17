// SPDX-License-Identifier: AGPL-3.0-or-later
// The route tier table; see ApiStability.hpp.

#include "kaarne/Mcp/ApiStability.hpp"

namespace kaarne::Mcp
{
    namespace
    {
        constexpr std::string_view kSince14 = "1.4.0";

        // The first rows: what the phone already depends on -- every rule of
        // kDeviceRouteAllowlist (DeviceRoutes.cpp), 38 -- plus GET /api/version and GET /api/status.
        // The device rows come first, in that list's order. Add a row for a route only deliberately:
        // it is a promise.
        constexpr ApiRouteRow kApiRouteTable[]{
            {"GET", "/api/me", ApiTier::Stable, kSince14},
            {"GET", "/api/workspaces", ApiTier::Stable, kSince14},
            {"GET", "/api/work/questions", ApiTier::Stable, kSince14},
            {"GET", "/api/work/questions/([^/]+)/attachments/([^/]+)", ApiTier::Stable, kSince14},
            {"GET", "/api/work/questions/([^/]+)/answer/attachments/([^/]+)", ApiTier::Stable, kSince14},
            {"GET", "/api/work/questions/([^/]+)/proposals/([^/]+)/attachments/([^/]+)", ApiTier::Stable, kSince14},
            {"GET", "/api/work/plans", ApiTier::Stable, kSince14},
            {"GET", "/api/work/plans/([^/]+)", ApiTier::Stable, kSince14},
            {"GET", "/api/work/plans/:id/doc", ApiTier::Stable, kSince14},
            {"GET", "/api/work/goals", ApiTier::Stable, kSince14},
            {"PATCH", "/api/work/questions/([^/]+)", ApiTier::Stable, kSince14},
            {"GET", "/api/inbox", ApiTier::Stable, kSince14},
            {"GET", "/api/inbox/:thread/messages", ApiTier::Stable, kSince14},
            {"GET", "/api/inbox/:thread/messages/:id/attachments/:n", ApiTier::Stable, kSince14},
            {"POST", "/api/inbox/:thread/read", ApiTier::Stable, kSince14},
            {"PATCH", "/api/inbox/:thread", ApiTier::Stable, kSince14},
            {"POST", "/api/agent-sessions/:id/messages", ApiTier::Stable, kSince14},
            {"GET", "/api/workspaces/:slug/notifications", ApiTier::Stable, kSince14},
            {"POST", "/api/workspaces/:slug/notifications/:id/dismiss", ApiTier::Stable, kSince14},
            {"POST", "/api/agent-sessions", ApiTier::Stable, kSince14},
            {"GET", "/api/agent-sessions/:id", ApiTier::Stable, kSince14},
            {"GET", "/api/agent-sessions/:id/events", ApiTier::Stable, kSince14},
            {"GET", "/api/agent-sessions/:id/transcript", ApiTier::Stable, kSince14},
            {"GET", "/api/agent-sessions/:id/permission-requests", ApiTier::Stable, kSince14},
            {"GET", "/api/devices/self", ApiTier::Stable, kSince14},
            {"POST", "/api/devices/self/forget", ApiTier::Stable, kSince14},
            {"PATCH", "/api/work/tasks/([^/]+)", ApiTier::Stable, kSince14},
            {"GET", "/api/agent-sessions", ApiTier::Stable, kSince14},
            {"POST", "/api/agent-sessions/:id/resume", ApiTier::Stable, kSince14},
            {"GET", "/api/events", ApiTier::Stable, kSince14},
            {"GET", "/api/channels", ApiTier::Stable, kSince14},
            {"GET", "/api/channels/:ch/posts", ApiTier::Stable, kSince14},
            {"POST", "/api/channels/:ch/posts", ApiTier::Stable, kSince14},
            {"GET", "/api/channels/:ch/posts/:post/attachments/:n", ApiTier::Stable, kSince14},
            {"POST", "/api/channels/:ch/read", ApiTier::Stable, kSince14},
            {"POST", "/api/channels/:ch/members", ApiTier::Stable, kSince14},
            {"GET", "/api/inbox/:thread/participants", ApiTier::Stable, kSince14},
            {"POST", "/api/agent-sessions/:id/permission-requests/:requestId/decide", ApiTier::Stable, kSince14},
            {"GET", "/api/version", ApiTier::Stable, kSince14},
            {"GET", "/api/status", ApiTier::Stable, kSince14},
        };
    } // namespace

    std::span<const ApiRouteRow> api_route_table()
    {
        return kApiRouteTable;
    }

    std::string_view api_tier_name(ApiTier tier)
    {
        return tier == ApiTier::Stable ? "stable" : "internal";
    }

    ApiTier api_route_tier(std::string_view method, std::string_view pattern)
    {
        for (const auto& row : kApiRouteTable)
        {
            if (row.method == method && row.pattern == pattern)
            {
                return row.tier;
            }
        }
        return ApiTier::Internal;
    }

    std::vector<std::string> tiered_route_lines(const std::vector<std::string>& lines)
    {
        std::vector<std::string> out;
        out.reserve(lines.size());
        for (const auto& line : lines)
        {
            const auto space = line.find(' ');
            const std::string_view method = std::string_view(line).substr(0, space);
            const std::string_view pattern = space == std::string::npos ? std::string_view{} : std::string_view(line).substr(space + 1);
            out.push_back(line + " " + std::string(api_tier_name(api_route_tier(method, pattern))));
        }
        return out;
    }
} // namespace kaarne::Mcp
