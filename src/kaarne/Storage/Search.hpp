// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include "kaarne/Embedding/Provider.hpp"
#include "kaarne/Error.hpp"
#include "kaarne/Storage/Database.hpp"
#include "kaarne/Storage/MemoryStore.hpp"
#include "kaarne/Storage/Pagination.hpp"

#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace kaarne::Vector
{
    class Store;
} // namespace kaarne::Vector

namespace kaarne::Storage
{
    // Named sub-scores rather than one opaque number: when a result ranks wrong, this shows which arm
    // did it. `bm25`/`semantic_cosine` are nullopt (not 0) when that signal
    // genuinely wasn't computed for this hit — an absent signal and a
    // genuinely orthogonal one must not look the same.
    struct SearchScore
    {
        double total{};
        std::optional<double> bm25;            // present only for a symbol_fts MATCH hit
        double exact_name{};                   // 1.0 if query == name, case-insensitive
        double qualified_prefix{};             // 1.0 if qualified_name starts with query, case-insensitive
        std::optional<double> semantic_cosine; // always nullopt until embeddings exist (steps 10-11)
        double kind_weight{};                  // small bonus for callable kinds (function_definition, constructor_definition)
        double recency{};                      // reserved, not computed yet
    };

    // A hit is either a symbol or a memory — `result_type` says which, and
    // only that half of the fields below is populated (the rest stay at
    // their default, empty/zero value). One shape for both rather than two
    // parallel result types, so `scope: "all"` can return one ranked list
    // with code and memory hits genuinely interleaved by score, not two
    // separate lists a caller has to merge itself.
    struct SearchHit
    {
        std::string result_type; // "symbol" | "memory"

        // result_type == "symbol"
        std::string symbol_id;
        std::string kind;
        std::string name;
        std::string qualified_name;
        std::string signature;
        std::string path;
        std::uint32_t start_line{};
        std::uint32_t end_line{};
        // Shared with this symbol's declaration/definition counterpart once
        // resolve_entity_ids has paired them; nullopt otherwise (no
        // counterpart, or an ambiguous group left unresolved on purpose —
        // see SymbolStore::resolve_entity_ids).
        std::optional<std::string> entity_id;

        // The repo this symbol belongs to (repo.root_path — canonical
        // "workspace_slug/repo_key" post-doc-13, a raw filesystem path for
        // legacy rows). /api/search's per-hit `repo`
        // column; also lets an API-layer workspace filter work by prefix
        // without a second query per hit.
        std::string repo_root;

        // result_type == "memory"
        std::string memory_id;
        std::string title;
        std::string body;

        // result_type == "work" — a plan or task hit
        // out of the shared work_fts corpus; `title`/`body` above are
        // populated for these too (body = a plan's summary / a task's
        // body). `work_status` rides along because a work item's status
        // is usually WHY it was searched for ("what happened to X?").
        std::string work_id;
        std::string work_kind; // "plan" | "task"
        std::string work_status;

        SearchScore score;

        // True when this hit
        // only surfaced via a looser rung of the relaxation ladder than an
        // exact match — a zero-hit exact-phrase query (symbol, memory, or
        // work — all three arms relax the same way) retried
        // as an OR-of-words, or a file-content hit reached only
        // through the ladder's final fallback rung (result_type ==
        // "file_line"; also forced true whenever
        // that rung runs at all — including alongside other, relaxed hits
        // from earlier arms, not just on a totally empty merge). An honest
        // signal that ranking/matching is looser than usual, not a silent
        // behavior change. Always false for a query that matched on the
        // first, exact-phrase/exact-name attempt of whichever arm(s)
        // found it.
        bool relaxed{};

        // For a memory or work hit that a rename / move job moved, the one moved line
        // ("moved from <old> to <new> on <date>; the text may still say <old>", Storage/NameOps.hpp); empty
        // otherwise. The hit's own text is never changed.
        std::string moved;
    };

    enum class SearchScope
    {
        Symbols,
        Memories,
        All,
        // Content hits alone (result_type == "file_line",
        // one row per matched line in a text-mode file — see
        // file_line_fts's own schema comment). Never reached implicitly
        // from Symbols/Memories; only All's own zero-hit fallback rung and
        // an explicit `scope: "files"` request ever query it.
        Files,
        // Plans and tasks (result_type == "work") out of
        // work_fts. Joins All's merge like memories do; scoping follows
        // the memory arm's permissive repo convention (work.repo_id is
        // nullable by design — most plans span repos), superseded plans
        // are unsearchable the same way superseded memories are, and
        // there's no visibility filter (work rows are team objects,
        // never private).
        Work,
    };

    // The one place "symbols"/"memories"/"files"/"work"/"all"
    // spelled as a lowercase string turns into a SearchScope value —
    // shared by the MCP `search` tool (ToolsSearch.cpp) and GET
    // /api/search (ApiRoutes.cpp) so the two callers can never drift on
    // what a given scope string means. nullopt means "not one of the five
    // recognized strings"; each call site owns its own policy for what to
    // do with that (the MCP tool errors on an unrecognized string, the
    // HTTP route falls back to its own default the same way it already
    // treats a malformed `page`) and for what an OMITTED `scope` argument
    // means (this function is only ever asked about a string that's
    // actually present).
    [[nodiscard]] std::optional<SearchScope> parse_search_scope(std::string_view scope_str);

    // An explicit
    // workspace narrowing for search(), the `workspace` argument of the
    // search tool and the session-derived default of an unscoped
    // stdio call. `workspace_id` set: symbols/file lines from that
    // workspace's repos plus every repo that belongs to no workspace;
    // memories whose workspace is that one or none AND whose repo (if any)
    // is one of those repos; work rows of that workspace. With
    // `follow_links` (search()'s own parameter) the workspaces it links to
    // (workspace_link.from_workspace_id = it) join the set, every hit from
    // them multiplied by the same rank discount the principal link
    // expansion uses. `workspace_id` nullopt = "global only": only repos
    // and memories that belong to no workspace (a cwd under no registered
    // repo), and no work rows (a work row always has a workspace).
    // Ignored when search()'s `repo_id` is given; when active it replaces
    // the principal visible-repos expansion (the caller authorized the
    // workspace before passing it — see ToolsSearch.cpp).
    struct SearchWorkspaceFilter
    {
        std::optional<std::int64_t> workspace_id;
    };

    // Lexical (FTS5 `bm25()`) + exact-name/qualified-prefix + optional
    // semantic search over `symbol_current` and/or `memory`, merged into one
    // ranked list via `SearchScore.total`.
    //
    // `provider` is nullopt by default — with no provider, behavior is
    // identical to the lexical-only search from steps 8-9 and
    // `semantic_cosine` stays nullopt on every hit (Decision E: embeddings
    // are optional throughout Kaarne). When a provider is given, the query
    // text is embedded once (shared across both symbol and memory search
    // when scope is "all", rather than one embed call per scope) and
    // matched through the vector store for
    // `representation`+`provider->model()` — both against existing lexical
    // candidates (so a hit found by FTS also gets a semantic_cosine) and as
    // its own top-K candidate source (so a paraphrase query with no literal
    // token overlap can still surface a hit FTS5 would never find). If the
    // provider fails to embed the query, or the store fails, the search
    // degrades to lexical-only instead of failing — one
    // attempt, no retry.
    //
    // `vector_store` is the store to ask; nullptr uses
    // Vector::default_store(). It reads on `db`, under whatever lock the caller
    // holds for `db`, like every other query here. `semantic_unavailable`, when
    // given, receives "semantic unavailable: <why>" if the provider or the store
    // failed, and is left alone otherwise: a caller that answers a person passes
    // it, so the answer can say the ranking was lexical only. When only some arms
    // of scope "all" got an answer before the store failed, those arms keep their
    // semantic scores and this is still set.
    //
    // `repo_id`, when given, scopes every one of the four query paths this
    // function touches (the FTS5 symbol query, the exact-name query, the
    // memory query, and the vector store's top_k) to that one repo: without
    // it the semantic read in particular loaded the ENTIRE
    // `embedding` table unfiltered (measured: 119 MB per search on a real
    // fixture). Symbols are always unambiguously scoped by `file.repo_id`
    // (NOT NULL — every symbol belongs to exactly one file, which belongs
    // to exactly one repo). Memories are scoped more permissively —
    // `memory.repo_id = ? OR memory.repo_id IS NULL` — because
    // `memory.repo_id` is optional by design (a memory
    // can be about a whole workspace, not one project), and a strict
    // equality filter would silently hide every memory written before this
    // column existed (the migration default is
    // `repo_id = NULL` for exactly that reason) the moment a caller
    // started passing `repo_id` at all.
    //
    // `nullopt` (the default) means unscoped — today's original behavior,
    // preserved exactly, since no caller passes a real value yet: nothing
    // upstream of this function currently knows which repo a request
    // belongs to (that's the bearer-token/principal
    // work). This parameter is the query-layer CAPABILITY; wiring a real,
    // mandatory value into every call site is deliberately left to that
    // work, once there is an authenticated
    // principal to derive it from.
    // `viewer_principal_id`, the visibility filter,
    // applied only to the memory half of a search: nullopt (the operator)
    // sees every memory regardless of `visibility`; a real principal only
    // sees `visibility = 'workspace'` rows plus their own `'private'` ones.
    // Symbols have no visibility concept and are unaffected either way.
    // Separately, with no `repo_id` and no `workspace_filter`, a real
    // principal's symbol AND file-line hits are limited to the repos it may
    // read (visible_repo_ids, plus repo_link additions with follow_links);
    // brought the file-line arm (scope Files and All's
    // fallback) under that rule -- it used to read every repo.
    //
    // `kinds` applies
    // only to the memory half too: given, an ALLOW-list (only those exact
    // `memory.kind` values surface); nullopt (the default), a single
    // built-in exclusion — kind='session' is left OUT of ordinary search
    // results, since a session-boundary record is log-shaped and
    // recency-queried, not what a lexical/semantic query over facts and
    // decisions wants mixed in (a noise-discipline
    // concern). The `digest` tool never goes through this function for its
    // own session-record section — it reads list_memory_overviews
    // directly — so this default has no effect on "where we left off."
    // `follow_links` — the per-query opt-out
    // ("followLinks:false or scoping to an explicit repo"): true (the
    // default) default-expands an unscoped search into every workspace
    // this principal's own workspaces link to (read-only, rank-discounted
    // — see kLinkedWorkspaceDownweight in Search.cpp); false drops those
    // repos out of the visible set entirely, same as if no link existed.
    // Only meaningful when `repo_id` is absent AND `viewer_principal_id`
    // is a real principal — the same `scope_to_visible_repos` gate the
    // expansion itself is gated on; an explicit `repo_id` already bypasses
    // the whole visible-repos mechanism (the OTHER named opt-out
    // path), so `follow_links` has nothing to do in that case either.
    [[nodiscard]] std::expected<std::vector<SearchHit>, Error> search(
        Database& db,
        std::string_view query,
        SearchScope scope,
        int limit,
        const Embedding::Provider* provider = nullptr,
        std::string_view representation = "code",
        std::optional<std::int64_t> repo_id = std::nullopt,
        std::optional<std::int64_t> viewer_principal_id = std::nullopt,
        const std::optional<std::vector<std::string>>& kinds = std::nullopt,
        bool follow_links = true,
        const std::optional<SearchWorkspaceFilter>& workspace_filter = std::nullopt,
        Vector::Store* vector_store = nullptr,
        std::optional<std::string>* semantic_unavailable = nullptr);

    // The paginated sibling of the `limit`-only `search`
    // overload above. A distinct overload (PageRequest, not `int`, so
    // overload resolution never confuses the two — every one of this
    // function's ~30 pre-existing call sites across the test suite,
    // ToolsMemory.cpp's `recall`, and the pre-pagination shape of
    // `GET /api/search` keeps calling the old `int limit` overload
    // completely unchanged) rather than adding pagination params to the
    // existing signature, which would have forced every one of those call
    // sites to learn a new argument shape for a capability most of them
    // don't want (`recall`'s internal candidate search, for one, has no
    // "page" concept at all — it just wants its own top-N).
    //
    // Both overloads share one core implementation (this project's
    // "don't duplicate pagination logic at two layers" rule, applied
    // here too, not just across the MCP tool/HTTP route): this one
    // internally asks the shared arms for `offset + page_size + 1`
    // results — one row past this page's own boundary — sorts/merges
    // exactly like the `limit` overload already does for every scope,
    // and then slices out just this page (Pagination.hpp's
    // `slice_page`). The "+1" is what makes `SearchPage::has_more` cheap
    // and honest without a second, differently-shaped COUNT query: if
    // that one extra row exists, there's more; if the arms returned
    // fewer than `offset + page_size + 1` rows at all, that short count
    // IS the true total and `has_more` is exactly `count > offset +
    // page_size` — never an under- or over-count, because no arm ever
    // silently truncates below what it was asked for.
    struct SearchPage
    {
        std::vector<SearchHit> hits;
        int page{1};
        int page_size{kDefaultPageSize};
        // Cheaper honesty than an exact `total` (see PageRequest's own
        // doc comment in Pagination.hpp for why): scope="all" merges
        // three independently FTS+exact+semantic-scored arms
        // (symbols/memories/work) plus a conditional file-content
        // fallback rung — an exact count of that merged/relaxed result
        // set isn't well-defined the same cheap way a single-table
        // `COUNT(*)` is (contrast RepoStore::list_repo_files, which
        // reports a real `total` for exactly that reason: one table, one
        // WHERE clause). `has_more` costs nothing beyond the one extra
        // row this overload already over-fetches past the page boundary.
        bool has_more{};
    };

    [[nodiscard]] std::expected<SearchPage, Error> search(
        Database& db,
        std::string_view query,
        SearchScope scope,
        PageRequest page_request,
        const Embedding::Provider* provider = nullptr,
        std::string_view representation = "code",
        std::optional<std::int64_t> repo_id = std::nullopt,
        std::optional<std::int64_t> viewer_principal_id = std::nullopt,
        const std::optional<std::vector<std::string>>& kinds = std::nullopt,
        bool follow_links = true,
        const std::optional<SearchWorkspaceFilter>& workspace_filter = std::nullopt,
        Vector::Store* vector_store = nullptr,
        std::optional<std::string>* semantic_unavailable = nullptr);

    enum class GraphDirection
    {
        Parents,
        Children,
        Both,
    };

    struct GraphNode
    {
        std::string symbol_id;
        std::string kind;
        std::string qualified_name;
        std::string path;
        std::uint32_t start_line{};
        std::uint32_t end_line{};
        int depth{}; // 0 = the starting symbol itself
        std::vector<MemorySummary> memories; // only populated when include_memories is true
    };

    // Walks `edge_current` from a starting symbol out to `depth` hops, one
    // edge `kind` at a time (was hardcoded to 'contains'
    // only; default stays "contains" for byte-compatibility with every
    // existing caller). The start is either `symbol_id` directly, or
    // resolved from `(path, line)` by finding the *tightest* containing
    // symbol_current range at that line (smallest `end_line - start_line`)
    // — so a line inside a method resolves to the method, not the whole
    // class. Direction generalizes the same way for any kind: `Parents`
    // means "this symbol is the dst of an edge" (for 'calls', that's
    // CALLERS — who calls this), `Children` means "this symbol is the
    // src" (CALLEES — what this calls).
    // `viewer_principal_id`: same visibility filter as search()'s, applied
    // to each node's `memories` when `include_memories` is true.
    //
    // `repo_id`/`viewer_principal_id` together close a known
    // leak: an explicit `repo_id` scopes the walk to exactly that
    // repo (the start symbol AND every node reached must belong to it,
    // same as search()'s own `repo_id`); when absent and a real principal
    // is asking, the walk falls back to that principal's own
    // `visible_repo_ids` (WorkspaceStore.hpp) — the same query-layer fix
    // search() already has, applied here for the first time. `nullopt`
    // for both (the operator, or no principal at all — stdio) stays
    // unscoped, unchanged from before this parameter existed. A node the
    // walk reaches but can't see is skipped exactly like a stale/deleted
    // symbol_id already is — "not found," not "forbidden," so the walk
    // never confirms or denies that an invisible symbol exists.
    [[nodiscard]] std::expected<std::vector<GraphNode>, Error> walk_graph(
        Database& db,
        std::optional<std::string_view> symbol_id,
        std::optional<std::string_view> path,
        std::optional<std::uint32_t> line,
        GraphDirection direction,
        int depth,
        bool include_memories,
        std::optional<std::int64_t> viewer_principal_id = std::nullopt,
        std::string_view edge_kind = "contains",
        std::optional<std::int64_t> repo_id = std::nullopt);

    // The file-level graph `/api/graph` (and, later, the
    // atlas) is built from: one node per file (path + how many symbols it
    // holds), and edges rolled up from the symbol-level graph to the files
    // that contain their endpoints. 'calls' and 'inherits'
    // (C++ only, GDScript deferred) both aggregate every resolved
    // edge_current row of that kind whose src/dst symbols land in a given
    // (src_file, dst_file) pair — weight sums each pair's call_count
    // (COALESCE'd to 1 for an edge a pre-call_count row might still carry,
    // defensively, since the column is nullable; reused as the generic
    // weight for both kinds, not a calls-specific concept). 'includes'
    // edges come straight from `file_include` (already file-scoped)
    // — weight is always the row count for that pair (almost
    // always 1; >1 only if two different #include spellings in one file
    // resolve to the same target). Same-file pairs (src_file_id ==
    // dst_file_id — an intra-file call/inherit is the overwhelmingly
    // common case for 'calls', vanishingly rare but not impossible for
    // 'inherits') are dropped from ALL THREE kinds: a file "points at
    // itself" is noise for a codebase-overview map, not signal.
    struct RepoGraphNode
    {
        std::int64_t file_id{};
        std::string path;
        std::int64_t symbol_count{};
        std::int64_t in_degree{};  // computed from the edges actually returned (post node_cap), not the repo's full edge set
        std::int64_t out_degree{};
    };

    struct RepoGraphEdge
    {
        std::int64_t src_file_id{};
        std::int64_t dst_file_id{};
        std::string kind; // "calls" | "inherits" | "includes"
        std::int64_t weight{};
    };

    struct RepoGraph
    {
        std::vector<RepoGraphNode> nodes;
        std::vector<RepoGraphEdge> edges;
        // Honesty bit (no silent truncation): true when this repo has more
        // files than `node_cap`. v1's truncation is the simplest possible
        // shape — keep the `node_cap` busiest files (most symbols),
        // ordered by symbol_count descending, drop the rest and every
        // edge touching a dropped file. A "collapsed, not
        // dropped" ideal is real future work —
        // this only ever HIDES past the cap, never fabricates a
        // cluster node to stand in for what it hid.
        bool truncated{};
    };

    [[nodiscard]] std::expected<RepoGraph, Error> repo_file_graph(
        Database& db, std::int64_t repo_id, int node_cap = 2000);

    // The symbol-level drill-in behind
    // /api/graph?level=symbol&file=<id>. One file's current symbols as
    // nodes, edge_current rows between symbols OF THIS FILE as edges —
    // intra-file only in v1 (cross-file symbol edges are the
    // atlas's later LOD problem, not this aggregation's). All three edge
    // kinds ride along (contains gives the structure, calls/inherits the
    // behavior); degrees are computed from the returned edges, same as
    // repo_file_graph's own convention.
    struct FileSymbolNode
    {
        std::string symbol_id;
        std::string name;
        std::string qualified_name;
        std::string kind;
        std::int64_t start_line{};
        std::int64_t end_line{};
        std::int64_t in_degree{};
        std::int64_t out_degree{};
    };

    struct FileSymbolEdge
    {
        std::string src_symbol_id;
        std::string dst_symbol_id;
        std::string kind; // "contains" | "calls" | "inherits"
        std::int64_t weight{};
    };

    struct FileSymbolGraph
    {
        std::vector<FileSymbolNode> nodes;
        std::vector<FileSymbolEdge> edges;
    };

    [[nodiscard]] std::expected<FileSymbolGraph, Error> file_symbol_graph(Database& db, std::int64_t file_id);
} // namespace kaarne::Storage
