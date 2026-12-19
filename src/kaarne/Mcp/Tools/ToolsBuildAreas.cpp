// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Mcp/Tools/ToolsBuildAreas.hpp"

#include "kaarne/Orchestrator/Worktree.hpp"
#include "kaarne/Utf8Path.hpp"


#include <algorithm>
#include <cctype>
#include <fstream>
#include <set>
#include <system_error>

namespace kaarne::Mcp::Tools::TestScope
{
    namespace
    {
        inline constexpr int kAreaListGitTimeoutMs = 15000;

        [[nodiscard]] bool ends_with(std::string_view text, std::string_view suffix)
        {
            return text.size() >= suffix.size() && text.substr(text.size() - suffix.size()) == suffix;
        }

        [[nodiscard]] std::string forward_slashes(std::string text)
        {
            std::replace(text.begin(), text.end(), '\\', '/');
            while (text.starts_with("./"))
            {
                text.erase(0, 2);
            }
            return text;
        }

        void add_unique(std::vector<std::string>& into, const std::string& value)
        {
            if (std::find(into.begin(), into.end(), value) == into.end())
            {
                into.push_back(value);
            }
        }

        [[nodiscard]] std::string join(const std::vector<std::string>& items, std::string_view sep)
        {
            std::string out;
            for (const auto& item : items)
            {
                if (!out.empty())
                {
                    out += sep;
                }
                out += item;
            }
            return out;
        }

        [[nodiscard]] const AreaDef* find_area(const AreaList& areas, std::string_view area_id)
        {
            const auto area = std::find_if(areas.areas.begin(), areas.areas.end(), [&](const AreaDef& a) { return a.id == area_id; });
            return area == areas.areas.end() ? nullptr : &*area;
        }

        inline constexpr std::size_t kAreaListReadBytes = 0;
    } // namespace

    bool area_scope_available()
    {
        return false;
    }

    std::string area_scope_unavailable_text()
    {
        return "The area scope is not available in this build. Every other scope works as usual: use scope=touched";
    }

    AreaListRead area_list_unavailable()
    {
        AreaListRead out;
        out.reason = std::string(kAreaScopeUnavailableReason);
        out.message = area_scope_unavailable_text();
        return out;
    }

    std::expected<AreaList, std::string> parse_area_list(std::string_view text)
    {
        (void)text;
        return std::unexpected(area_scope_unavailable_text());
    }

    AreaListRead read_area_list(const std::filesystem::path& working_dir, std::string_view lane_base)
    {
        if (!area_scope_available())
        {
            return area_list_unavailable();
        }
        AreaListRead out;
        std::string text;
        if (!lane_base.empty())
        {
            out.source = "base " + std::string(lane_base);
            const std::string spec = std::string(lane_base) + ":" + std::string(kAreaListPath);
            // Missing vs unreadable: `cat-file -t` answers "blob" for a file, exits non-zero when the path is not in the commit.
            auto kind = Orchestrator::run_git_bounded(working_dir, {"cat-file", "-t", spec}, kAreaListGitTimeoutMs);
            if (!kind)
            {
                out.reason = std::string(kAreaListUnreadableReason);
                out.message = std::string(kAreaListPath) + " could not be read at " + out.source + ": " + kind.error().message;
                return out;
            }
            std::string kind_text = kind->second;
            while (!kind_text.empty() && std::isspace(static_cast<unsigned char>(kind_text.back())) != 0)
            {
                kind_text.pop_back();
            }
            if (kind->first != 0 || kind_text != "blob")
            {
                out.reason = std::string(kAreaListMissingReason);
                out.message = std::string(kAreaListPath) + " does not exist at " + out.source +
                    " -- the area scope needs the area list (every other scope is unaffected; use scope=touched)";
                return out;
            }
            auto shown = Orchestrator::run_git_bounded(working_dir, {"show", spec}, kAreaListGitTimeoutMs);
            if (!shown || shown->first != 0)
            {
                out.reason = std::string(kAreaListUnreadableReason);
                out.message = std::string(kAreaListPath) + " could not be read at " + out.source + ": " +
                    (shown ? "git show exited " + std::to_string(shown->first) : shown.error().message);
                return out;
            }
            text = std::move(shown->second);
        }
        else
        {
            out.source = "working tree";
            const std::filesystem::path file = working_dir / "tests" / "area-list"; // kAreaListPath
            std::error_code ec;
            if (!std::filesystem::is_regular_file(file, ec))
            {
                out.reason = std::string(kAreaListMissingReason);
                out.message = std::string(kAreaListPath) + " does not exist in the working tree " + kaarne::utf8_string(working_dir) +
                    " -- the area scope needs the area list (every other scope is unaffected; use scope=touched)";
                return out;
            }
            std::ifstream in(file, std::ios::binary);
            text.resize(kAreaListReadBytes);
            in.read(text.data(), static_cast<std::streamsize>(text.size()));
            text.resize(static_cast<std::size_t>(std::max<std::streamsize>(0, in.gcount())));
            if (in.bad())
            {
                out.reason = std::string(kAreaListUnreadableReason);
                out.message = std::string(kAreaListPath) + " could not be read in the working tree " + kaarne::utf8_string(working_dir);
                return out;
            }
        }
        auto parsed = parse_area_list(text);
        if (!parsed)
        {
            out.reason = std::string(kAreaListRefusedReason);
            out.message = std::string(kAreaListPath) + " at " + out.source + ": " + parsed.error();
            return out;
        }
        out.areas = std::move(*parsed);
        return out;
    }

    bool area_list_has(const AreaList& areas, std::string_view area_id)
    {
        return find_area(areas, area_id) != nullptr;
    }

    bool path_inside_area(std::string_view raw, const AreaDef& area)
    {
        const std::string path = forward_slashes(std::string(raw));
        if (path.empty() || path_always_outside_areas(path))
        {
            return false;
        }
        // A changed test file: a direct child tests/<x>.cpp (main*.cpp was refused above).
        if (path.starts_with("tests/") && path.find('/', 6) == std::string::npos && ends_with(path, ".cpp") &&
            path != "tests/.cpp")
        {
            return true;
        }
        (void)area;
        return false;
    }

    AreaSelection select_area(const AreaList& areas, std::string_view area_id, AreaDepth depth, const std::vector<std::string>& changed_paths,
        const ImpactMap& map, const WebPaths& web, const std::vector<std::string>& desktop_paths)
    {
        AreaSelection out;
        out.area_id = std::string(area_id);
        out.depth = depth;
        for (const auto& raw : changed_paths)
        {
            std::string path = forward_slashes(raw);
            if (!path.empty())
            {
                add_unique(out.changed_paths, path);
            }
        }
        if (out.changed_paths.empty())
        {
            out.refusal = std::string(kAreaEmptyDiffReason);
            return out;
        }
        const AreaDef* area = find_area(areas, area_id);
        if (area == nullptr)
        {
            out.refusal = std::string(kAreaUnknownReason);
            return out;
        }
        for (const auto& path : out.changed_paths)
        {
            if (!path_inside_area(path, *area))
            {
                out.outside.push_back(path);
            }
        }
        if (!out.outside.empty())
        {
            out.refusal = std::string(kAreaOutsideReason);
            return out;
        }

        // Inside the area: the Touched selection over the same diff gives the include map's reach (with its hub and
        // fan-out rules), the changed test files, today's touched-exclusive set, and the web / desktop phases.
        out.touched = select(Kind::Touched, out.changed_paths, map, web, desktop_paths);
        std::set<std::string> listed(area->tests.begin(), area->tests.end());
        listed.insert(areas.always_files.begin(), areas.always_files.end());
        std::set<std::string> files = listed;
        files.insert(out.touched.impacted_test_files.begin(), out.touched.impacted_test_files.end());
        out.concurrent_files.assign(files.begin(), files.end());
        out.changed_test_files = out.touched.touched_test_files;
        std::set<std::string> incomplete;
        for (const auto& change : out.touched.changes)
        {
            if (change.rule == "direct")
            {
                continue; // a changed test file runs by its own rule, not because the include map reached it
            }
            for (const auto& file : change.tests)
            {
                if (!listed.contains(file))
                {
                    incomplete.insert(file);
                }
            }
        }
        out.list_incomplete.assign(incomplete.begin(), incomplete.end());
        out.exclusive_test_files = out.touched.exclusive_test_files;
        out.guards = areas.always_cases;
        return out;
    }

    std::string unknown_area_text(const AreaList& areas, std::string_view area_id)
    {
        std::vector<std::string> ids;
        for (const auto& area : areas.areas)
        {
            ids.push_back(area.id);
        }
        return "`area` \"" + std::string(area_id) + "\" is not an area of the area list (known: " +
            (ids.empty() ? std::string("none") : join(ids, ", ")) + ")";
    }
} // namespace kaarne::Mcp::Tools::TestScope
