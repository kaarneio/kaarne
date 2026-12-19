// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The area scope of `build action=test`: the area list and what it selects. This header and its one translation unit
// (ToolsBuildAreas.cpp) are the only place the build tool reaches the area reader: the reader of the area list and the
// glob that matches an area's `sources` live outside the build tool. Nothing here names a type of that reader: the list
// comes back as the plain structs below.
//
// A build without the area reader still has every function here. There the area scope is refused with
// area_scope_unavailable_text() before the list is read; every other scope does not use this header and behaves the
// same in both builds.

#include "kaarne/Mcp/Tools/ToolsBuildTestScope.hpp"

#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace kaarne::Mcp::Tools::TestScope
{
    // One area of the list: its id, the globs of its source files, the test files (names in tests/) that belong to it.
    struct AreaDef
    {
        std::string id;
        std::vector<std::string> sources;
        std::vector<std::string> tests;
    };

    // The area list as the build tool uses it: the areas in the order of the file, and the `always` block.
    struct AreaList
    {
        std::vector<AreaDef> areas;
        std::vector<std::string> always_files; // test file names that run with every area
        std::vector<std::string> always_cases; // doctest case-name patterns that run with every area
    };

    inline constexpr std::string_view kAreaListPath = "tests/area-list";
    inline constexpr std::string_view kAreaListMissingReason = "area-list-missing";
    inline constexpr std::string_view kAreaListRefusedReason = "area-list-refused";
    inline constexpr std::string_view kAreaListUnreadableReason = "area-list-unreadable";
    // The build was made without the area reader: the area scope cannot run in it.
    inline constexpr std::string_view kAreaScopeUnavailableReason = "area-scope-unavailable";

    // Whether this build can run the area scope (it was built with the area reader).
    [[nodiscard]] bool area_scope_available();
    // The plain reason a build without the area reader gives for the area scope.
    [[nodiscard]] std::string area_scope_unavailable_text();

    struct AreaListRead
    {
        std::optional<AreaList> areas;
        // "" (read) | kAreaListMissingReason | kAreaListRefusedReason | kAreaListUnreadableReason | kAreaScopeUnavailableReason
        std::string reason;
        std::string message; // why, when `reason` is set
        std::string source;  // "base <sha>" | "working tree" | "" (not read)
    };

    // What read_area_list answers in a build without the area reader: nothing read, reason kAreaScopeUnavailableReason, the
    // message area_scope_unavailable_text().
    [[nodiscard]] AreaListRead area_list_unavailable();

    // The area list. WITH `lane_base` (the lane tip) the copy AT THE BASE counts (`git show <base>:<kAreaListPath>`
    // through the bounded git runner), so a change cannot widen the list that judges it; WITHOUT a base the working
    // tree's file. Runs git: call it outside the dispatch lock. Without the area reader: area_list_unavailable().
    [[nodiscard]] AreaListRead read_area_list(const std::filesystem::path& working_dir, std::string_view lane_base);

    // Reads the text of an area list. The error is the reader's refusal text. Without the area reader: the
    // error is area_scope_unavailable_text().
    [[nodiscard]] std::expected<AreaList, std::string> parse_area_list(std::string_view text);

    // Whether the list has an area with this id.
    [[nodiscard]] bool area_list_has(const AreaList& areas, std::string_view area_id);

    // Inside `area` = not always-outside, and either fits one of `area.sources` (the area reader's glob) or is a changed test
    // file: a direct child tests/<x>.cpp other than main*.cpp. `path` is repo-relative with '/'. Without the area
    // reader no source glob fits (the area scope is refused before this is reached).
    [[nodiscard]] bool path_inside_area(std::string_view path, const AreaDef& area);

    // `areas`: the list read for this job (with a base: the copy at the base; without: the working tree's, so a change
    // cannot widen the list that judges it). `map`: the impact map built from the worktree's tree. A refusal is decided
    // in this order: an empty diff, an unknown area id, any changed file outside the area.
    [[nodiscard]] AreaSelection select_area(const AreaList& areas, std::string_view area_id, AreaDepth depth, const std::vector<std::string>& changed_paths,
        const ImpactMap& map, const WebPaths& web, const std::vector<std::string>& desktop_paths = {});

    // The submit refusal for an id the list does not have; the known ids are listed.
    [[nodiscard]] std::string unknown_area_text(const AreaList& areas, std::string_view area_id);
} // namespace kaarne::Mcp::Tools::TestScope
