// SPDX-License-Identifier: AGPL-3.0-or-later
// See RouteTable.hpp.

#include "kaarne/Mcp/RouteTable.hpp"

#include <httplib.h>

#include <algorithm>
#include <iterator>
#include <tuple>
#include <type_traits>
#include <utility>

namespace kaarne::Mcp
{
    static_assert(std::is_same_v<RouteRecorder::Handler, httplib::Server::Handler>,
        "RouteRecorder::Handler must stay httplib::Server::Handler, so forwarding changes nothing");

    RouteRecorder& RouteRecorder::Get(const std::string& pattern, Handler handler)
    {
        routes_.push_back({"GET", pattern});
        server_.Get(pattern, std::move(handler));
        return *this;
    }

    RouteRecorder& RouteRecorder::Post(const std::string& pattern, Handler handler)
    {
        routes_.push_back({"POST", pattern});
        server_.Post(pattern, std::move(handler));
        return *this;
    }

    RouteRecorder& RouteRecorder::Put(const std::string& pattern, Handler handler)
    {
        routes_.push_back({"PUT", pattern});
        server_.Put(pattern, std::move(handler));
        return *this;
    }

    RouteRecorder& RouteRecorder::Patch(const std::string& pattern, Handler handler)
    {
        routes_.push_back({"PATCH", pattern});
        server_.Patch(pattern, std::move(handler));
        return *this;
    }

    RouteRecorder& RouteRecorder::Delete(const std::string& pattern, Handler handler)
    {
        routes_.push_back({"DELETE", pattern});
        server_.Delete(pattern, std::move(handler));
        return *this;
    }

    RouteRecorder& RouteRecorder::Options(const std::string& pattern, Handler handler)
    {
        routes_.push_back({"OPTIONS", pattern});
        server_.Options(pattern, std::move(handler));
        return *this;
    }

    std::vector<std::string> sorted_route_lines(const std::vector<RouteEntry>& routes)
    {
        std::vector<RouteEntry> sorted = routes;
        // std::string's operator< compares through char_traits<char>, i.e. as unsigned bytes.
        std::sort(sorted.begin(), sorted.end(),
            [](const RouteEntry& a, const RouteEntry& b) { return std::tie(a.method, a.pattern) < std::tie(b.method, b.pattern); });
        std::vector<std::string> lines;
        lines.reserve(sorted.size());
        for (const auto& route : sorted)
        {
            lines.push_back(route.method + " " + route.pattern);
        }
        return lines;
    }

    std::vector<std::string> parse_route_list(std::string_view text)
    {
        std::vector<std::string> lines;
        while (!text.empty())
        {
            const auto eol = text.find('\n');
            std::string_view line = text.substr(0, eol);
            text = eol == std::string_view::npos ? std::string_view{} : text.substr(eol + 1);
            if (!line.empty() && line.back() == '\r')
            {
                line.remove_suffix(1);
            }
            if (!line.empty())
            {
                lines.emplace_back(line);
            }
        }
        return lines;
    }

    RouteListDiff diff_route_lists(const std::vector<std::string>& recorded, const std::vector<std::string>& listed)
    {
        RouteListDiff diff;
        std::vector<std::string> recorded_sorted = recorded;
        std::vector<std::string> listed_sorted = listed;
        std::sort(recorded_sorted.begin(), recorded_sorted.end());
        std::sort(listed_sorted.begin(), listed_sorted.end());
        std::set_difference(recorded_sorted.begin(), recorded_sorted.end(), listed_sorted.begin(), listed_sorted.end(),
            std::back_inserter(diff.add));
        std::set_difference(listed_sorted.begin(), listed_sorted.end(), recorded_sorted.begin(), recorded_sorted.end(),
            std::back_inserter(diff.remove));
        diff.unsorted = diff.add.empty() && diff.remove.empty() && listed != recorded;
        return diff;
    }

    std::string describe_route_list_diff(const RouteListDiff& diff, std::string_view list_name)
    {
        std::string out;
        if (!diff.add.empty())
        {
            out += "add to " + std::string(list_name) + " (registered, not listed):\n";
            for (const auto& line : diff.add)
            {
                out += "+ " + line + "\n";
            }
        }
        if (!diff.remove.empty())
        {
            out += "remove from " + std::string(list_name) + " (listed, not registered):\n";
            for (const auto& line : diff.remove)
            {
                out += "- " + line + "\n";
            }
        }
        if (diff.unsorted)
        {
            out += std::string(list_name) + " lists the registered routes but not in sorted order (method, then pattern, byte order)\n";
        }
        return out;
    }
} // namespace kaarne::Mcp
