// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include <algorithm>
#include <cstddef>
#include <iterator>
#include <optional>
#include <vector>

namespace kaarne::Storage
{
    // The shared numbered-pagination convention: plain
    // LIMIT/OFFSET pages, not cursor/keyset or infinite scroll (this is
    // data, not a social media feed, so pages are the more logical shape).
    // `page` is 1-based throughout
    // Kaarne, matching the RepoStore::list_repo_files precedent that
    // predates this file (GET /api/repos/:id/files' own `page`/`pageSize`
    // query args) — an out-of-range page returns an empty page, never an
    // error.
    //
    // This header is deliberately generic: Storage::search
    // is the first consumer, and Plans/Goals pagination
    // (a separate feature) is a planned second one. What's actually shared
    // between them is the REQUEST convention below (`resolve_page_request`
    // — param names, default, and cap) and the RESPONSE envelope shape
    // (`page`/`pageSize`/`hasMore` — or `total` where a cheap exact count
    // exists, e.g. list_repo_files' own single-table COUNT(*)) — not
    // necessarily identical SQL mechanics. A plain SQL-backed list (one
    // table, no cross-source ranking/merge) should do real `LIMIT ?
    // OFFSET ?` + `COUNT(*)` directly, the way list_repo_files already
    // does, and report an exact `total`. `slice_page` below exists for
    // the other shape: a caller (like Storage::search, whose ranking
    // spans FTS + exact-match + optional semantic candidates merged
    // in-memory, and — for scope="all" — three further-merged arms) that
    // already has its full ranked/sorted candidate set in memory before
    // slicing, where an exact `total` isn't cheaply well-defined the same
    // way and `hasMore` is the honest answer instead.
    constexpr int kDefaultPageSize = 25;
    constexpr int kMaxPageSize = 100;
    // A defensive depth cap, not a UI limit — resolve_page_request clamps
    // rather than rejects an absurd `page` the same way it clamps
    // `pageSize`, so a caller can't force an unbounded internal candidate
    // gather (Storage::search scales its own internal FTS candidate cap
    // off of `offset + pageSize`, so an unclamped `page` in the millions
    // would otherwise translate into an unbounded SQL LIMIT).
    constexpr int kMaxPage = 10000;

    struct PageRequest
    {
        int page{1};
        int page_size{kDefaultPageSize};
    };

    // Boundary validation (this project's "validate at the boundary"
    // discipline — the same place `search`'s pre-pagination `limit`
    // argument is already clamped, in ToolsSearch.cpp's handler, not
    // inside Storage::search itself): every caller — the MCP `search`
    // tool, `GET /api/search`, and any future paginated endpoint — should
    // parse its raw `page`/`pageSize` query args through this one
    // function instead of hand-rolling its own clamp, so the convention
    // (default 25, cap 100) lives in exactly one place.
    //
    // Both args are `nullopt` when the caller omitted them entirely
    // (JSON/query-string field absent) — distinct from "present but
    // zero/negative", though both paths land on the same clamped result:
    // omitted `page` defaults to 1; omitted `pageSize` defaults to
    // `kDefaultPageSize`; a given-but-out-of-range value clamps into
    // range rather than erroring (an absurd `pageSize` like 100000 is
    // refused by clamping down to `kMaxPageSize`, not by trusting caller
    // input) — matching `limit`'s own established leniency convention
    // (ToolsSearch.cpp: clamp to [1, 200], never InvalidParams for an
    // out-of-range number).
    [[nodiscard]] inline PageRequest resolve_page_request(std::optional<int> page, std::optional<int> page_size)
    {
        PageRequest request;
        request.page = page ? std::clamp(*page, 1, kMaxPage) : 1;
        request.page_size = page_size ? std::clamp(*page_size, 1, kMaxPageSize) : kDefaultPageSize;
        return request;
    }

    // Slices one page out of `all` — a candidate set the caller has
    // already gathered/ranked/sorted in full (or, cheaply, one row past
    // where this page ends; see Storage::search's own internal-limit
    // comment for why fetching exactly `offset + pageSize + 1` rather
    // than the whole corpus is enough to answer `has_more` honestly
    // without a second, differently-shaped COUNT query). An out-of-range
    // page (`offset >= all.size()`) returns an empty vector and
    // `has_more = false`, never an error — same convention
    // list_repo_files already established for a plain SQL-backed page.
    template <typename T>
    [[nodiscard]] std::vector<T> slice_page(std::vector<T>& all, const PageRequest& request, bool& has_more)
    {
        const std::size_t offset = static_cast<std::size_t>(request.page - 1) * static_cast<std::size_t>(request.page_size);
        if (offset >= all.size())
        {
            has_more = false;
            return {};
        }
        const std::size_t end = std::min(all.size(), offset + static_cast<std::size_t>(request.page_size));
        has_more = all.size() > end;
        return std::vector<T>(
            std::make_move_iterator(all.begin() + static_cast<std::ptrdiff_t>(offset)),
            std::make_move_iterator(all.begin() + static_cast<std::ptrdiff_t>(end)));
    }
} // namespace kaarne::Storage
