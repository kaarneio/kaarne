// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/Search.hpp"

#include "kaarne/Storage/MemoryStore.hpp"
#include "kaarne/Storage/PathNormalize.hpp"
#include "kaarne/Storage/RenamePath.hpp" // current_symbol_successor
#include "kaarne/Storage/Statement.hpp"
#include "kaarne/Storage/WorkspaceStore.hpp"

#include <unordered_map>
#include <unordered_set>

namespace kaarne::Storage
{
    namespace
    {
        [[nodiscard]] std::expected<std::optional<std::string>, Error> resolve_start_symbol(
            Database& db,
            std::optional<std::string_view> symbol_id,
            std::optional<std::string_view> path,
            std::optional<std::uint32_t> line)
        {
            if (symbol_id)
            {
                // An id that is no longer current but that a rename job
                // carried to a current one (rename_map kind symbol_id, e.g. an id a memory link still stores)
                // starts the walk at that one instead of an empty result.
                auto is_current = Statement::create(db, "SELECT 1 FROM symbol_current WHERE symbol_id = ?");
                if (!is_current)
                {
                    return std::unexpected(is_current.error());
                }
                if (auto r = is_current->bind(1, *symbol_id); !r)
                {
                    return std::unexpected(r.error());
                }
                auto current_row = is_current->step();
                if (!current_row)
                {
                    return std::unexpected(current_row.error());
                }
                if (!*current_row)
                {
                    auto successor = current_symbol_successor(db, *symbol_id);
                    if (!successor)
                    {
                        return std::unexpected(successor.error());
                    }
                    if (*successor)
                    {
                        return std::optional<std::string>{std::move(**successor)};
                    }
                }
                return std::optional<std::string>{*symbol_id};
            }
            if (!path || !line)
            {
                return std::optional<std::string>{};
            }

            // Tightest containing range at this line — ORDER BY the range
            // width ascending means a method nested inside a class resolves
            // to the method, not the enclosing class (both ranges contain
            // the line; the method's is narrower). `path` is normalized
            // the same way index_file normalizes before storing —
            // without this, a caller spelling the drive letter
            // differently than whatever happened to get indexed last
            // would silently miss the row, even post-migration.
            const std::string normalized_path = normalize_path(*path);
            auto stmt = Statement::create(
                db,
                "SELECT symbol_id FROM symbol_current "
                "WHERE path = ? AND start_line <= ? AND end_line >= ? "
                "ORDER BY (end_line - start_line) ASC LIMIT 1");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, normalized_path); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = stmt->bind(2, static_cast<std::int64_t>(*line)); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = stmt->bind(3, static_cast<std::int64_t>(*line)); !r)
            {
                return std::unexpected(r.error());
            }
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                return std::optional<std::string>{};
            }
            return std::optional<std::string>{stmt->column_text(0)};
        }

        [[nodiscard]] std::expected<std::vector<std::string>, Error> adjacent_symbols(
            Database& db,
            std::string_view symbol_id,
            GraphDirection direction,
            std::string_view edge_kind)
        {
            std::vector<std::string> out;

            // "all" walks every kind at once — the WHERE
            // clause simply omits the kind filter rather than trying to
            // bind a sentinel value no real edge.kind would ever equal.
            const bool every_kind = edge_kind == "all";

            auto collect = [&](std::string_view column) -> std::expected<void, Error> {
                auto stmt = Statement::create(
                    db,
                    "SELECT " + std::string(column) + " FROM edge_current WHERE " +
                        std::string(column == "src_symbol_id" ? "dst_symbol_id" : "src_symbol_id") + " = ?" +
                        (every_kind ? "" : " AND kind = ?"));
                if (!stmt)
                {
                    return std::unexpected(stmt.error());
                }
                if (auto r = stmt->bind(1, symbol_id); !r)
                {
                    return r;
                }
                if (!every_kind)
                {
                    if (auto r = stmt->bind(2, edge_kind); !r)
                    {
                        return r;
                    }
                }
                while (true)
                {
                    auto row = stmt->step();
                    if (!row)
                    {
                        return std::unexpected(row.error());
                    }
                    if (!*row)
                    {
                        break;
                    }
                    out.push_back(stmt->column_text(0));
                }
                return {};
            };

            // Parents: this symbol is the DST of an edge — the SRC is what
            // points at it (for 'contains', its container; for 'calls',
            // its CALLERS). Children: this symbol is the SRC — the DST is
            // what it points at ('contains': what it contains; 'calls':
            // its CALLEES). Generalizes to any kind uniformly
            if (direction == GraphDirection::Parents || direction == GraphDirection::Both)
            {
                if (auto r = collect("src_symbol_id"); !r)
                {
                    return std::unexpected(r.error());
                }
            }
            if (direction == GraphDirection::Children || direction == GraphDirection::Both)
            {
                if (auto r = collect("dst_symbol_id"); !r)
                {
                    return std::unexpected(r.error());
                }
            }
            return out;
        }

        // `visible_repos == nullptr` means unscoped (the operator, or no
        // principal at all) — every other caller shape (an explicit
        // repo_id, or a real principal's own visible_repo_ids) passes a
        // real set, and a node whose repo isn't in it is treated exactly
        // like a stale/nonexistent symbol_id: skipped, not distinguished
        // from "doesn't exist" (the walk never
        // confirms or denies that an invisible symbol is real).
        [[nodiscard]] std::expected<std::optional<GraphNode>, Error> load_node(
            Database& db, std::string_view symbol_id, int depth, const std::unordered_set<std::int64_t>* visible_repos, std::int64_t* repo_out = nullptr)
        {
            auto stmt = Statement::create(
                db,
                "SELECT sc.kind, sc.qualified_name, sc.path, sc.start_line, sc.end_line, f.repo_id "
                "FROM symbol_current sc JOIN file f ON f.file_id = sc.file_id WHERE sc.symbol_id = ?");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, symbol_id); !r)
            {
                return std::unexpected(r.error());
            }
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                return std::optional<GraphNode>{};
            }

            if (visible_repos != nullptr && !visible_repos->contains(stmt->column_int64(5)))
            {
                return std::optional<GraphNode>{};
            }

            if (repo_out != nullptr)
            {
                *repo_out = stmt->column_int64(5);
            }
            GraphNode node;
            node.symbol_id = std::string(symbol_id);
            node.kind = stmt->column_text(0);
            node.qualified_name = stmt->column_text(1);
            node.path = stmt->column_text(2);
            node.start_line = static_cast<std::uint32_t>(stmt->column_int64(3));
            node.end_line = static_cast<std::uint32_t>(stmt->column_int64(4));
            node.depth = depth;
            return std::optional<GraphNode>{std::move(node)};
        }
    } // namespace

    std::expected<std::vector<GraphNode>, Error> walk_graph(
        Database& db,
        std::optional<std::string_view> symbol_id,
        std::optional<std::string_view> path,
        std::optional<std::uint32_t> line,
        GraphDirection direction,
        int depth,
        bool include_memories,
        std::optional<std::int64_t> viewer_principal_id,
        std::string_view edge_kind,
        std::optional<std::int64_t> repo_id)
    {
        auto start = resolve_start_symbol(db, symbol_id, path, line);
        if (!start)
        {
            return std::unexpected(start.error());
        }
        if (!*start)
        {
            return std::unexpected(Error{.code = 0, .message = "graph: no starting symbol found (bad symbol_id, or no symbol at that path/line)"});
        }

        // An explicit
        // repo_id scopes the walk to exactly that one repo; failing that,
        // a real principal's own visible_repo_ids (same helper search()
        // uses) is the fallback; nullptr (both absent — the operator, or
        // no principal at all) stays unscoped, exactly the pre-existing
        // behavior.
        std::optional<std::unordered_set<std::int64_t>> visible_repos;
        std::unordered_set<std::int64_t> memoryless_repos;
        if (repo_id)
        {
            visible_repos = std::unordered_set<std::int64_t>{*repo_id};
        }
        else if (viewer_principal_id)
        {
            // Symbols cross a repo_link, so the walk reads the file/symbol set; memories do not,
            // so a node of a repo reached only through a repo_link carries none (include_memories below).
            auto visible = file_visible_repo_ids(db, *viewer_principal_id);
            auto link_only = repo_link_repo_ids(db, *viewer_principal_id);
            if (!visible || !link_only)
            {
                return std::unexpected(!visible ? visible.error() : link_only.error());
            }
            visible_repos = std::move(*visible);
            memoryless_repos = std::move(*link_only);
        }
        const std::unordered_set<std::int64_t>* visible_repos_ptr = visible_repos ? &*visible_repos : nullptr;

        std::vector<GraphNode> result;
        std::unordered_set<std::string> visited;
        std::unordered_set<std::string> memoryless_nodes; // nodes of a repo reached only through a repo_link

        // Breadth-first, layer by layer, so `depth` means exactly "this
        // many hops" regardless of how many neighbors each node has.
        std::vector<std::string> frontier{**start};
        visited.insert(**start);

        for (int hop = 0; hop <= depth && !frontier.empty(); ++hop)
        {
            std::vector<std::string> next_frontier;
            for (const auto& current_id : frontier)
            {
                // The start symbol itself goes through this same check at
                // hop 0 — an invisible starting symbol simply yields an
                // empty result, the same "not found" shape as a bad
                // symbol_id, never a Forbidden that would confirm it
                // exists.
                std::int64_t node_repo = 0;
                auto node = load_node(db, current_id, hop, visible_repos_ptr, &node_repo);
                if (!node)
                {
                    return std::unexpected(node.error());
                }
                if (!*node)
                {
                    continue; // stale id (e.g. renamed away since) or not visible to this principal — skip rather than break the walk
                }
                if (memoryless_repos.contains(node_repo))
                {
                    memoryless_nodes.insert(current_id);
                }
                result.push_back(std::move(**node));

                if (hop == depth)
                {
                    continue; // don't expand past the requested depth
                }

                auto adjacent = adjacent_symbols(db, current_id, direction, edge_kind);
                if (!adjacent)
                {
                    return std::unexpected(adjacent.error());
                }
                for (auto& neighbor_id : *adjacent)
                {
                    if (visited.insert(neighbor_id).second) // true if newly inserted
                    {
                        next_frontier.push_back(std::move(neighbor_id));
                    }
                }
            }
            frontier = std::move(next_frontier);
        }

        if (include_memories)
        {
            for (auto& node : result)
            {
                if (memoryless_nodes.contains(node.symbol_id))
                {
                    continue; // A memory never crosses a repo_link, also not one linked to the repo's symbol
                }
                auto memories = memories_for_target(db, node.symbol_id, viewer_principal_id);
                if (!memories)
                {
                    return std::unexpected(memories.error());
                }
                node.memories = std::move(*memories);
            }
        }

        return result;
    }

    std::expected<RepoGraph, Error> repo_file_graph(Database& db, std::int64_t repo_id, int node_cap)
    {
        // Every file in the repo, symbol_count via a LEFT JOIN (a file with
        // zero indexed symbols — text-mode, or a language with no
        // indexable_kinds hit — still gets a node, count 0), ordered so a
        // node_cap truncation keeps the busiest files rather than an
        // arbitrary prefix.
        auto node_stmt = Statement::create(
            db,
            "SELECT f.file_id, f.path, COUNT(sc.symbol_id) AS symbol_count "
            "FROM file f LEFT JOIN symbol_current sc ON sc.file_id = f.file_id "
            "WHERE f.repo_id = ? "
            "GROUP BY f.file_id "
            "ORDER BY symbol_count DESC, f.file_id ASC");
        if (!node_stmt)
        {
            return std::unexpected(node_stmt.error());
        }
        if (auto r = node_stmt->bind(1, repo_id); !r)
        {
            return std::unexpected(r.error());
        }

        std::vector<RepoGraphNode> all_nodes;
        for (;;)
        {
            auto row = node_stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                break;
            }
            all_nodes.push_back(RepoGraphNode{
                .file_id = node_stmt->column_int64(0),
                .path = node_stmt->column_text(1),
                .symbol_count = node_stmt->column_int64(2),
            });
        }

        const bool truncated = static_cast<int>(all_nodes.size()) > node_cap;
        if (truncated)
        {
            all_nodes.resize(static_cast<std::size_t>(node_cap));
        }
        std::unordered_set<std::int64_t> included_files;
        included_files.reserve(all_nodes.size());
        for (const auto& node : all_nodes)
        {
            included_files.insert(node.file_id);
        }

        std::vector<RepoGraphEdge> edges;

        // Shared by 'calls' and 'inherits': both are edge_current rows between two
        // symbols, rolled up to the (src_file, dst_file) pair those
        // symbols' own files land in — same JOIN shape, only `kind`
        // differs. `call_count` is reused as the generic per-pair weight
        // for both (see resolve_call_edges'/resolve_inherits_edges' own
        // header comments on why one column serves both).
        const auto collect_symbol_edges_rolled_up_to_files = [&](std::string_view kind) -> std::expected<void, Error> {
            auto stmt = Statement::create(
                db,
                "SELECT sf.file_id, df.file_id, SUM(COALESCE(ec.call_count, 1)) "
                "FROM edge_current ec "
                "JOIN symbol_current ssrc ON ssrc.symbol_id = ec.src_symbol_id "
                "JOIN symbol_current sdst ON sdst.symbol_id = ec.dst_symbol_id "
                "JOIN file sf ON sf.file_id = ssrc.file_id "
                "JOIN file df ON df.file_id = sdst.file_id "
                "WHERE ec.kind = ? AND sf.repo_id = ? AND df.repo_id = ? AND sf.file_id != df.file_id "
                "GROUP BY sf.file_id, df.file_id");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, kind); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = stmt->bind(2, repo_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = stmt->bind(3, repo_id); !r)
            {
                return std::unexpected(r.error());
            }
            for (;;)
            {
                auto row = stmt->step();
                if (!row)
                {
                    return std::unexpected(row.error());
                }
                if (!*row)
                {
                    break;
                }
                const std::int64_t src_file_id = stmt->column_int64(0);
                const std::int64_t dst_file_id = stmt->column_int64(1);
                if (!included_files.contains(src_file_id) || !included_files.contains(dst_file_id))
                {
                    continue; // one endpoint's file fell outside the node_cap truncation above
                }
                edges.push_back(RepoGraphEdge{
                    .src_file_id = src_file_id,
                    .dst_file_id = dst_file_id,
                    .kind = std::string(kind),
                    .weight = stmt->column_int64(2),
                });
            }
            return {};
        };

        if (auto r = collect_symbol_edges_rolled_up_to_files("calls"); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = collect_symbol_edges_rolled_up_to_files("inherits"); !r)
        {
            return std::unexpected(r.error());
        }
        // 'imports' is symbol-to-symbol (unlike file-to-
        // file 'includes'), so it rolls up to files the same kind-generic
        // way 'calls'/'inherits' already do above.
        if (auto r = collect_symbol_edges_rolled_up_to_files("imports"); !r)
        {
            return std::unexpected(r.error());
        }

        auto include_edges_stmt = Statement::create(
            db,
            "SELECT fi.src_file_id, fi.dst_file_id, COUNT(*) "
            "FROM file_include fi "
            "JOIN file sf ON sf.file_id = fi.src_file_id "
            "WHERE fi.dst_file_id IS NOT NULL AND sf.repo_id = ? AND fi.src_file_id != fi.dst_file_id "
            "GROUP BY fi.src_file_id, fi.dst_file_id");
        if (!include_edges_stmt)
        {
            return std::unexpected(include_edges_stmt.error());
        }
        if (auto r = include_edges_stmt->bind(1, repo_id); !r)
        {
            return std::unexpected(r.error());
        }
        for (;;)
        {
            auto row = include_edges_stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                break;
            }
            const std::int64_t src_file_id = include_edges_stmt->column_int64(0);
            const std::int64_t dst_file_id = include_edges_stmt->column_int64(1);
            if (!included_files.contains(src_file_id) || !included_files.contains(dst_file_id))
            {
                continue;
            }
            edges.push_back(RepoGraphEdge{
                .src_file_id = src_file_id,
                .dst_file_id = dst_file_id,
                .kind = "includes",
                .weight = include_edges_stmt->column_int64(2),
            });
        }

        // in_degree/out_degree from the edges actually kept, not a separate
        // query — cheap (edges is at most a handful of thousands even at
        // the node_cap default) and automatically consistent with what the
        // caller can actually see.
        std::unordered_map<std::int64_t, std::size_t> node_index_by_file_id;
        node_index_by_file_id.reserve(all_nodes.size());
        for (std::size_t i = 0; i < all_nodes.size(); ++i)
        {
            node_index_by_file_id.emplace(all_nodes[i].file_id, i);
        }
        for (const auto& edge : edges)
        {
            ++all_nodes[node_index_by_file_id.at(edge.src_file_id)].out_degree;
            ++all_nodes[node_index_by_file_id.at(edge.dst_file_id)].in_degree;
        }

        return RepoGraph{.nodes = std::move(all_nodes), .edges = std::move(edges), .truncated = truncated};
    }
} // namespace kaarne::Storage
