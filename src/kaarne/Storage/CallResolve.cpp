// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/SymbolStore.hpp"

#include "kaarne/Storage/Statement.hpp"

#include <string>
#include <unordered_map>
#include <vector>

namespace kaarne::Storage
{
    namespace
    {
        // The union of every language's callable_kinds
        // (LanguageSpec, Parsing/Languages.cpp): a valid call TARGET is a
        // symbol whose own node carries a real body, same set the parser
        // uses to decide which symbols get their body scanned for call
        // sites in the first place. Hardcoded here rather than pulled from
        // LanguageSpec — Storage doesn't depend on Parsing's public
        // vocabulary (IndexFile.cpp reaches into Parsing internally to run
        // the parser, but nothing in Storage's own query layer should), and
        // resolve_entity_ids already sets this precedent (its own
        // hardcoded `kind IN ('field_declaration', 'function_definition')`
        // filter, not derived from anywhere else either).
        // 'method_declaration'/'constructor_declaration'/
        // 'compact_constructor_declaration' added for Java (LanguageSpec::
        // java()'s own callable_kinds, Parsing/Languages.cpp).
        constexpr std::string_view kCallableKindsSql =
            "('function_definition', 'function_item', 'function_declaration', 'generator_function_declaration', 'method_definition', "
            "'method_declaration', 'constructor_declaration', 'compact_constructor_declaration')";

        // A valid 'inherits' TARGET is a container symbol a
        // base_class_clause could plausibly name. Widened for Java:
        // class/interface/enum/record_declaration — everything
        // Java's `extends`/`implements` can actually name.
        // `annotation_type_declaration` deliberately excluded: Java
        // annotation types can neither extend nor be extended, so it can
        // never be a legitimate target. GDScript's extends_statement
        // remains explicitly deferred --
        // widen further the same day it starts writing
        // unresolved 'inherits' edges, not before.
        constexpr std::string_view kInheritableKindsSql =
            "('class_specifier', 'struct_specifier', 'class_declaration', 'interface_declaration', 'enum_declaration', 'record_declaration')";

        // A valid 'imports' TARGET is any Java type an
        // import could plausibly name. `annotation_type_declaration` IS
        // included here (unlike kInheritableKindsSql) — annotation types
        // can't be extended, but they're routinely imported
        // (`import org.junit.Test;` names an annotation type).
        constexpr std::string_view kImportableKindsSql =
            "('class_declaration', 'interface_declaration', 'enum_declaration', 'record_declaration', 'annotation_type_declaration')";

        struct UnresolvedEdge
        {
            std::int64_t edge_id{};
            std::string src_symbol_id;
            std::string unresolved_text;
        };

        // Rung 2's own separator: per-language
        // (LanguageSpec::qualified_name_separator), looked up by
        // the CALLER's own file language rather than pulled from Parsing —
        // same reasoning as kCallableKindsSql above. cpp/rust: "::",
        // everyone else: "." (java joins gdscript/typescript/tsx
        // here — LanguageSpec::java()'s own qualified_name_separator).
        [[nodiscard]] std::expected<std::string, Error> separator_for_symbol(Database& db, std::string_view symbol_id)
        {
            auto stmt = Statement::create(
                db,
                "SELECT fs.language FROM symbol_current sc JOIN file_state fs ON fs.file_id = sc.file_id WHERE sc.symbol_id = ?");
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
                return std::string{"::"}; // no language on record — harmless default, rung 2 simply won't match anything real
            }
            const std::string language = stmt->column_text(0);
            return (language == "gdscript" || language == "typescript" || language == "tsx" || language == "java") ? std::string{"."} : std::string{"::"};
        }

        // The trailing segment of `text` after its LAST separator
        // occurrence (checking both "::" and "." — a repo can mix
        // languages, and a callee's own spelling might use either), or
        // `text` unchanged if neither appears. Rung 3's
        // "unique bare-name match" — symbol_current.name is always
        // already bare regardless of language, so this is what makes the
        // comparison apples-to-apples.
        [[nodiscard]] std::string_view bare_name(std::string_view text)
        {
            const auto double_colon = text.rfind("::");
            const auto dot = text.rfind('.');
            std::size_t cut = std::string_view::npos;
            if (double_colon != std::string_view::npos)
            {
                cut = double_colon + 2;
            }
            if (dot != std::string_view::npos && (cut == std::string_view::npos || dot + 1 > cut))
            {
                cut = dot + 1;
            }
            return cut == std::string_view::npos ? text : text.substr(cut);
        }

        // Rungs 1-3 (reused verbatim by the
        // inherits resolution — only `target_kind_sql` differs between the
        // two callers): returns a resolved symbol_id only when EXACTLY one
        // candidate matches at whichever rung first produces any
        // candidates at all — more than one candidate at that rung means
        // genuinely ambiguous (ties are never broken by picking one), same
        // rule resolve_entity_ids already uses.
        //
        // `allow_bare_name_fallback`: gates rung 3 only.
        // Java's `imports` resolution passes false — rung 3 matches by bare
        // name repo-wide with NO scope/package filtering at all, which is
        // exactly wrong for a package-qualified import (`import
        // com.foo.Bar;` must not resolve to an unrelated `com.other.Bar`
        // just because it's the only OTHER `Bar` in the repo). Rung 1
        // (exact qualified_name match) is reliable for imports precisely
        // because Java symbols' qualified_name carries the package prefix
        // (see LanguageSpec::package_kind) and import text is always fully
        // qualified; calls/inherits keep the fallback (default true) since
        // an unqualified call/base name has no better rung to fall back to.
        [[nodiscard]] std::expected<std::optional<std::string>, Error> resolve_one(
            Database& db, std::int64_t repo_id, std::string_view src_symbol_id, std::string_view caller_qualified_name,
            std::string_view separator, std::string_view target_text, std::string_view target_kind_sql,
            bool allow_bare_name_fallback = true)
        {
            const auto try_exact = [&](std::string_view candidate) -> std::expected<std::optional<std::string>, Error> {
                auto stmt = Statement::create(
                    db,
                    "SELECT symbol_id FROM symbol_current WHERE file_id IN (SELECT file_id FROM file WHERE repo_id = ?) "
                    "AND kind IN " +
                        std::string(target_kind_sql) + " AND qualified_name = ?");
                if (!stmt)
                {
                    return std::unexpected(stmt.error());
                }
                if (auto r = stmt->bind(1, repo_id); !r)
                {
                    return std::unexpected(r.error());
                }
                if (auto r = stmt->bind(2, candidate); !r)
                {
                    return std::unexpected(r.error());
                }
                std::vector<std::string> hits;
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
                    hits.push_back(stmt->column_text(0));
                }
                if (hits.size() == 1)
                {
                    return std::optional<std::string>{hits.front()};
                }
                return std::optional<std::string>{};
            };

            // Rung 1: exact qualified match, target text verbatim.
            auto rung1 = try_exact(target_text);
            if (!rung1)
            {
                return std::unexpected(rung1.error());
            }
            if (*rung1)
            {
                return rung1;
            }

            // Rung 2: scope-walk suffix match — the caller's own enclosing
            // scopes, innermost first, each tried as a prefix. Only
            // meaningful when the caller itself has a scope to walk
            // (qualified_name contains the separator at least once) and
            // the target doesn't already look scope-qualified itself
            // (rung 1 already covers a verbatim match; prepending a scope
            // onto an already-qualified target would produce a candidate
            // nobody actually wrote).
            if (caller_qualified_name.find(separator) != std::string_view::npos &&
                target_text.find(separator) == std::string_view::npos)
            {
                std::string scope(caller_qualified_name);
                // Drop the caller's own trailing name segment once, to get
                // its immediate containing scope, then keep dropping the
                // new trailing segment each iteration to widen outward.
                auto last_sep = scope.rfind(separator);
                while (last_sep != std::string::npos)
                {
                    scope.resize(last_sep);
                    const std::string candidate = scope + std::string(separator) + std::string(target_text);
                    auto rung2 = try_exact(candidate);
                    if (!rung2)
                    {
                        return std::unexpected(rung2.error());
                    }
                    if (*rung2)
                    {
                        return rung2;
                    }
                    last_sep = scope.rfind(separator);
                }
            }

            // Rung 3: unique bare-name match across the whole repo — gated
            // by `allow_bare_name_fallback` (see the comment
            // on `resolve_one`'s signature).
            if (!allow_bare_name_fallback)
            {
                return std::optional<std::string>{};
            }
            auto stmt = Statement::create(
                db,
                "SELECT symbol_id FROM symbol_current WHERE file_id IN (SELECT file_id FROM file WHERE repo_id = ?) "
                "AND kind IN " +
                    std::string(target_kind_sql) + " AND name = ?");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, repo_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = stmt->bind(2, bare_name(target_text)); !r)
            {
                return std::unexpected(r.error());
            }
            std::vector<std::string> hits;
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
                hits.push_back(stmt->column_text(0));
            }
            (void)src_symbol_id; // not needed for matching itself — kept as a parameter for symmetry/future use (e.g. excluding same-symbol trivial self-hits is deliberately NOT done: recursion/self-reference is a real edge, not noise)
            if (hits.size() == 1)
            {
                return std::optional<std::string>{hits.front()};
            }
            return std::optional<std::string>{};
        }

        // The file population a whole-repo
        // resolve pass used to range over inside one DELETE/SELECT WHERE
        // clause, now enumerated up front so the caller (resolve_edges_of_
        // kind below, or an outside driver like DirectoryIndexJob.cpp via
        // the public list_symbol_file_ids wrapper) can process it one file
        // at a time. Distinct file_id, any symbol currently in this repo —
        // exactly the population "src_symbol_id IN (SELECT symbol_id FROM
        // symbol_current WHERE file_id IN (SELECT file_id FROM file WHERE
        // repo_id = ?))" used to imply.
        [[nodiscard]] std::expected<std::vector<std::int64_t>, Error> symbol_file_ids_for_repo(Database& db, std::int64_t repo_id)
        {
            auto stmt = Statement::create(
                db,
                "SELECT DISTINCT file_id FROM symbol_current WHERE file_id IN (SELECT file_id FROM file WHERE repo_id = ?) "
                "ORDER BY file_id");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, repo_id); !r)
            {
                return std::unexpected(r.error());
            }
            std::vector<std::int64_t> file_ids;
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
                file_ids.push_back(stmt->column_int64(0));
            }
            return file_ids;
        }

        // Shared clear-then-rederive body for resolve_call_edges,
        // resolve_inherits_edges, and resolve_import_edges:
        // only `kind`, `target_kind_sql`, and
        // `allow_bare_name_fallback` differ between the three callers —
        // everything else (the ladder, the call_count/weight aggregation,
        // the edge_current upsert) is identical. `edge_current.call_count`
        // is reused as-is for 'inherits'/'imports' weight rather than
        // adding a second, differently-named column — see this function's
        // own doc comment in SymbolStore.hpp for why that's an honest v1
        // simplification, not a naming mistake.
        //
        // A clear+rederive of the WHOLE
        // repo's edges of this kind in ONE Storage::Transaction would hold
        // SQLite's write lock for the whole pass. This is scoped
        // to exactly one file's own src symbols (`file_id`) — one bounded
        // transaction per call. Callers that want the whole repo
        // (resolve_call_edges/_inherits/_imports, and the
        // *_for_file wrappers) get there by calling this once per file from
        // symbol_file_ids_for_repo's own list; each file's clear+rederive
        // stays atomic (a concurrent reader never observes THAT file's
        // edges half-cleared), and — since a resolved (src,dst) pair's rows
        // always belong to exactly one file (src_symbol_id determines the
        // file) — no chunk's own DELETE/upsert can ever touch a row another
        // chunk also touches, so the disjoint per-file union is byte-
        // identical to the old single-transaction whole-repo pass.
        [[nodiscard]] std::expected<std::size_t, Error> resolve_edges_of_kind_for_file(
            Database& db, std::int64_t repo_id, std::string_view kind, std::string_view target_kind_sql, std::int64_t file_id,
            bool allow_bare_name_fallback = true)
        {
            auto transaction = Transaction::begin(db);
            if (!transaction)
            {
                return std::unexpected(transaction.error());
            }

            // Clear-then-rederive, same contract as resolve_entity_ids: the
            // CURRENT projection (edge_current) is always fully recomputed
            // from the historical edge rows' dst_unresolved text, never
            // trusted from a prior pass's own dst_symbol_id — a target
            // that's since been deleted or renamed must not leave a stale
            // resolved edge behind. Scoped to `file_id`'s own symbols only —
            // the repo_id join stays as defense-in-depth
            // against a `file_id` from a different repo, harmless (matches
            // nothing) rather than cross-repo-destructive.
            auto clear = Statement::create(
                db,
                "DELETE FROM edge_current WHERE kind = ? AND src_symbol_id IN "
                "(SELECT symbol_id FROM symbol_current WHERE file_id = ? AND file_id IN (SELECT file_id FROM file WHERE repo_id = ?))");
            if (!clear)
            {
                return std::unexpected(clear.error());
            }
            if (auto r = clear->bind(1, kind); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = clear->bind(2, file_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = clear->bind(3, repo_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = clear->step(); !r)
            {
                return std::unexpected(r.error());
            }

            // Every edge of this kind whose src belongs to this FILE —
            // resolved or not, re-derived fresh either way (see
            // clear-then-rederive above; a previously-resolved row's
            // stored dst_symbol_id is never read here, only
            // dst_unresolved). Resolution TARGETS below are still searched
            // repo-wide (resolve_one's own candidate queries, unchanged) —
            // only the SOURCE side driving this call is file-scoped.
            auto select = Statement::create(
                db,
                "SELECT e.edge_id, e.src_symbol_id, e.dst_unresolved FROM edge e "
                "WHERE e.kind = ? AND e.src_symbol_id IN "
                "(SELECT symbol_id FROM symbol_current WHERE file_id = ? AND file_id IN (SELECT file_id FROM file WHERE repo_id = ?))");
            if (!select)
            {
                return std::unexpected(select.error());
            }
            if (auto r = select->bind(1, kind); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = select->bind(2, file_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = select->bind(3, repo_id); !r)
            {
                return std::unexpected(r.error());
            }

            std::vector<UnresolvedEdge> unresolved;
            while (true)
            {
                auto row = select->step();
                if (!row)
                {
                    return std::unexpected(row.error());
                }
                if (!*row)
                {
                    break;
                }
                unresolved.push_back(UnresolvedEdge{
                    .edge_id = select->column_int64(0),
                    .src_symbol_id = select->column_text(1),
                    .unresolved_text = select->column_text(2),
                });
            }

            std::unordered_map<std::string, std::int64_t> pair_counts; // key: src_symbol_id + '\x1f' + dst_symbol_id
            std::unordered_map<std::string, std::pair<std::string, std::string>> pair_ids;
            std::size_t resolved_count = 0;

            for (const auto& edge : unresolved)
            {
                auto caller_stmt = Statement::create(db, "SELECT qualified_name FROM symbol_current WHERE symbol_id = ?");
                if (!caller_stmt)
                {
                    return std::unexpected(caller_stmt.error());
                }
                if (auto r = caller_stmt->bind(1, edge.src_symbol_id); !r)
                {
                    return std::unexpected(r.error());
                }
                auto caller_row = caller_stmt->step();
                if (!caller_row)
                {
                    return std::unexpected(caller_row.error());
                }
                if (!*caller_row)
                {
                    continue; // the src symbol itself no longer exists (stale historical row) — nothing to resolve against
                }
                const std::string caller_qualified_name = caller_stmt->column_text(0);

                auto separator = separator_for_symbol(db, edge.src_symbol_id);
                if (!separator)
                {
                    return std::unexpected(separator.error());
                }

                auto resolved = resolve_one(
                    db, repo_id, edge.src_symbol_id, caller_qualified_name, *separator, edge.unresolved_text, target_kind_sql,
                    allow_bare_name_fallback);
                if (!resolved)
                {
                    return std::unexpected(resolved.error());
                }
                if (!*resolved)
                {
                    continue; // unresolved this pass — dst_unresolved stays as the only record, exactly as written at index time
                }

                // Best-effort historical marker — see resolve_call_edges'
                // own header comment for why this can legitimately not
                // apply to every row when several spellings resolve to the
                // same pair (edge's own UNIQUE(src, dst, kind) would
                // reject a second row claiming the same resolved pair; the
                // FIRST row to claim it keeps the marker, every row still
                // contributes to the weight below regardless).
                auto mark_resolved = Statement::create(
                    db,
                    "UPDATE edge SET dst_symbol_id = ?1 WHERE edge_id = ?2 "
                    "AND NOT EXISTS (SELECT 1 FROM edge AS taken WHERE taken.src_symbol_id = edge.src_symbol_id "
                    "AND taken.dst_symbol_id = ?1 AND taken.kind = edge.kind)");
                if (!mark_resolved)
                {
                    return std::unexpected(mark_resolved.error());
                }
                if (auto r = mark_resolved->bind(1, **resolved); !r)
                {
                    return std::unexpected(r.error());
                }
                if (auto r = mark_resolved->bind(2, edge.edge_id); !r)
                {
                    return std::unexpected(r.error());
                }
                if (auto r = mark_resolved->step(); !r)
                {
                    return std::unexpected(r.error());
                }

                const std::string key = edge.src_symbol_id + '\x1f' + **resolved;
                ++pair_counts[key];
                pair_ids[key] = {edge.src_symbol_id, **resolved};
                ++resolved_count;
            }

            for (const auto& [key, count] : pair_counts)
            {
                const auto& [src, dst] = pair_ids.at(key);
                auto upsert = Statement::create(
                    db,
                    "INSERT INTO edge_current (src_symbol_id, dst_symbol_id, kind, call_count) VALUES (?, ?, ?, ?) "
                    "ON CONFLICT(src_symbol_id, dst_symbol_id, kind) DO UPDATE SET call_count = excluded.call_count");
                if (!upsert)
                {
                    return std::unexpected(upsert.error());
                }
                if (auto r = upsert->bind(1, src); !r)
                {
                    return std::unexpected(r.error());
                }
                if (auto r = upsert->bind(2, dst); !r)
                {
                    return std::unexpected(r.error());
                }
                if (auto r = upsert->bind(3, kind); !r)
                {
                    return std::unexpected(r.error());
                }
                if (auto r = upsert->bind(4, count); !r)
                {
                    return std::unexpected(r.error());
                }
                if (auto r = upsert->step(); !r)
                {
                    return std::unexpected(r.error());
                }
            }

            if (auto r = transaction->commit(); !r)
            {
                return std::unexpected(r.error());
            }
            return resolved_count;
        }

        // The whole-repo convenience form resolve_call_edges/
        // _inherits/_imports call: lists the repo's own file population
        // (read-only, no transaction) then resolves it one bounded
        // transaction at a time via resolve_edges_of_kind_for_file above,
        // summing the per-file resolved counts. Byte-identical result to
        // the old single-transaction whole-repo pass (see
        // resolve_edges_of_kind_for_file's own comment for why disjoint
        // per-file scopes union back to the same thing) — just no longer
        // one Storage::Transaction over a large repo.
        [[nodiscard]] std::expected<std::size_t, Error> resolve_edges_of_kind(
            Database& db, std::int64_t repo_id, std::string_view kind, std::string_view target_kind_sql,
            bool allow_bare_name_fallback = true)
        {
            auto file_ids = symbol_file_ids_for_repo(db, repo_id);
            if (!file_ids)
            {
                return std::unexpected(file_ids.error());
            }
            std::size_t total_resolved = 0;
            for (const auto file_id : *file_ids)
            {
                auto resolved = resolve_edges_of_kind_for_file(db, repo_id, kind, target_kind_sql, file_id, allow_bare_name_fallback);
                if (!resolved)
                {
                    return std::unexpected(resolved.error());
                }
                total_resolved += *resolved;
            }
            return total_resolved;
        }
    } // namespace

    std::expected<std::vector<std::int64_t>, Error> list_symbol_file_ids(Database& db, std::string_view repo_root_path)
    {
        auto repo_id = find_repo_id(db, repo_root_path);
        if (!repo_id)
        {
            return std::unexpected(repo_id.error());
        }
        if (!*repo_id)
        {
            return std::vector<std::int64_t>{}; // never indexed — nothing to chunk
        }
        return symbol_file_ids_for_repo(db, **repo_id);
    }

    std::expected<std::size_t, Error> resolve_call_edges(Database& db, std::string_view repo_root_path)
    {
        auto repo_id = find_repo_id(db, repo_root_path);
        if (!repo_id)
        {
            return std::unexpected(repo_id.error());
        }
        if (!*repo_id)
        {
            return std::size_t{0}; // never indexed — nothing to resolve
        }
        return resolve_edges_of_kind(db, **repo_id, "calls", kCallableKindsSql);
    }

    std::expected<std::size_t, Error> resolve_call_edges_for_file(Database& db, std::string_view repo_root_path, std::int64_t file_id)
    {
        auto repo_id = find_repo_id(db, repo_root_path);
        if (!repo_id)
        {
            return std::unexpected(repo_id.error());
        }
        if (!*repo_id)
        {
            return std::size_t{0}; // never indexed — nothing to resolve
        }
        return resolve_edges_of_kind_for_file(db, **repo_id, "calls", kCallableKindsSql, file_id);
    }

    std::expected<std::size_t, Error> resolve_inherits_edges(Database& db, std::string_view repo_root_path)
    {
        auto repo_id = find_repo_id(db, repo_root_path);
        if (!repo_id)
        {
            return std::unexpected(repo_id.error());
        }
        if (!*repo_id)
        {
            return std::size_t{0}; // never indexed — nothing to resolve
        }
        return resolve_edges_of_kind(db, **repo_id, "inherits", kInheritableKindsSql);
    }

    std::expected<std::size_t, Error> resolve_inherits_edges_for_file(Database& db, std::string_view repo_root_path, std::int64_t file_id)
    {
        auto repo_id = find_repo_id(db, repo_root_path);
        if (!repo_id)
        {
            return std::unexpected(repo_id.error());
        }
        if (!*repo_id)
        {
            return std::size_t{0}; // never indexed — nothing to resolve
        }
        return resolve_edges_of_kind_for_file(db, **repo_id, "inherits", kInheritableKindsSql, file_id);
    }

    std::expected<std::size_t, Error> resolve_import_edges(Database& db, std::string_view repo_root_path)
    {
        auto repo_id = find_repo_id(db, repo_root_path);
        if (!repo_id)
        {
            return std::unexpected(repo_id.error());
        }
        if (!*repo_id)
        {
            return std::size_t{0}; // never indexed — nothing to resolve
        }
        // allow_bare_name_fallback=false: see resolve_one's
        // own comment for why rung 3 is wrong for a package-qualified import.
        return resolve_edges_of_kind(db, **repo_id, "imports", kImportableKindsSql, /*allow_bare_name_fallback=*/false);
    }

    std::expected<std::size_t, Error> resolve_import_edges_for_file(Database& db, std::string_view repo_root_path, std::int64_t file_id)
    {
        auto repo_id = find_repo_id(db, repo_root_path);
        if (!repo_id)
        {
            return std::unexpected(repo_id.error());
        }
        if (!*repo_id)
        {
            return std::size_t{0}; // never indexed — nothing to resolve
        }
        // allow_bare_name_fallback=false: see resolve_one's
        // own comment for why rung 3 is wrong for a package-qualified import.
        return resolve_edges_of_kind_for_file(db, **repo_id, "imports", kImportableKindsSql, file_id, /*allow_bare_name_fallback=*/false);
    }
} // namespace kaarne::Storage
