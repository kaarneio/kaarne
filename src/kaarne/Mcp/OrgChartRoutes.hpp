// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The HTTP face of Storage/OrgChartStore, one workspace's declared organisations
// (strict JSON; a record with revisions; the file is import/export). Registered by Server::register_org_chart_routes
// (OrgChartRoutes.cpp), one call from register_api_routes:
//
//   GET  /api/workspaces/:slug/org-charts                  every chart, its newest revision        Viewer
//   GET  /api/workspaces/:slug/org-charts/:name            one chart: header, the revision asked   Viewer
//        (?revision=N, default the newest) with its parsed document, the revision list and `live`:
//        today's UTC day and, per node, who holds it and the four raw tiers spent
//   GET  /api/workspaces/:slug/org-charts/:name/export     the stored BYTES of that revision,     Viewer
//        raw (?revision=N), byte-identical (CRLF, BOM and key order kept)
//   PUT  /api/workspaces/:slug/org-charts/:name            a NEW revision of an existing chart;   Maintainer
//        body = the chart file's bytes, ?note=; the name in the bytes must be :name
//   POST /api/workspaces/:slug/org-charts/import           the same with the name taken from the  Maintainer
//        bytes; a new name becomes revision 1
//   POST /api/workspaces/:slug/org-charts/validate         the dry run: parse + invariants + the  Viewer
//        header rules, nothing written; {ok, ...} either way
//   PUT  /api/workspaces/:slug/org-charts/:name/default    pick :name as the workspace default   Maintainer
//        ({"default": false} releases it)
//
// Auth (visibility): a bearer principal that can see the workspace reads;
// writing and picking need Maintainer in THAT workspace (an instance admin
// passes). A workspace the caller cannot see answers 404, the same as an
// unknown slug. A device token is not on the device allowlist
// (DeviceRoutes.hpp) and is refused before any of this runs. A refused chart
// (shape, invariant, header rule) is 400 `invalid_org_chart` with one entry per
// problem in `problems`.
//
// Which chart governs a given plan/task is NOT decided here: resolve_org_chart
// (Storage/OrgChartStore.hpp), task -> plan -> workspace default -> none.

#include "kaarne/Storage/OrgChartStore.hpp"

#include <nlohmann/json.hpp>

#include <string>
#include <string_view>
#include <vector>

namespace kaarne::Mcp
{
    // The wire shape of a chart header (+ its newest revision).
    [[nodiscard]] nlohmann::json org_chart_row_json(const Storage::OrgChartRow& row);
    // The same row plus `readable` and `unreadableReason` (null while the newest revision parses; else the
    // refusal text): the field the Organisation page reads to say a chart governs nothing.
    [[nodiscard]] nlohmann::json org_chart_row_json(const Storage::OrgChartRow& row, std::string_view unreadable_reason);

    // The wire shape of one revision; `raw` is never included (export is the byte read).
    // `bytes` is the stored size when the row carries the bytes, else omitted.
    [[nodiscard]] nlohmann::json org_chart_revision_json(const Storage::OrgChartRevisionRow& row, bool with_size);

    // The lines of a refusal message after its headline, one per problem.
    [[nodiscard]] std::vector<std::string> org_chart_problem_lines(std::string_view message);
} // namespace kaarne::Mcp
