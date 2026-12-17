// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// Every HTTP route run_http serves is
// registered through ONE RouteRecorder, which forwards each registration to
// run_http's httplib::Server unchanged and keeps {method, pattern}. The
// recorded table is the complete route list; tests/route_table_test.cpp
// compares it with the committed docs/api/routes.txt (one `METHOD pattern`
// per line, sorted by method then pattern, byte order, patterns exactly as
// registered -- regex patterns included).
//
// A wrapper, not a subclass: Server.hpp's include policy keeps <httplib.h>
// out of every header, so the recorder is declared against the forward
// declarations below and defined in RouteTable.cpp. It does NOT convert to
// httplib::Server&, so a register function cannot be handed the recorder and
// then register past it; a route registered directly on the raw
// httplib::Server is the one way around it -- run_http registers nothing that
// way.

#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace httplib
{
    struct Request;
    struct Response;
    class Server;
} // namespace httplib

namespace kaarne::Mcp
{
    struct RouteEntry
    {
        std::string method;  // "GET", "POST", "PUT", "PATCH", "DELETE", "OPTIONS"
        std::string pattern; // exactly as registered
    };

    class RouteRecorder
    {
    public:
        // The same type as httplib::Server::Handler.
        using Handler = std::function<void(const httplib::Request&, httplib::Response&)>;

        explicit RouteRecorder(httplib::Server& server) : server_(server) {}

        RouteRecorder(const RouteRecorder&) = delete;
        RouteRecorder& operator=(const RouteRecorder&) = delete;

        // Each forwards to the httplib::Server method of the same name.
        RouteRecorder& Get(const std::string& pattern, Handler handler);
        RouteRecorder& Post(const std::string& pattern, Handler handler);
        RouteRecorder& Put(const std::string& pattern, Handler handler);
        RouteRecorder& Patch(const std::string& pattern, Handler handler);
        RouteRecorder& Delete(const std::string& pattern, Handler handler);
        RouteRecorder& Options(const std::string& pattern, Handler handler);

        // In registration order.
        [[nodiscard]] const std::vector<RouteEntry>& routes() const { return routes_; }

    private:
        httplib::Server& server_;
        std::vector<RouteEntry> routes_;
    };

    // `METHOD pattern` lines, sorted by method then pattern (byte order).
    // A route registered twice is listed twice.
    [[nodiscard]] std::vector<std::string> sorted_route_lines(const std::vector<RouteEntry>& routes);

    // docs/api/routes.txt's lines: CR stripped, empty lines skipped. No
    // comment syntax -- every non-empty line is a route.
    [[nodiscard]] std::vector<std::string> parse_route_list(std::string_view text);

    struct RouteListDiff
    {
        std::vector<std::string> add;    // recorded, missing from the list
        std::vector<std::string> remove; // listed, not recorded
        bool unsorted = false;           // same lines, but the list is not in sorted order
        [[nodiscard]] bool empty() const { return add.empty() && remove.empty() && !unsorted; }
    };

    // `recorded` as sorted_route_lines returns it; `listed` as parse_route_list
    // returns it. Multiset difference, so a duplicated or a missing duplicate
    // line counts.
    [[nodiscard]] RouteListDiff diff_route_lists(const std::vector<std::string>& recorded, const std::vector<std::string>& listed);

    // The failure text: the lines to add to and remove from `list_name`.
    [[nodiscard]] std::string describe_route_list_diff(const RouteListDiff& diff, std::string_view list_name);
} // namespace kaarne::Mcp
