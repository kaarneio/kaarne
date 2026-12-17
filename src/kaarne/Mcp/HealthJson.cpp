// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Mcp/HealthJson.hpp"

#include "kaarne/Mcp/BuildInfo.hpp"

#include <algorithm>
#include <chrono>
#include <string>
#include <vector>

namespace kaarne::Mcp
{
    nlohmann::json hang_health_json(const Storage::HangHealthSnapshot& snapshot)
    {
        // One entry per (kind, name,
        // site), in first-seen order -- the watchdog pushes one row per
        // slow-io span, and identical spans would otherwise flood the banner. The
        // web side (web/healthBanner.js) groups by the same key and reads
        // `count` / `oldestAgeMs` when present, an older daemon's ungrouped
        // list included.
        struct Group
        {
            const Storage::HangStall* oldest = nullptr;
            long long count = 0;
            bool critical = false;
            std::string dump_path;
        };
        std::vector<Group> groups;
        for (const auto& stall : snapshot.stalls)
        {
            const auto it = std::find_if(groups.begin(), groups.end(), [&](const Group& g) {
                return g.oldest->kind == stall.kind && g.oldest->name == stall.name && g.oldest->site == stall.site;
            });
            Group& group = it != groups.end() ? *it : groups.emplace_back(Group{.oldest = &stall});
            ++group.count;
            if (stall.age_ms > group.oldest->age_ms)
            {
                group.oldest = &stall;
            }
            group.critical = group.critical || stall.severity == "critical";
            if (group.dump_path.empty())
            {
                group.dump_path = stall.dump_path; // every member of a slow-io episode shares one dump: once is enough
            }
        }
        nlohmann::json stalls = nlohmann::json::array();
        for (const auto& group : groups)
        {
            const Storage::HangStall& stall = *group.oldest;
            stalls.push_back({
                {"kind", stall.kind},
                {"name", stall.name},
                {"site", stall.site},
                {"ageMs", stall.age_ms}, // = oldestAgeMs: a client that reads only ageMs shows the worst member
                {"limitMs", stall.limit_ms},
                {"severity", group.critical ? std::string("critical") : stall.severity},
                {"dumpPath", group.dump_path},
                {"count", group.count},
                {"oldestAgeMs", stall.age_ms},
            });
        }
        nlohmann::json leads = nlohmann::json::array();
        for (const auto& lead : snapshot.leads)
        {
            leads.push_back({
                {"sessionId", lead.session_id},
                {"role", lead.role},
                {"contextTokens", lead.context_tokens},
                {"ageMs", lead.age_ms},
                {"warned", lead.warned},
            });
        }
        nlohmann::json sampled = nullptr;
        if (snapshot.sampled_at_unix_ms > 0)
        {
            sampled = to_iso_utc_seconds(std::chrono::system_clock::time_point(std::chrono::milliseconds(snapshot.sampled_at_unix_ms)));
        }
        return nlohmann::json{
            {"ok", snapshot.stalls.empty() && snapshot.leads.empty()},
            {"sampledAt", std::move(sampled)},
            {"stalls", std::move(stalls)},
            {"leads", std::move(leads)},
        };
    }

    nlohmann::json hang_health_json()
    {
        return hang_health_json(Storage::hang_health().snapshot());
    }
} // namespace kaarne::Mcp
