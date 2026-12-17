// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The prefix of the daemon's own column-0 banners in a build job's log
// (`<prefix>GATE-SLICES phase 1/2 "concurrent" ...`, `<prefix>GATE-WEB ...`, `<prefix>webtest ...`,
// `<prefix>PG CLUSTER ...`). Every reader (TestCaseHistory, pg_clusters_json, find_gate_filter_option, the job registry)
// takes exactly this one prefix: a log line with any other opening is not a banner.
// Header-only: BuildProfile, Orchestrator and Mcp all read it, none links the other for it.

#include <optional>
#include <string_view>

namespace kaarne::Build
{
    inline constexpr std::string_view kDaemonBannerPrefix = "Kaarne: ";

    // The text after the banner prefix when `line` starts with it, else nullopt.
    [[nodiscard]] inline std::optional<std::string_view> daemon_banner_body(std::string_view line)
    {
        if (line.starts_with(kDaemonBannerPrefix))
        {
            return line.substr(kDaemonBannerPrefix.size());
        }
        return std::nullopt;
    }

    // True when `line` is a daemon banner whose body starts with `head` (e.g. "GATE-SLICES phase ").
    [[nodiscard]] inline bool is_daemon_banner(std::string_view line, std::string_view head)
    {
        const auto body = daemon_banner_body(line);
        return body.has_value() && body->starts_with(head);
    }
} // namespace kaarne::Build
