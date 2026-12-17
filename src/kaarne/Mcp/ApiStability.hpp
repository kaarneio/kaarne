// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The API tier table: which HTTP routes are `stable`
// (a promise to outside clients) and which are `internal` (everything else).
// ONE table in the style of kDeviceRouteAllowlist (DeviceRoutes.cpp): a route
// with no row is internal. `pattern` is written exactly as docs/api/routes.txt
// (and RouteRecorder) spells the route -- a regex pattern such as
// `/api/work/plans/([^/]+)` where the route is registered as a regex, `:id`
// where it is registered with a named segment -- so a row is found by an
// exact string compare, never by interpretation.
//
// The table does not change what any route does: nothing reads it at request
// time yet. tests/route_table_test.cpp pins it to the routes run_http
// registers and to the phone allow-list (DeviceRoutes.hpp), and writes the
// tier as the third field of every line of docs/api/routes.txt.
//
// Pure: no I/O, no httplib, no Storage.

#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace kaarne::Mcp
{
    enum class ApiTier
    {
        Stable,
        Internal,
    };

    struct ApiRouteRow
    {
        std::string_view method;  // "GET", "POST", "PATCH", ...
        std::string_view pattern; // exactly as docs/api/routes.txt writes it
        ApiTier tier;
        std::string_view since;          // the release whose notes first promise the route
        std::string_view deprecated = {}; // empty = not deprecated; else the release that deprecated it
    };

    // Every route that has a row. A route not listed here is internal.
    [[nodiscard]] std::span<const ApiRouteRow> api_route_table();

    // "stable" / "internal".
    [[nodiscard]] std::string_view api_tier_name(ApiTier tier);

    // The tier of `method pattern`: its row's tier, Internal when it has none.
    [[nodiscard]] ApiTier api_route_tier(std::string_view method, std::string_view pattern);

    // `METHOD pattern` lines (sorted_route_lines' output) -> `METHOD pattern tier`
    // lines, same order. docs/api/routes.txt's format.
    [[nodiscard]] std::vector<std::string> tiered_route_lines(const std::vector<std::string>& lines);
} // namespace kaarne::Mcp
