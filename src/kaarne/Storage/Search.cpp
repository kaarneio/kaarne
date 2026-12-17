// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/Search.hpp"

#include "kaarne/LogPath.hpp"
#include "kaarne/Storage/NameOps.hpp"
#include "kaarne/Storage/QueryNormalize.hpp"
#include "kaarne/Storage/SearchIndex.hpp"
#include "kaarne/Storage/Statement.hpp"
#include "kaarne/Storage/WorkspaceStore.hpp"
#include "kaarne/Vector/Store.hpp"

#include <algorithm>
#include <cctype>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace kaarne::Storage
{
    namespace
    {
        [[nodiscard]] std::string to_lower(std::string_view s)
        {
            std::string out(s);
            std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            return out;
        }

        // The query normalization step, shared by every FTS arm that
        // relaxes (symbols, files, memories and work): mirrors the FTS5
        // tokenizer's own underscore-splitting on the query side, so
        // "registerApiRoutes"/"register_api_routes"/"register api routes"
        // all become the identical normalized phrase text. A query with no
        // camelCase/underscore round-trips unchanged. Falls back to the raw
        // query verbatim only when `query_words` came back empty (pure
        // punctuation) rather than searching for nothing.
        [[nodiscard]] std::string normalize_query_words(std::string_view query, const std::vector<std::string>& query_words)
        {
            std::string normalized;
            for (const auto& word : query_words)
            {
                if (!normalized.empty())
                {
                    normalized += ' ';
                }
                normalized += word;
            }
            if (normalized.empty())
            {
                normalized = std::string(query);
            }
            return normalized;
        }

        // The query texts that ALSO match a row whose text still says an old name -- the
        // normalized query with a renamed workspace slug / repo name replaced by its old one (rename_map kinds
        // workspace_slug and repo_name). Empty, and one cheap read, when nothing was ever renamed.
        [[nodiscard]] std::expected<std::vector<std::string>, Error> old_name_query_texts(Database& db, std::string_view normalized_query)
        {
            auto pairs = renamed_name_pairs(db);
            if (!pairs)
            {
                return std::unexpected(pairs.error());
            }
            return old_name_queries(*pairs, normalized_query);
        }

        // The OR-of-words relaxation terms, shared the same way:
        // the words for a zero-hit exact-phrase retry that matches ANY of
        // them (SearchTerms::AnyWord -- the engine spells it; FTS5 as an
        // OR of quoted words), dropping words under 3 characters (a 1-2
        // char token is near-zero search signal in a union query and
        // matches almost anything containing it as a standalone word —
        // caught by a real test collision: query
        // "a_very_distinctive_comment_marker" split includes "a", and an
        // unfiltered OR clause matched an unrelated real symbol sharing
        // only that one-letter token). Returns nullopt when every word was
        // too short to contribute anything — the caller should skip the
        // retry entirely rather than run one with nothing to match.
        [[nodiscard]] std::optional<SearchTerms> build_relaxation_terms(const std::vector<std::string>& query_words)
        {
            std::vector<std::string> words;
            for (const auto& word : query_words)
            {
                if (word.size() < 3)
                {
                    continue;
                }
                words.push_back(word);
            }
            if (words.empty())
            {
                return std::nullopt;
            }
            return SearchTerms::any_word(std::move(words));
        }

        [[nodiscard]] double kind_weight_for(std::string_view kind)
        {
            if (kind == "function_definition" || kind == "constructor_definition")
            {
                return 0.5;
            }
            return 0.0;
        }

        // Weighs a semantic hit against kind_weight (~0.5): strong enough
        // that a real paraphrase match (cosine well above 0.5) can outrank
        // a merely-present lexical hit, never strong enough to outrank an
        // exact name match. Calibrated against a real corpus, not guessed.
        // qualified_prefix was later rescaled
        // from 100 down to kQualifiedPrefixWeight (5) — this constant's
        // original calibration was pinned relative to qualified_prefix's
        // old value, so semantic hits now rank ABOVE a bare prefix match
        // instead of below it. Left as-is rather than re-guessed: no
        // embedding provider is configured in this codebase yet
        // (semanticCosine is always null without one), so there's no real
        // cosine data to recalibrate against — revisit with real numbers
        // once one exists, the same way this value was originally set.
        constexpr double SEMANTIC_WEIGHT = 50.0;

        // Text after the last "::" in a qualified name, or the whole
        // string when there isn't one (a free function with no namespace,
        // or an already-bare name). qualified_prefix used
        // to test ONLY the fully-qualified name's prefix, so a production
        // symbol living in a namespace (`kaarne::Mcp::Server::tool_registry`)
        // could never earn a bonus for query "tool" — but a bare top-level
        // test helper (`tools_call_body`) always could, purely because it
        // has no enclosing scope to prefix past. Testing the leaf too
        // closes that gap without giving up the fully-qualified check
        // (a query that spells out the namespace should still match).
        [[nodiscard]] std::string_view leaf_name(std::string_view qualified_name)
        {
            const auto pos = qualified_name.rfind("::");
            return pos == std::string_view::npos ? qualified_name : qualified_name.substr(pos + 2);
        }

        // True when `path` has a "test"/"tests" DIRECTORY segment — a
        // filename substring match ("tests_helper.cpp" alone) doesn't
        // count, only an actual path component. Paths are already
        // normalized to forward-slash form by ingest time, so
        // a plain '/' split is enough; the final segment (the filename
        // itself) is deliberately excluded from the scan.
        [[nodiscard]] bool has_test_path_segment(std::string_view path)
        {
            for (std::size_t start = 0, end = path.find('/'); end != std::string_view::npos;
                 start = end + 1, end = path.find('/', start))
            {
                const std::string segment = to_lower(path.substr(start, end - start));
                if (segment == "test" || segment == "tests")
                {
                    return true;
                }
            }
            return false;
        }

        // Rescaled from an original flat +100: a bonus that large against bm25's ~5-10 spread
        // let it DECIDE rank order instead of merely breaking ties. Now
        // sits in bm25's own magnitude class — a real signal, not a trump
        // card. exact_name stays 1000: rank-1-on-a-literal-exact-match is
        // correct and was re-verified as useful, unrelated to this
        // bug.
        constexpr double kQualifiedPrefixWeight = 5.0;

        // A down-weight, not a filter: searching "test" directly must still
        // find test symbols — exact_name's 1000 and this 0.5 factor
        // together still leave a genuine exact match in a test file well
        // ahead of everything else. Exists because test scaffolding (bare
        // names, no enclosing namespace) was winning the same leaf-prefix
        // bonus a real production symbol earns, for reasons that have
        // nothing to do with which one the caller actually wants — e.g.
        // query "tool" ranking
        // `tools_call_body` (a test helper) above `Server::tool_registry`
        // (the production function actually being asked about).
        constexpr double kTestPathDownweight = 0.5;

        // Own-workspace hits rank above linked-workspace hits (a rank nudge,
        // not a filter). Gentler than
        // kTestPathDownweight on purpose — a strong linked-workspace match
        // should still be able to outrank a weak own-workspace one; this
        // only breaks ties in the own-workspace direction when scores are
        // otherwise close.
        constexpr double kLinkedWorkspaceDownweight = 0.7;

        // SearchWorkspaceFilter (Search.hpp) resolved
        // ONCE per search into the id sets every arm's detail funnel checks.
        // `workspaces`/`repos` are everything the filter lets through (the
        // no-workspace tier always included); `linked_*` the subset reached
        // only through workspace_link, which takes kLinkedWorkspaceDownweight.
        struct WorkspaceScopeSets
        {
            std::unordered_set<std::int64_t> workspaces;
            std::unordered_set<std::int64_t> linked_workspaces;
            std::unordered_set<std::int64_t> repos;
            std::unordered_set<std::int64_t> linked_repos;
            // The repos the workspace reaches through repo_link only. Files and symbols
            // (allows_repo) -- never a memory or a work row (allows_row reads `repos` alone), and never a workspace.
            std::unordered_set<std::int64_t> link_file_repos;

            [[nodiscard]] bool allows_repo(std::int64_t repo_id) const { return repos.contains(repo_id) || link_file_repos.contains(repo_id); }

            // A memory/work row: its workspace (if any) and its repo (if
            // any) must both be inside the filter.
            [[nodiscard]] bool allows_row(std::optional<std::int64_t> workspace_id, std::optional<std::int64_t> repo_id) const
            {
                return (!workspace_id || workspaces.contains(*workspace_id)) && (!repo_id || repos.contains(*repo_id));
            }

            [[nodiscard]] bool is_linked_row(std::optional<std::int64_t> workspace_id, std::optional<std::int64_t> repo_id) const
            {
                return (workspace_id && linked_workspaces.contains(*workspace_id)) || (repo_id && linked_repos.contains(*repo_id));
            }
        };

        [[nodiscard]] std::expected<WorkspaceScopeSets, Error> resolve_workspace_scope_sets(
            Database& db, const SearchWorkspaceFilter& filter, bool follow_links)
        {
            WorkspaceScopeSets sets;
            if (filter.workspace_id)
            {
                sets.workspaces.insert(*filter.workspace_id);
                if (follow_links)
                {
                    auto links = Statement::create(db, "SELECT to_workspace_id FROM workspace_link WHERE from_workspace_id = ?");
                    if (!links)
                    {
                        return std::unexpected(links.error());
                    }
                    if (auto r = links->bind(1, *filter.workspace_id); !r)
                    {
                        return std::unexpected(r.error());
                    }
                    while (true)
                    {
                        auto row = links->step();
                        if (!row)
                        {
                            return std::unexpected(row.error());
                        }
                        if (!*row)
                        {
                            break;
                        }
                        const auto linked = links->column_int64(0);
                        if (linked != *filter.workspace_id)
                        {
                            sets.workspaces.insert(linked);
                            sets.linked_workspaces.insert(linked);
                        }
                    }
                }
            }

            auto repos = Statement::create(db, "SELECT repo_id, workspace_id FROM repo");
            if (!repos)
            {
                return std::unexpected(repos.error());
            }
            while (true)
            {
                auto row = repos->step();
                if (!row)
                {
                    return std::unexpected(row.error());
                }
                if (!*row)
                {
                    break;
                }
                const auto repo_id = repos->column_int64(0);
                if (repos->column_is_null(1))
                {
                    sets.repos.insert(repo_id);
                    continue;
                }
                const auto workspace_id = repos->column_int64(1);
                if (sets.workspaces.contains(workspace_id))
                {
                    sets.repos.insert(repo_id);
                    if (sets.linked_workspaces.contains(workspace_id))
                    {
                        sets.linked_repos.insert(repo_id);
                    }
                }
            }
            // One repo each, files and symbols only, ranked like a linked workspace's;
            // followLinks=false leaves them out. A repo the filter already lets through stays as it is.
            if (filter.workspace_id && follow_links)
            {
                auto targets = Storage::repo_link_targets(db, *filter.workspace_id);
                if (!targets)
                {
                    return std::unexpected(targets.error());
                }
                for (const auto repo_id : *targets)
                {
                    if (!sets.repos.contains(repo_id))
                    {
                        sets.link_file_repos.insert(repo_id);
                        sets.linked_repos.insert(repo_id);
                    }
                }
            }
            return sets;
        }

        // The repos an UNSCOPED search (no `repo`, no workspace filter) by a real principal may read symbols and file
        // lines of -- one rule for the symbol arm and the file-line arm (neither reads every
        // repo). `visible`: visible_repo_ids (own memberships, unassigned repos, workspace_link one hop), plus,
        // with follow_links, the repos a repo_link of one of the principal's workspaces adds. `linked`:
        // the subset that takes kLinkedWorkspaceDownweight (workspace_link-only and repo_link-only repos). Without
        // follow_links the workspace_link repos are dropped from `visible` and nothing is linked. No is_admin
        // carve-out, the same as visible_repo_ids (administration and data access are orthogonal). The memory
        // arm keeps its own set (no repo_link).
        struct PrincipalRepoSets
        {
            std::unordered_set<std::int64_t> visible;
            std::unordered_set<std::int64_t> linked;
        };

        [[nodiscard]] std::expected<PrincipalRepoSets, Error> resolve_principal_file_repo_sets(
            Database& db, std::int64_t principal_id, bool follow_links)
        {
            PrincipalRepoSets sets;
            auto visible = Storage::visible_repo_ids(db, principal_id);
            if (!visible)
            {
                return std::unexpected(visible.error());
            }
            sets.visible = std::move(*visible);
            auto linked = Storage::linked_repo_ids(db, principal_id);
            if (!linked)
            {
                return std::unexpected(linked.error());
            }
            if (follow_links)
            {
                sets.linked = std::move(*linked);
                // The symbol and file-line arms also read the repos a repo_link of one of the
                // principal's workspaces adds, ranked as linked. The memory arm does not (see there).
                auto link_only = Storage::repo_link_repo_ids(db, principal_id);
                if (!link_only)
                {
                    return std::unexpected(link_only.error());
                }
                sets.visible.insert(link_only->begin(), link_only->end());
                sets.linked.insert(link_only->begin(), link_only->end());
            }
            else
            {
                for (const auto repo_id_to_drop : *linked)
                {
                    sets.visible.erase(repo_id_to_drop);
                }
            }
            return sets;
        }

        [[nodiscard]] std::optional<std::int64_t> nullable_int64(Statement& stmt, int column)
        {
            if (stmt.column_is_null(column))
            {
                return std::nullopt;
            }
            return stmt.column_int64(column);
        }

        struct Candidate
        {
            std::optional<double> bm25;
        };

        // The semantic side of one search call, shared by every arm. Search only
        // ever talks to Vector::Store here, never to a backend.
        struct SemanticContext
        {
            Vector::Store* store = nullptr;
            std::span<const float> query; // empty: no query vector, the call is lexical
            std::string_view representation;
            std::string_view model;
            std::optional<std::string>* unavailable_out = nullptr;
            bool store_failed = false;

            [[nodiscard]] bool active() const noexcept
            {
                return !query.empty() && !store_failed;
            }

            void report_unavailable(std::string reason) const
            {
                if (unavailable_out != nullptr)
                {
                    *unavailable_out = std::move(reason);
                }
            }

            // A store that fails turns this call lexical, it never fails the
            // search. The first failure also stops the later arms from asking, so a
            // store that is down costs one attempt per search, not one per arm.
            void mark_store_failed(const Error& error)
            {
                store_failed = true;
                kaarne::append_server_log_line("search: vector store failed, answering lexically: " + error.message);
                report_unavailable("semantic unavailable: the vector store failed: " + error.message);
            }
        };

        template <typename CandidateMap>
        [[nodiscard]] std::vector<std::string> candidate_ids(const CandidateMap& candidates)
        {
            std::vector<std::string> ids;
            ids.reserve(candidates.size());
            for (const auto& [id, candidate] : candidates)
            {
                ids.push_back(id);
            }
            return ids;
        }

        // Asks the store for one owner kind's semantic candidates and returns their
        // top-K owner_ids, best first, so a caller can add the ones found by neither
        // FTS5 nor exact match. `scores` gets every one of those plus every embedded
        // owner in `lexical_ids`, so a lexically found candidate still reports an
        // accurate semantic_cosine even if it's well outside the top-K.
        //
        // Nothing is kept from a pass that fails, whichever call failed: `scores`
        // stays as it was and the result is empty, so the arm answers lexically.
        [[nodiscard]] std::vector<std::string> query_semantic_candidates(
            Database& db,
            SemanticContext& semantic,
            std::string_view owner_kind,
            const std::vector<std::string>& lexical_ids,
            int limit,
            std::optional<std::int64_t> repo_id,
            std::unordered_map<std::string, float>& scores)
        {
            auto top = semantic.store->top_k(
                db, owner_kind, semantic.representation, semantic.model, semantic.query, std::max(limit, 1) * 5, {}, repo_id);
            if (!top)
            {
                semantic.mark_store_failed(top.error());
                return {};
            }

            std::unordered_map<std::string, float> found;
            std::vector<std::string> top_ids;
            top_ids.reserve(top->size());
            for (auto& hit : *top)
            {
                found.insert_or_assign(hit.owner_id, hit.cosine);
                top_ids.push_back(std::move(hit.owner_id));
            }

            std::vector<std::string> outside_top;
            for (const auto& id : lexical_ids)
            {
                if (!found.contains(id))
                {
                    outside_top.push_back(id);
                }
            }
            // Never with an empty list: to the store, an empty candidate list means all.
            if (!outside_top.empty())
            {
                auto accurate = semantic.store->top_k(
                    db, owner_kind, semantic.representation, semantic.model, semantic.query, static_cast<int>(outside_top.size()), outside_top, repo_id);
                if (!accurate)
                {
                    semantic.mark_store_failed(accurate.error());
                    return {};
                }
                for (const auto& hit : *accurate)
                {
                    found.insert_or_assign(hit.owner_id, hit.cosine);
                }
            }

            for (auto& [id, cosine] : found)
            {
                scores.insert_or_assign(id, cosine);
            }
            return top_ids;
        }

        // Runs one lexical pass over the symbol corpus (SearchIndex — FTS5
        // today) with caller-built terms (an exact phrase for the normal
        // case, any-of-the-words for the zero-hit relaxation) and
        // returns the candidates it found, inserted in the engine's own
        // best-first row order (a later duplicate overwrites, as before).
        // Factored out of search_symbols_impl so the relaxation retry can
        // reuse the exact same scoping shape instead of a second
        // hand-copied block.
        [[nodiscard]] std::expected<std::unordered_map<std::string, Candidate>, Error> run_symbol_fts_pass(
            Database& db,
            std::optional<std::int64_t> repo_id,
            const SearchTerms& terms,
            int candidate_limit)
        {
            auto matches = search_index(db).query_symbols(db, terms, SymbolSearchFilter{.repo_id = repo_id}, candidate_limit);
            if (!matches)
            {
                return std::unexpected(matches.error());
            }
            std::unordered_map<std::string, Candidate> candidates;
            for (auto& match : *matches)
            {
                candidates[std::move(match.id)] = Candidate{.bm25 = match.bm25};
            }
            return candidates;
        }

        [[nodiscard]] std::expected<std::vector<SearchHit>, Error> search_symbols_impl(
            Database& db,
            std::string_view query,
            int limit,
            SemanticContext& semantic,
            std::optional<std::int64_t> repo_id,
            std::optional<std::int64_t> viewer_principal_id,
            bool follow_links,
            const WorkspaceScopeSets* scope_sets)
        {
        // Candidate symbol_ids from two sources, merged: FTS5 lexical
        // matches (with their bm25 rank) and a direct exact-name lookup
        // (which might not surface a short/common name near the top of a
        // large FTS candidate set). A generous FTS candidate cap (well
        // above `limit`) keeps exact matches that rank a bit lower
        // lexically from being cut before the exact_name/qualified_prefix
        // boost below gets a chance to re-rank them.
        //
        // `repo_id`, when given, joins through symbol_current -> file to
        // reach file.repo_id — symbol_fts and symbol_current themselves
        // carry no repo_id column at all, so scoping
        // has to go through the one table that does.
        const int candidate_limit = std::max(limit, 1) * 20;

        // split_query_words mirrors the FTS5 tokenizer's own
        // underscore-splitting on the query side, so "registerApiRoutes"
        // and "register_api_routes" and "register api routes" all become
        // the identical normalized phrase query. A single-word query with
        // no camelCase/underscore round-trips unchanged — this costs
        // nothing for a query that already worked.
        const auto query_words = split_query_words(query);
        const std::string normalized_query = normalize_query_words(query, query_words);

        auto primary_candidates = run_symbol_fts_pass(db, repo_id, SearchTerms::phrase(normalized_query), candidate_limit);
        if (!primary_candidates)
        {
            return std::unexpected(primary_candidates.error());
        }
        std::unordered_map<std::string, Candidate> candidates = std::move(*primary_candidates);

        // Relax on zero: the exact adjacent-phrase match above
        // found nothing, but the words themselves might each be real and
        // just not adjacent/ordered the way the caller typed them (the
        // case it handles: query "register tool" doesn't phrase-
        // match "tool_registry" — wrong order, "register" != "registry" —
        // but an OR of the two words does, since "tool" is a real token
        // there). One retry only, no stemming, no fuzzy engine — and never
        // attempted for a single-word query, where there's nothing looser
        // to try. `relaxed` is surfaced per-hit (SearchHit::relaxed) rather
        // than changing this function's return type, so every existing
        // caller of Storage::search is unaffected by this addition.
        //
        // Words under 3 characters are dropped from the OR clause only
        // (the exact-phrase primary attempt above is untouched — adjacency
        // already keeps a short word specific enough there): a 1-2 char
        // token like "a" is near-zero search signal in a union query and
        // matches almost anything containing it as a standalone word —
        // caught by a real test collision, not a hypothetical one: query
        // "a_very_distinctive_comment_marker" split includes "a", and an
        // unfiltered OR clause matched an unrelated real symbol
        // (`a_real_function`, sharing only that one-letter token).
        bool relaxed = false;
        if (candidates.empty() && query_words.size() > 1)
        {
            if (auto relaxed_terms = build_relaxation_terms(query_words))
            {
                auto relaxed_candidates = run_symbol_fts_pass(db, repo_id, *relaxed_terms, candidate_limit);
                if (!relaxed_candidates)
                {
                    return std::unexpected(relaxed_candidates.error());
                }
                if (!relaxed_candidates->empty())
                {
                    candidates = std::move(*relaxed_candidates);
                    relaxed = true;
                }
            }
        }

        auto exact_stmt = Statement::create(
            db,
            repo_id ? "SELECT symbol_current.symbol_id FROM symbol_current JOIN file ON file.file_id = symbol_current.file_id "
                      "WHERE LOWER(symbol_current.name) = LOWER(?) AND file.repo_id = ?"
                    : "SELECT symbol_id FROM symbol_current WHERE LOWER(name) = LOWER(?)");
        if (!exact_stmt)
        {
            return std::unexpected(exact_stmt.error());
        }
        if (auto r = exact_stmt->bind(1, query); !r)
        {
            return std::unexpected(r.error());
        }
        if (repo_id)
        {
            if (auto r = exact_stmt->bind(2, *repo_id); !r)
            {
                return std::unexpected(r.error());
            }
        }
        while (true)
        {
            auto row = exact_stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                break;
            }
            candidates.try_emplace(exact_stmt->column_text(0), Candidate{.bm25 = std::nullopt});
        }

        std::unordered_map<std::string, float> semantic_scores;
        if (semantic.active())
        {
            // Adds semantic-only candidates too — a paraphrase query with no
            // literal token overlap would never be found by FTS5 at all.
            for (auto& owner_id : query_semantic_candidates(db, semantic, "symbol", candidate_ids(candidates), limit, repo_id, semantic_scores))
            {
                candidates.try_emplace(std::move(owner_id), Candidate{.bm25 = std::nullopt});
            }
        }

        const std::string query_lower = to_lower(query);
        std::vector<SearchHit> hits;
        hits.reserve(candidates.size());

        // Zero-leak rule: an
        // UNSCOPED (no explicit `repo`) search must not mean "every repo in
        // the database," which would hand every other workspace's symbols to
        // any authenticated principal. Only applies when `repo_id` (the
        // explicit, already-authorized scope) is absent AND a real
        // principal is asking — the operator (`nullopt` viewer) keeps
        // seeing everything, same as it always has. `visible_repo_ids`
        // itself preserves NULL-workspace repos (unassigned — visible to
        // anyone) on top of the caller's own workspace memberships.
        // An explicit workspace filter replaces this
        // expansion — it is narrower, and the tool authorized it.
        const bool scope_to_visible_repos = !repo_id && viewer_principal_id.has_value() && scope_sets == nullptr;
        std::unordered_set<std::int64_t> visible_repos;
        // The repos reachable ONLY via
        // workspace_link, so the scoring loop below can apply the
        // rank discount to exactly those hits. Stays empty when
        // `follow_links` is false — see the branch below, which also
        // strips these ids out of `visible_repos` entirely so an opted-out
        // caller never sees them at all, not just ranked lower.
        std::unordered_set<std::int64_t> linked_repos;
        if (scope_to_visible_repos)
        {
            auto sets = resolve_principal_file_repo_sets(db, *viewer_principal_id, follow_links);
            if (!sets)
            {
                return std::unexpected(sets.error());
            }
            visible_repos = std::move(sets->visible);
            linked_repos = std::move(sets->linked);
        }

        // One variant now, not two: the UI wants each hit's repo
        // (SearchHit::repo_root), so the file->repo join happens
        // unconditionally — the visible-repos check just reads its repo_id
        // column conditionally in code instead of conditionally existing.
        auto detail_stmt = Statement::create(
            db,
            "SELECT sc.kind, sc.name, sc.qualified_name, sc.signature, sc.path, sc.start_line, sc.end_line, sc.entity_id, f.repo_id, "
            "COALESCE(r.root_path, '') "
            "FROM symbol_current sc JOIN file f ON f.file_id = sc.file_id JOIN repo r ON r.repo_id = f.repo_id WHERE sc.symbol_id = ?");
        if (!detail_stmt)
        {
            return std::unexpected(detail_stmt.error());
        }

        for (const auto& [symbol_id, candidate] : candidates)
        {
            if (auto r = detail_stmt->bind(1, symbol_id); !r)
            {
                return std::unexpected(r.error());
            }
            auto row = detail_stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                // Stale FTS/exact-match row whose symbol_current entry is
                // gone (e.g. a rename mid-search) —
                // skip rather than surface a broken hit.
                if (auto r = detail_stmt->reset(); !r)
                {
                    return std::unexpected(r.error());
                }
                continue;
            }
            if ((scope_to_visible_repos && !visible_repos.contains(detail_stmt->column_int64(8))) ||
                (scope_sets != nullptr && !scope_sets->allows_repo(detail_stmt->column_int64(8))))
            {
                // A real candidate, just not one this principal's default
                // view includes — same "skip, don't explain" treatment as
                // the stale-row case above, indistinguishable to the
                // caller on purpose.
                if (auto r = detail_stmt->reset(); !r)
                {
                    return std::unexpected(r.error());
                }
                continue;
            }

            SearchHit hit;
            hit.result_type = "symbol";
            hit.symbol_id = symbol_id;
            hit.kind = detail_stmt->column_text(0);
            hit.name = detail_stmt->column_text(1);
            hit.qualified_name = detail_stmt->column_text(2);
            hit.signature = detail_stmt->column_text(3);
            hit.path = detail_stmt->column_text(4);
            hit.start_line = static_cast<std::uint32_t>(detail_stmt->column_int64(5));
            hit.end_line = static_cast<std::uint32_t>(detail_stmt->column_int64(6));
            if (!detail_stmt->column_is_null(7))
            {
                hit.entity_id = detail_stmt->column_text(7);
            }
            hit.repo_root = detail_stmt->column_text(9);

            hit.score.bm25 = candidate.bm25;
            hit.score.exact_name = to_lower(hit.name) == query_lower ? 1.0 : 0.0;
            const bool qualified_prefix_match = to_lower(hit.qualified_name).starts_with(query_lower);
            const bool leaf_prefix_match = to_lower(std::string(leaf_name(hit.qualified_name))).starts_with(query_lower);
            hit.score.qualified_prefix = (qualified_prefix_match || leaf_prefix_match) ? 1.0 : 0.0;
            if (auto it = semantic_scores.find(symbol_id); it != semantic_scores.end())
            {
                hit.score.semantic_cosine = static_cast<double>(it->second);
            }
            else
            {
                hit.score.semantic_cosine = std::nullopt; // no provider configured, or this symbol was never embedded
            }
            hit.score.kind_weight = kind_weight_for(hit.kind);
            hit.score.recency = 0.0; // reserved

            // bm25() is negative-is-better in SQLite's own convention;
            // negate so higher-is-better like every other component here.
            // exact_name still dominates by design — a literal exact-name
            // match must never lose to a merely well-ranked lexical one.
            // qualified_prefix no longer does (see kQualifiedPrefixWeight);
            // the test-path down-weight below applies last, to the total,
            // so it discounts every component uniformly rather than only
            // the prefix bonus.
            hit.score.total = (hit.score.bm25 ? -*hit.score.bm25 : 0.0) +
                               hit.score.exact_name * 1000.0 +
                               hit.score.qualified_prefix * kQualifiedPrefixWeight +
                               (hit.score.semantic_cosine ? *hit.score.semantic_cosine * SEMANTIC_WEIGHT : 0.0) +
                               hit.score.kind_weight;
            if (has_test_path_segment(hit.path))
            {
                hit.score.total *= kTestPathDownweight;
            }
            // See kLinkedWorkspaceDownweight's
            // own comment. repo_id is column 8 in detail_stmt above.
            if (linked_repos.contains(detail_stmt->column_int64(8)) ||
                (scope_sets != nullptr && scope_sets->linked_repos.contains(detail_stmt->column_int64(8))))
            {
                hit.score.total *= kLinkedWorkspaceDownweight;
            }
            hit.relaxed = relaxed;

            hits.push_back(std::move(hit));

            if (auto r = detail_stmt->reset(); !r)
            {
                return std::unexpected(r.error());
            }
        }

        std::sort(hits.begin(), hits.end(), [](const SearchHit& a, const SearchHit& b) {
            return a.score.total > b.score.total;
        });
        if (static_cast<int>(hits.size()) > limit)
        {
            hits.resize(static_cast<std::size_t>(limit));
        }
        return hits;
        }

        // Same shape as run_symbol_fts_pass above, over the memory corpus:
        // one lexical pass with caller-built terms, factored out so the
        // relaxation retry (the arm must not bind a phrase directly with
        // no fallback at all) can reuse the
        // exact same scoping shape instead of a second hand-copied block.
        // `memory.repo_id IS NULL` stays visible even when `repo_id` is
        // given (MemorySearchFilter) — see search()'s own doc comment:
        // memory.repo_id is optional by design, and every memory written
        // before that migration defaults to NULL there, so a strict
        // equality filter would silently hide all of them the moment
        // scoping started being used at all.
        [[nodiscard]] std::expected<std::unordered_map<std::string, Candidate>, Error> run_memory_fts_pass(
            Database& db,
            std::optional<std::int64_t> repo_id,
            const SearchTerms& terms,
            int candidate_limit)
        {
            auto matches = search_index(db).query_memories(db, terms, MemorySearchFilter{.repo_id = repo_id}, candidate_limit);
            if (!matches)
            {
                return std::unexpected(matches.error());
            }
            std::unordered_map<std::string, Candidate> candidates;
            for (auto& match : *matches)
            {
                candidates[std::move(match.id)] = Candidate{.bm25 = match.bm25};
            }
            return candidates;
        }

        // Same shape as search_symbols_impl above, over `memory`/`memory_fts`
        // instead of `symbol_current`/`symbol_fts`: FTS5 lexical candidates
        // merged with a direct exact-title lookup, scored the same way
        // (exact_name here means "exact title match", not a symbol name).
        // The relax-on-zero retry applies here too: binding fts_phrase(query)
        // directly with no fallback would silently return zero hits for a
        // genuine multi-word match (both words present, just not
        // phrase-adjacent), as symbol/file search would without it.
        [[nodiscard]] std::expected<std::vector<SearchHit>, Error> search_memories_impl(
            Database& db,
            std::string_view query,
            int limit,
            SemanticContext& semantic,
            std::optional<std::int64_t> repo_id,
            std::optional<std::int64_t> viewer_principal_id,
            const std::optional<std::vector<std::string>>& kinds,
            bool follow_links,
            const WorkspaceScopeSets* scope_sets)
        {
            const int candidate_limit = std::max(limit, 1) * 20;
            const auto query_words = split_query_words(query);
            const std::string normalized_query = normalize_query_words(query, query_words);

            auto primary_candidates = run_memory_fts_pass(db, repo_id, SearchTerms::phrase(normalized_query), candidate_limit);
            if (!primary_candidates)
            {
                return std::unexpected(primary_candidates.error());
            }
            std::unordered_map<std::string, Candidate> candidates = std::move(*primary_candidates);

            // A renamed workspace slug or repo name in the query also matches a memory
            // whose text still says the old name (rename_map); such a hit carries the moved line.
            auto old_names = old_name_query_texts(db, normalized_query);
            if (!old_names)
            {
                return std::unexpected(old_names.error());
            }
            for (const auto& old_query : *old_names)
            {
                auto more = run_memory_fts_pass(db, repo_id, SearchTerms::phrase(old_query), candidate_limit);
                if (!more)
                {
                    return std::unexpected(more.error());
                }
                for (auto& [id, candidate] : *more)
                {
                    candidates.try_emplace(id, candidate);
                }
            }

            // Relax on zero:
            // never attempted for a single-word query, where there's
            // nothing looser to try.
            bool relaxed = false;
            if (candidates.empty() && query_words.size() > 1)
            {
                if (auto relaxed_terms = build_relaxation_terms(query_words))
                {
                    auto relaxed_candidates = run_memory_fts_pass(db, repo_id, *relaxed_terms, candidate_limit);
                    if (!relaxed_candidates)
                    {
                        return std::unexpected(relaxed_candidates.error());
                    }
                    if (!relaxed_candidates->empty())
                    {
                        candidates = std::move(*relaxed_candidates);
                        relaxed = true;
                    }
                }
            }

            auto exact_stmt = Statement::create(
                db,
                repo_id ? "SELECT memory_id FROM memory WHERE LOWER(title) = LOWER(?) AND superseded_by IS NULL "
                          "AND (repo_id = ? OR repo_id IS NULL)"
                        : "SELECT memory_id FROM memory WHERE LOWER(title) = LOWER(?) AND superseded_by IS NULL");
            if (!exact_stmt)
            {
                return std::unexpected(exact_stmt.error());
            }
            if (auto r = exact_stmt->bind(1, query); !r)
            {
                return std::unexpected(r.error());
            }
            if (repo_id)
            {
                if (auto r = exact_stmt->bind(2, *repo_id); !r)
                {
                    return std::unexpected(r.error());
                }
            }
            while (true)
            {
                auto row = exact_stmt->step();
                if (!row)
                {
                    return std::unexpected(row.error());
                }
                if (!*row)
                {
                    break;
                }
                candidates.try_emplace(exact_stmt->column_text(0), Candidate{.bm25 = std::nullopt});
            }

            std::unordered_map<std::string, float> semantic_scores;
            if (semantic.active())
            {
                for (auto& owner_id : query_semantic_candidates(db, semantic, "memory", candidate_ids(candidates), limit, repo_id, semantic_scores))
                {
                    candidates.try_emplace(std::move(owner_id), Candidate{.bm25 = std::nullopt});
                }
            }

            const std::string query_lower = to_lower(query);
            std::vector<SearchHit> hits;
            hits.reserve(candidates.size());

            // Only current (non-superseded) memories are searchable — a
            // superseded memory stays reachable by id (see MemoryStore's
            // `remember`) but shouldn't surface in ranked results.
            //
            // The visibility filter and the
            // zero-leak fix live HERE, not
            // at each of the three candidate-gathering queries above (FTS,
            // exact-title, the vector store): every candidate funnels
            // through this one detail lookup before becoming a hit, so
            // filtering here is equivalent to filtering all three sources
            // and touches one query instead of three. `!*row` (no match)
            // already means "skip this candidate" below — a
            // visibility- or workspace-excluded memory takes that same
            // path, indistinguishable from one that's superseded or was
            // deleted, which is exactly the point: it must not surface at
            // all, not surface with an explanation.
            //
            // `scope_to_visible_repos` mirrors search_symbols_impl's own
            // flag: only when `repo_id` (the explicit, already-authorized
            // scope) is absent AND a real principal is asking — the
            // operator keeps seeing everything. A memory with no `repo_id`
            // of its own (not about any one project) stays visible either
            // way, same "memory isn't necessarily about one project"
            // precedent as always — only a memory tied to a SPECIFIC repo
            // outside the caller's visible set is excluded.
            // This arm keeps visible_repo_ids as it is -- a repo_link adds files and symbols,
            // never a memory, also not one bound to the linked repo.
            const bool scope_to_visible_repos = !repo_id && viewer_principal_id.has_value() && scope_sets == nullptr; // see search_symbols_impl
            std::unordered_set<std::int64_t> visible_repos;
            std::unordered_set<std::int64_t> linked_repos; // see kLinkedWorkspaceDownweight
            if (scope_to_visible_repos)
            {
                auto visible = Storage::visible_repo_ids(db, *viewer_principal_id);
                if (!visible)
                {
                    return std::unexpected(visible.error());
                }
                visible_repos = std::move(*visible);
                auto linked = Storage::linked_repo_ids(db, *viewer_principal_id);
                if (!linked)
                {
                    return std::unexpected(linked.error());
                }
                if (follow_links)
                {
                    linked_repos = std::move(*linked);
                }
                else
                {
                    for (const auto repo_id_to_drop : *linked)
                    {
                        visible_repos.erase(repo_id_to_drop);
                    }
                }
            }

            auto detail_stmt = Statement::create(
                db,
                viewer_principal_id
                    ? "SELECT kind, title, body, repo_id, workspace_id FROM memory WHERE memory_id = ? AND superseded_by IS NULL "
                      "AND (visibility = 'workspace' OR author_id = ?)"
                    : "SELECT kind, title, body, repo_id, workspace_id FROM memory WHERE memory_id = ? AND superseded_by IS NULL");
            if (!detail_stmt)
            {
                return std::unexpected(detail_stmt.error());
            }

            for (const auto& [memory_id, candidate] : candidates)
            {
                if (auto r = detail_stmt->bind(1, memory_id); !r)
                {
                    return std::unexpected(r.error());
                }
                if (viewer_principal_id)
                {
                    if (auto r = detail_stmt->bind(2, *viewer_principal_id); !r)
                    {
                        return std::unexpected(r.error());
                    }
                }
                auto row = detail_stmt->step();
                if (!row)
                {
                    return std::unexpected(row.error());
                }
                if (!*row)
                {
                    if (auto r = detail_stmt->reset(); !r)
                    {
                        return std::unexpected(r.error());
                    }
                    continue;
                }
                if ((scope_to_visible_repos && !detail_stmt->column_is_null(3) && !visible_repos.contains(detail_stmt->column_int64(3))) ||
                    (scope_sets != nullptr && !scope_sets->allows_row(nullable_int64(*detail_stmt, 4), nullable_int64(*detail_stmt, 3))))
                {
                    if (auto r = detail_stmt->reset(); !r)
                    {
                        return std::unexpected(r.error());
                    }
                    continue;
                }

                // `kinds`
                // given is an ALLOW-list (only those kinds surface); absent,
                // the default excludes kind='session' specifically — a
                // session record is log-shaped and recency-queried, not
                // what an ordinary lexical/semantic search over facts and
                // decisions wants mixed in, and the noise-discipline
                // concern is exactly this. The digest
                // tool queries session records through list_memory_overviews
                // directly, never through this function, so it's
                // unaffected either way.
                const std::string memory_kind = detail_stmt->column_text(0);
                const bool kind_allowed = kinds ? (std::find(kinds->begin(), kinds->end(), memory_kind) != kinds->end())
                                                 : (memory_kind != "session");
                if (!kind_allowed)
                {
                    if (auto r = detail_stmt->reset(); !r)
                    {
                        return std::unexpected(r.error());
                    }
                    continue;
                }

                SearchHit hit;
                hit.result_type = "memory";
                hit.memory_id = memory_id;
                hit.kind = memory_kind;
                hit.title = detail_stmt->column_text(1);
                hit.body = detail_stmt->column_text(2);

                hit.score.bm25 = candidate.bm25;
                hit.score.exact_name = to_lower(hit.title) == query_lower ? 1.0 : 0.0;
                hit.score.qualified_prefix = 0.0; // no analogous concept for a memory
                if (auto it = semantic_scores.find(memory_id); it != semantic_scores.end())
                {
                    hit.score.semantic_cosine = static_cast<double>(it->second);
                }
                else
                {
                    hit.score.semantic_cosine = std::nullopt;
                }
                hit.score.kind_weight = 0.0;
                hit.score.recency = 0.0;

                hit.score.total = (hit.score.bm25 ? -*hit.score.bm25 : 0.0) + hit.score.exact_name * 1000.0 +
                                   (hit.score.semantic_cosine ? *hit.score.semantic_cosine * SEMANTIC_WEIGHT : 0.0);
                // See kLinkedWorkspaceDownweight's
                // own comment. repo_id is column 3 in detail_stmt above;
                // a memory with no repo_id of its own was never eligible
                // to be excluded above either, so it's never "linked."
                if ((!detail_stmt->column_is_null(3) && linked_repos.contains(detail_stmt->column_int64(3))) ||
                    (scope_sets != nullptr && scope_sets->is_linked_row(nullable_int64(*detail_stmt, 4), nullable_int64(*detail_stmt, 3))))
                {
                    hit.score.total *= kLinkedWorkspaceDownweight;
                }
                hit.relaxed = relaxed;

                hits.push_back(std::move(hit));

                if (auto r = detail_stmt->reset(); !r)
                {
                    return std::unexpected(r.error());
                }
            }

            std::sort(hits.begin(), hits.end(), [](const SearchHit& a, const SearchHit& b) {
                return a.score.total > b.score.total;
            });
            if (static_cast<int>(hits.size()) > limit)
            {
                hits.resize(static_cast<std::size_t>(limit));
            }
            return hits;
        }

        // The work arm: plans, tasks, questions, and
        // goals out of the one shared work_fts corpus, in the
        // memory arm's own shape (FTS + exact-title + optional semantic
        // candidates, every candidate funneled through one detail lookup
        // per kind). Scoping mirrors the memory arm's permissive repo
        // convention; superseded plans are unsearchable exactly like
        // superseded memories (reachable by id, absent from ranked results
        // — the successor is what should surface). An abandoned plan or a
        // cancelled task stays findable: it has no successor standing in
        // for it, and its close_note/state IS the answer to "what happened
        // to X". A question has no superseding concept at all (re-ruling
        // updates the same row; the history lives in the auto-written
        // decision memory instead), so every status — open, answered,
        // withdrawn — stays findable the same way a done task does. A goal
        // likewise has no superseding concept — "reached"/"dropped" stay
        // findable the same way. No visibility filter — work rows are
        // team objects, never private.
        struct WorkCandidate
        {
            std::optional<double> bm25;
            std::string owner_kind; // "plan" | "task" | "question" | "goal"
        };

        // Same shape as run_symbol_fts_pass/run_memory_fts_pass above, over
        // the work corpus — one lexical pass with caller-built terms,
        // factored out so the relaxation retry below (the arm must not
        // bind a phrase directly with no fallback) reuses the exact
        // same query instead of a hand-copied second block. Repo scoping
        // happens at the detail funnel in search_work_impl, not here — the
        // work corpus's owner spans several tables, so filtering at the
        // lexical pass would need a per-kind join for a corpus that is tiny
        // compared to symbols anyway.
        [[nodiscard]] std::expected<std::unordered_map<std::string, WorkCandidate>, Error> run_work_fts_pass(
            Database& db, const SearchTerms& terms, int candidate_limit)
        {
            auto matches = search_index(db).query_work(db, terms, candidate_limit);
            if (!matches)
            {
                return std::unexpected(matches.error());
            }
            std::unordered_map<std::string, WorkCandidate> candidates;
            for (auto& match : *matches)
            {
                candidates[std::move(match.owner_id)] = WorkCandidate{.bm25 = match.bm25, .owner_kind = std::move(match.owner_kind)};
            }
            return candidates;
        }

        // The work arm: plans and tasks out of the one
        // shared work_fts corpus, in the memory arm's own shape (FTS +
        // exact-title + optional semantic candidates). The
        // relax-on-zero retry applies here too now — never
        // attempted for a single-word query.
        [[nodiscard]] std::expected<std::vector<SearchHit>, Error> search_work_impl(
            Database& db,
            std::string_view query,
            int limit,
            SemanticContext& semantic,
            std::optional<std::int64_t> repo_id,
            const WorkspaceScopeSets* scope_sets)
        {
            const int candidate_limit = std::max(limit, 1) * 20;
            const auto query_words = split_query_words(query);
            const std::string normalized_query = normalize_query_words(query, query_words);

            auto primary_candidates = run_work_fts_pass(db, SearchTerms::phrase(normalized_query), candidate_limit);
            if (!primary_candidates)
            {
                return std::unexpected(primary_candidates.error());
            }
            std::unordered_map<std::string, WorkCandidate> candidates = std::move(*primary_candidates);

            // The old-name pass, as in the memory arm.
            auto old_names = old_name_query_texts(db, normalized_query);
            if (!old_names)
            {
                return std::unexpected(old_names.error());
            }
            for (const auto& old_query : *old_names)
            {
                auto more = run_work_fts_pass(db, SearchTerms::phrase(old_query), candidate_limit);
                if (!more)
                {
                    return std::unexpected(more.error());
                }
                for (auto& [id, candidate] : *more)
                {
                    candidates.try_emplace(id, candidate);
                }
            }

            bool relaxed = false;
            if (candidates.empty() && query_words.size() > 1)
            {
                if (auto relaxed_terms = build_relaxation_terms(query_words))
                {
                    auto relaxed_candidates = run_work_fts_pass(db, *relaxed_terms, candidate_limit);
                    if (!relaxed_candidates)
                    {
                        return std::unexpected(relaxed_candidates.error());
                    }
                    if (!relaxed_candidates->empty())
                    {
                        candidates = std::move(*relaxed_candidates);
                        relaxed = true;
                    }
                }
            }

            auto exact_stmt = Statement::create(
                db,
                "SELECT 'plan', plan_id FROM plan WHERE LOWER(title) = LOWER(?1) AND superseded_by IS NULL "
                "UNION ALL SELECT 'task', task_id FROM task WHERE LOWER(title) = LOWER(?1) "
                "UNION ALL SELECT 'question', question_id FROM question WHERE LOWER(title) = LOWER(?1) "
                "UNION ALL SELECT 'goal', goal_id FROM goal WHERE LOWER(title) = LOWER(?1)");
            if (!exact_stmt)
            {
                return std::unexpected(exact_stmt.error());
            }
            if (auto r = exact_stmt->bind(1, query); !r)
            {
                return std::unexpected(r.error());
            }
            while (true)
            {
                auto row = exact_stmt->step();
                if (!row)
                {
                    return std::unexpected(row.error());
                }
                if (!*row)
                {
                    break;
                }
                candidates.try_emplace(
                    exact_stmt->column_text(1), WorkCandidate{.bm25 = std::nullopt, .owner_kind = exact_stmt->column_text(0)});
            }

            std::unordered_map<std::string, float> semantic_scores;
            if (semantic.active())
            {
                // Both kinds are asked before either is merged: if the second one
                // fails, this arm answers lexically rather than half semantically.
                std::vector<std::pair<const char*, std::vector<std::string>>> top_by_kind;
                for (const char* owner_kind : {"plan", "task"})
                {
                    std::vector<std::string> lexical_ids;
                    for (const auto& [id, candidate] : candidates)
                    {
                        if (candidate.owner_kind == owner_kind)
                        {
                            lexical_ids.push_back(id);
                        }
                    }
                    if (semantic.active())
                    {
                        top_by_kind.emplace_back(owner_kind, query_semantic_candidates(db, semantic, owner_kind, lexical_ids, limit, repo_id, semantic_scores));
                    }
                }
                if (semantic.active())
                {
                    for (auto& [owner_kind, owner_ids] : top_by_kind)
                    {
                        for (auto& owner_id : owner_ids)
                        {
                            candidates.try_emplace(std::move(owner_id), WorkCandidate{.bm25 = std::nullopt, .owner_kind = owner_kind});
                        }
                    }
                }
                else
                {
                    semantic_scores.clear();
                }
            }

            auto plan_stmt = Statement::create(
                db,
                "SELECT title, COALESCE(summary, ''), status, repo_id, workspace_id FROM plan WHERE plan_id = ? AND superseded_by IS NULL");
            if (!plan_stmt)
            {
                return std::unexpected(plan_stmt.error());
            }
            auto task_stmt = Statement::create(
                db, "SELECT title, COALESCE(body, ''), status, repo_id, workspace_id FROM task WHERE task_id = ?");
            if (!task_stmt)
            {
                return std::unexpected(task_stmt.error());
            }
            // No superseded_by-style exclusion here — see the WorkCandidate
            // comment above: a question is never superseded, so every
            // status stays findable exactly like a task's.
            auto question_stmt = Statement::create(
                db, "SELECT title, COALESCE(body, ''), status, repo_id, workspace_id FROM question WHERE question_id = ?");
            if (!question_stmt)
            {
                return std::unexpected(question_stmt.error());
            }
            // A goal has no repo_id column at all (it's a
            // workspace-level milestone, never tied to one repo); the
            // literal NULL keeps this statement's column shape identical
            // to plan/task/question's own (title, body, status, repo_id)
            // so the shared skip-on-repo-mismatch check below doesn't need
            // a goal-specific branch — NULL never matches a repo filter,
            // which is exactly the honest "not scoped to any repo" answer.
            auto goal_stmt = Statement::create(
                db, "SELECT title, COALESCE(summary, ''), status, NULL, workspace_id FROM goal WHERE goal_id = ?");
            if (!goal_stmt)
            {
                return std::unexpected(goal_stmt.error());
            }

            const std::string query_lower = to_lower(query);
            std::vector<SearchHit> hits;
            hits.reserve(candidates.size());
            for (const auto& [owner_id, candidate] : candidates)
            {
                Statement& detail = candidate.owner_kind == "plan" ? *plan_stmt
                    : candidate.owner_kind == "question"           ? *question_stmt
                    : candidate.owner_kind == "goal"                ? *goal_stmt
                                                                     : *task_stmt;
                if (auto r = detail.bind(1, owner_id); !r)
                {
                    return std::unexpected(r.error());
                }
                auto row = detail.step();
                if (!row)
                {
                    return std::unexpected(row.error());
                }
                // A workspace filter keeps only rows of
                // the allowed workspaces (a work row always has one).
                const bool skip = !*row ||
                    (repo_id && !detail.column_is_null(3) && detail.column_int64(3) != *repo_id) ||
                    (scope_sets != nullptr && !scope_sets->allows_row(detail.column_int64(4), nullable_int64(detail, 3)));
                if (skip)
                {
                    if (auto r = detail.reset(); !r)
                    {
                        return std::unexpected(r.error());
                    }
                    continue;
                }

                SearchHit hit;
                hit.result_type = "work";
                hit.work_id = owner_id;
                hit.work_kind = candidate.owner_kind;
                hit.title = detail.column_text(0);
                hit.body = detail.column_text(1);
                hit.work_status = detail.column_text(2);

                hit.score.bm25 = candidate.bm25;
                hit.score.exact_name = to_lower(hit.title) == query_lower ? 1.0 : 0.0;
                hit.score.qualified_prefix = 0.0;
                if (auto it = semantic_scores.find(owner_id); it != semantic_scores.end())
                {
                    hit.score.semantic_cosine = static_cast<double>(it->second);
                }
                else
                {
                    hit.score.semantic_cosine = std::nullopt;
                }
                hit.score.kind_weight = 0.0;
                hit.score.recency = 0.0;
                hit.score.total = (hit.score.bm25 ? -*hit.score.bm25 : 0.0) + hit.score.exact_name * 1000.0 +
                    (hit.score.semantic_cosine ? *hit.score.semantic_cosine * SEMANTIC_WEIGHT : 0.0);
                if (scope_sets != nullptr && scope_sets->is_linked_row(detail.column_int64(4), nullable_int64(detail, 3)))
                {
                    hit.score.total *= kLinkedWorkspaceDownweight;
                }
                hit.relaxed = relaxed;

                hits.push_back(std::move(hit));
                if (auto r = detail.reset(); !r)
                {
                    return std::unexpected(r.error());
                }
            }

            std::sort(hits.begin(), hits.end(), [](const SearchHit& a, const SearchHit& b) {
                return a.score.total > b.score.total;
            });
            if (static_cast<int>(hits.size()) > limit)
            {
                hits.resize(static_cast<std::size_t>(limit));
            }
            return hits;
        }

        struct FileLineCandidate
        {
            std::int64_t file_id{};
            std::int64_t line_no{};
            std::string text;
            std::string path;
            double bm25{};
            std::int64_t repo_id{};
        };

        // One lexical pass over the file-line corpus; each match carries its
        // file's path and repo directly (the engine joins `file`, avoiding
        // an N+1 lookup — a query can easily surface many lines from the
        // same handful of files). Same repo-scoping convention as
        // run_symbol_fts_pass.
        [[nodiscard]] std::expected<std::vector<FileLineCandidate>, Error> run_file_line_fts_pass(
            Database& db,
            std::optional<std::int64_t> repo_id,
            const SearchTerms& terms,
            int candidate_limit)
        {
            auto matches = search_index(db).query_file_lines(db, terms, FileLineSearchFilter{.repo_id = repo_id}, candidate_limit);
            if (!matches)
            {
                return std::unexpected(matches.error());
            }
            std::vector<FileLineCandidate> out;
            for (auto& match : *matches)
            {
                FileLineCandidate candidate;
                candidate.file_id = match.file_id;
                candidate.line_no = match.line_no;
                candidate.text = std::move(match.text);
                candidate.bm25 = match.bm25;
                candidate.path = std::move(match.path);
                candidate.repo_id = match.repo_id;
                out.push_back(std::move(candidate));
            }
            return out;
        }

        // search_symbols_impl's shape, over file_line_fts
        // instead of symbol_fts — one row per matched line in a text-mode
        // file (see file_line_fts's own schema comment for what
        // "text-mode" means and why parseable files are never in here).
        // No exact-name/qualified-prefix concept applies to an arbitrary
        // line of text, so score is bm25 alone; kind_weight stays 0
        // (SearchHit's own default), the ranking seam that
        // explains why a symbol hit outranks a file_line hit at equal
        // bm25 in a merged result — though in practice this function only
        // ever runs when nothing else was found at all (search()'s own
        // zero-hit fallback rung), so that tie rarely actually happens.
        // Query normalization and OR-relaxation apply
        // identically — one query pipeline, two indexes behind it.
        [[nodiscard]] std::expected<std::vector<SearchHit>, Error> search_files_impl(
            Database& db,
            std::string_view query,
            int limit,
            std::optional<std::int64_t> repo_id,
            std::optional<std::int64_t> viewer_principal_id,
            bool follow_links,
            const WorkspaceScopeSets* scope_sets)
        {
            const int candidate_limit = std::max(limit, 1) * 20;

            // An unscoped search by a real principal reads the file lines of
            // exactly the repos the symbol arm reads (search_symbols_impl's scope_to_visible_repos: same condition,
            // same sets, same downweight); the operator (no principal) still reads every repo; an explicit repo or a
            // workspace filter replaces this, as it does for the symbol arm.
            const bool scope_to_visible_repos = !repo_id && viewer_principal_id.has_value() && scope_sets == nullptr;
            PrincipalRepoSets principal_sets;
            if (scope_to_visible_repos)
            {
                auto sets = resolve_principal_file_repo_sets(db, *viewer_principal_id, follow_links);
                if (!sets)
                {
                    return std::unexpected(sets.error());
                }
                principal_sets = std::move(*sets);
            }

            const auto query_words = split_query_words(query);
            const std::string normalized_query = normalize_query_words(query, query_words);

            auto primary = run_file_line_fts_pass(db, repo_id, SearchTerms::phrase(normalized_query), candidate_limit);
            if (!primary)
            {
                return std::unexpected(primary.error());
            }
            std::vector<FileLineCandidate> candidates = std::move(*primary);

            bool relaxed = false;
            if (candidates.empty() && query_words.size() > 1)
            {
                if (auto relaxed_terms = build_relaxation_terms(query_words))
                {
                    auto relaxed_pass = run_file_line_fts_pass(db, repo_id, *relaxed_terms, candidate_limit);
                    if (!relaxed_pass)
                    {
                        return std::unexpected(relaxed_pass.error());
                    }
                    if (!relaxed_pass->empty())
                    {
                        candidates = std::move(*relaxed_pass);
                        relaxed = true;
                    }
                }
            }

            std::vector<SearchHit> hits;
            hits.reserve(candidates.size());
            for (const auto& candidate : candidates)
            {
                // Same repo set as the symbol arm.
                if ((scope_to_visible_repos && !principal_sets.visible.contains(candidate.repo_id)) ||
                    (scope_sets != nullptr && !scope_sets->allows_repo(candidate.repo_id)))
                {
                    continue;
                }
                SearchHit hit;
                hit.result_type = "file_line";
                hit.path = candidate.path;
                hit.start_line = static_cast<std::uint32_t>(candidate.line_no);
                hit.end_line = static_cast<std::uint32_t>(candidate.line_no);
                hit.signature = candidate.text; // the line's own text, in the same field a symbol's declarator normally occupies
                hit.score.bm25 = candidate.bm25;
                hit.score.total = -candidate.bm25; // bm25() is negative-is-better; no other component applies here
                if (principal_sets.linked.contains(candidate.repo_id) ||
                    (scope_sets != nullptr && scope_sets->linked_repos.contains(candidate.repo_id)))
                {
                    hit.score.total *= kLinkedWorkspaceDownweight;
                }
                hit.relaxed = relaxed;
                hits.push_back(std::move(hit));
            }

            std::sort(hits.begin(), hits.end(), [](const SearchHit& a, const SearchHit& b) {
                return a.score.total > b.score.total;
            });
            if (static_cast<int>(hits.size()) > limit)
            {
                hits.resize(static_cast<std::size_t>(limit));
            }
            return hits;
        }

        // The one shared implementation behind both public `search`
        // overloads (Search.hpp: `int limit` and `PageRequest
        // page_request`) — the "don't duplicate pagination
        // logic at two layers" rule applies inside Storage::search
        // itself too, not just across its MCP tool/HTTP route callers.
        // `limit` here means exactly what it always has ("return up to
        // this many, highest-ranked first"); the paginated overload is
        // the only caller that ever passes anything other than its own
        // untouched `limit` argument straight through — it passes
        // `offset + page_size + 1` instead, then slices the page it
        // actually wants out of the result (see SearchPage's own doc
        // comment for why "+1" is enough to make `has_more` honest).
        [[nodiscard]] std::expected<std::vector<SearchHit>, Error> search_core_impl(
            Database& db,
            std::string_view query,
            SearchScope scope,
            int limit,
            const Embedding::Provider* provider,
            std::string_view representation,
            std::optional<std::int64_t> repo_id,
            std::optional<std::int64_t> viewer_principal_id,
            const std::optional<std::vector<std::string>>& kinds,
            bool follow_links,
            const std::optional<SearchWorkspaceFilter>& workspace_filter,
            Vector::Store* vector_store,
            std::optional<std::string>* semantic_unavailable)
        {
        // resolved once, shared by every arm; an
        // explicit repo_id wins over it (Search.hpp's own contract).
        std::optional<WorkspaceScopeSets> scope_sets_storage;
        if (workspace_filter && !repo_id)
        {
            auto resolved = resolve_workspace_scope_sets(db, *workspace_filter, follow_links);
            if (!resolved)
            {
                return std::unexpected(resolved.error());
            }
            scope_sets_storage = std::move(*resolved);
        }
        const WorkspaceScopeSets* scope_sets = scope_sets_storage ? &*scope_sets_storage : nullptr;

        // Embedded once here rather than once per scope — scope "all" would
        // otherwise cost two HTTP round trips for the same query text.
        std::optional<std::vector<float>> query_vec;
        std::string model;
        SemanticContext semantic;
        semantic.unavailable_out = semantic_unavailable;
        if (provider != nullptr)
        {
            // A provider that fails to
            // embed the query (down, timed out, malformed answer) no longer
            // fails the whole search — it answers lexically, exactly as if
            // no provider were configured. One attempt, no retry. Callers
            // that must SAY so (the `search` tool, GET /api/search) embed
            // the query themselves first and pass a precomputed vector;
            // everyone else (recall, direct callers) just degrades.
            const std::string_view texts[] = {query};
            auto embedded = provider->embed(texts);
            if (embedded && !embedded->empty() && !embedded->front().empty())
            {
                query_vec = std::move((*embedded)[0]);
                model = provider->model();
                semantic.store = vector_store != nullptr ? vector_store : &Vector::default_store();
                semantic.query = *query_vec;
                semantic.representation = representation;
                semantic.model = model;
            }
            else
            {
                semantic.report_unavailable(
                    "semantic unavailable: the embedding provider failed: " + (embedded ? std::string("it returned no vector") : embedded.error().message));
            }
        }

        if (scope == SearchScope::Symbols)
        {
            return search_symbols_impl(db, query, limit, semantic, repo_id, viewer_principal_id, follow_links, scope_sets);
        }
        if (scope == SearchScope::Memories)
        {
            return search_memories_impl(
                db, query, limit, semantic, repo_id, viewer_principal_id, kinds, follow_links, scope_sets);
        }
        if (scope == SearchScope::Files)
        {
            return search_files_impl(db, query, limit, repo_id, viewer_principal_id, follow_links, scope_sets);
        }
        if (scope == SearchScope::Work)
        {
            return search_work_impl(db, query, limit, semantic, repo_id, scope_sets);
        }

        // All: search both, merge by score.total, truncate once at the end
        // — not truncate-then-merge, or a query with many strong symbol
        // hits could crowd out a highly-relevant memory before the two
        // lists are even compared.
        auto symbol_hits = search_symbols_impl(db, query, limit, semantic, repo_id, viewer_principal_id, follow_links, scope_sets);
        if (!symbol_hits)
        {
            return std::unexpected(symbol_hits.error());
        }
        auto memory_hits = search_memories_impl(
            db, query, limit, semantic, repo_id, viewer_principal_id, kinds, follow_links, scope_sets);
        if (!memory_hits)
        {
            return std::unexpected(memory_hits.error());
        }
        // work joins All's merge the same way memories
        // do — one ranked list, plans/tasks interleaved by score.
        auto work_hits = search_work_impl(db, query, limit, semantic, repo_id, scope_sets);
        if (!work_hits)
        {
            return std::unexpected(work_hits.error());
        }

        std::vector<SearchHit> merged;
        merged.reserve(symbol_hits->size() + memory_hits->size() + work_hits->size());
        merged.insert(merged.end(), std::make_move_iterator(symbol_hits->begin()), std::make_move_iterator(symbol_hits->end()));
        merged.insert(merged.end(), std::make_move_iterator(memory_hits->begin()), std::make_move_iterator(memory_hits->end()));
        merged.insert(merged.end(), std::make_move_iterator(work_hits->begin()), std::make_move_iterator(work_hits->end()));

        // The relaxation ladder's final rung: fall back to file
        // content whenever nothing SOLID was found — either genuinely
        // nothing at all (merged.empty()) or every hit that did surface
        // only got there via a relaxed OR-of-words retry, never an exact
        // phrase/name match. The OLD rule ("skip fallback whenever `merged` is
        // non-empty") let the symbol arm's own OR-relaxation capture a
        // query before this rung ever got a chance to run — e.g.
        // "KAARNE_TOOL_GROUPS" splits into "kaarne"/"tool"/"groups", none of
        // which phrase-match any symbol, but the OR-relaxed retry matches
        // a pile of unrelated symbols merely sharing one of those tokens
        // (any `kaarne::...`-namespaced symbol shares "kaarne"; anything
        // "tool"-ish shares "tool") — `merged` was non-empty on pure noise,
        // so the real answer (CMakeLists.txt's own `KAARNE_TOOL_GROUPS`
        // line) never got a look-in, and the documented workaround was
        // `scope: "files"` explicitly. An exact (non-relaxed) hit is still
        // trusted outright — this is what keeps the common case (e.g.
        // query "tool", which resolves on symbol search's first pass and
        // never sets `relaxed` at all) a single fast pass with no wasted
        // file-content query, exactly as before. Every file hit this rung
        // adds is forced `relaxed` regardless of whether search_files_impl's
        // own exact-phrase attempt matched directly — reaching this rung AT
        // ALL means nothing better than a relaxed guess exists elsewhere,
        // which is the thing being signaled.
        const bool has_exact_hit = std::any_of(merged.begin(), merged.end(), [](const SearchHit& hit) { return !hit.relaxed; });
        if (merged.empty() || !has_exact_hit)
        {
            auto file_hits = search_files_impl(db, query, limit, repo_id, viewer_principal_id, follow_links, scope_sets);
            if (!file_hits)
            {
                return std::unexpected(file_hits.error());
            }
            for (auto& hit : *file_hits)
            {
                hit.relaxed = true;
            }
            merged.insert(merged.end(), std::make_move_iterator(file_hits->begin()), std::make_move_iterator(file_hits->end()));
        }

        if (merged.empty())
        {
            return merged;
        }

        std::sort(merged.begin(), merged.end(), [](const SearchHit& a, const SearchHit& b) {
            return a.score.total > b.score.total;
        });
        if (static_cast<int>(merged.size()) > limit)
        {
            merged.resize(static_cast<std::size_t>(limit));
        }
        return merged;
        }
    } // namespace

    namespace
    {
        // A memory or work hit that was moved by a rename / move job carries the one moved
        // line ("moved from <old> to <new> on <date>; the text may still say <old>").
        [[nodiscard]] std::expected<void, Error> mark_moved_hits(Database& db, std::vector<SearchHit>& hits)
        {
            for (auto& hit : hits)
            {
                const bool memory = hit.result_type == "memory";
                if (!memory && hit.result_type != "work")
                {
                    continue;
                }
                auto line = moved_line_for(db, memory ? std::string_view("memory") : std::string_view(hit.work_kind),
                                           memory ? std::string_view(hit.memory_id) : std::string_view(hit.work_id));
                if (!line)
                {
                    return std::unexpected(line.error());
                }
                hit.moved = std::move(*line);
            }
            return {};
        }
    } // namespace

    std::optional<SearchScope> parse_search_scope(std::string_view scope_str)
    {
        if (scope_str == "symbols")
        {
            return SearchScope::Symbols;
        }
        if (scope_str == "memories")
        {
            return SearchScope::Memories;
        }
        if (scope_str == "files")
        {
            return SearchScope::Files;
        }
        if (scope_str == "work")
        {
            return SearchScope::Work;
        }
        if (scope_str == "all")
        {
            return SearchScope::All;
        }
        return std::nullopt;
    }

    std::expected<std::vector<SearchHit>, Error> search(
        Database& db,
        std::string_view query,
        SearchScope scope,
        int limit,
        const Embedding::Provider* provider,
        std::string_view representation,
        std::optional<std::int64_t> repo_id,
        std::optional<std::int64_t> viewer_principal_id,
        const std::optional<std::vector<std::string>>& kinds,
        bool follow_links,
        const std::optional<SearchWorkspaceFilter>& workspace_filter,
        Vector::Store* vector_store,
        std::optional<std::string>* semantic_unavailable)
    {
        auto hits = search_core_impl(db, query, scope, limit, provider, representation, repo_id, viewer_principal_id, kinds, follow_links, workspace_filter, vector_store, semantic_unavailable);
        if (!hits)
        {
            return hits;
        }
        if (auto marked = mark_moved_hits(db, *hits); !marked)
        {
            return std::unexpected(marked.error());
        }
        return hits;
    }

    std::expected<SearchPage, Error> search(
        Database& db,
        std::string_view query,
        SearchScope scope,
        PageRequest page_request,
        const Embedding::Provider* provider,
        std::string_view representation,
        std::optional<std::int64_t> repo_id,
        std::optional<std::int64_t> viewer_principal_id,
        const std::optional<std::vector<std::string>>& kinds,
        bool follow_links,
        const std::optional<SearchWorkspaceFilter>& workspace_filter,
        Vector::Store* vector_store,
        std::optional<std::string>* semantic_unavailable)
    {
        // Defensive re-clamp: the real validation lives at the boundary
        // (Pagination.hpp's resolve_page_request, called by the MCP
        // `search` tool and `GET /api/search` before this function is
        // ever reached — the same place `limit`'s own clamp already
        // lived, in ToolsSearch.cpp, not inside Storage::search). A
        // direct caller (a test, or future code) still gets a safe floor
        // here rather than an invalid offset/limit computation from e.g.
        // page=0 or a negative page_size.
        const int safe_page = std::max(page_request.page, 1);
        const int safe_page_size = std::max(page_request.page_size, 1);
        const std::size_t offset = static_cast<std::size_t>(safe_page - 1) * static_cast<std::size_t>(safe_page_size);

        // "+1": one row past this page's own boundary is enough to
        // answer `has_more` honestly without a second, differently-
        // shaped query — see SearchPage::has_more's own doc comment.
        // Every arm (and, for scope="all", their merge) already sorts by
        // score.total and truncates to exactly this `limit`, so the
        // result handed back here is never short of the true count
        // unless the true count itself is smaller.
        const std::size_t internal_limit_64 = offset + static_cast<std::size_t>(safe_page_size) + 1;
        const int internal_limit = internal_limit_64 > static_cast<std::size_t>(std::numeric_limits<int>::max())
            ? std::numeric_limits<int>::max()
            : static_cast<int>(internal_limit_64);

        auto raw =
            search_core_impl(db, query, scope, internal_limit, provider, representation, repo_id, viewer_principal_id, kinds, follow_links, workspace_filter, vector_store, semantic_unavailable);
        if (!raw)
        {
            return std::unexpected(raw.error());
        }

        SearchPage result;
        result.page = safe_page;
        result.page_size = safe_page_size;
        result.hits = slice_page(*raw, PageRequest{safe_page, safe_page_size}, result.has_more);
        if (auto marked = mark_moved_hits(db, result.hits); !marked)
        {
            return std::unexpected(marked.error());
        }
        return result;
    }

    std::expected<FileSymbolGraph, Error> file_symbol_graph(Database& db, std::int64_t file_id)
    {
        FileSymbolGraph graph;

        auto nodes = Statement::create(
            db,
            "SELECT symbol_id, COALESCE(name, ''), COALESCE(qualified_name, ''), kind, start_line, end_line "
            "FROM symbol_current WHERE file_id = ? ORDER BY start_line, end_line DESC");
        if (!nodes)
        {
            return std::unexpected(nodes.error());
        }
        if (auto r = nodes->bind(1, file_id); !r)
        {
            return std::unexpected(r.error());
        }
        std::unordered_map<std::string, std::size_t> node_index;
        while (true)
        {
            auto row = nodes->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                break;
            }
            node_index.emplace(nodes->column_text(0), graph.nodes.size());
            graph.nodes.push_back(FileSymbolNode{
                .symbol_id = nodes->column_text(0),
                .name = nodes->column_text(1),
                .qualified_name = nodes->column_text(2),
                .kind = nodes->column_text(3),
                .start_line = nodes->column_int64(4),
                .end_line = nodes->column_int64(5),
            });
        }

        // Both endpoints must be THIS file's current symbols — the JOINs
        // are the filter, so an edge to another file's symbol (or a stale
        // id nothing current owns) simply doesn't appear; v1's intra-file
        // contract by construction.
        auto edges = Statement::create(
            db,
            "SELECT ec.src_symbol_id, ec.dst_symbol_id, ec.kind, COALESCE(ec.call_count, 1) "
            "FROM edge_current ec "
            "JOIN symbol_current src ON src.symbol_id = ec.src_symbol_id AND src.file_id = ?1 "
            "JOIN symbol_current dst ON dst.symbol_id = ec.dst_symbol_id AND dst.file_id = ?1 "
            "WHERE ec.dst_symbol_id IS NOT NULL");
        if (!edges)
        {
            return std::unexpected(edges.error());
        }
        if (auto r = edges->bind(1, file_id); !r)
        {
            return std::unexpected(r.error());
        }
        while (true)
        {
            auto row = edges->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                break;
            }
            FileSymbolEdge edge{
                .src_symbol_id = edges->column_text(0),
                .dst_symbol_id = edges->column_text(1),
                .kind = edges->column_text(2),
                .weight = edges->column_int64(3),
            };
            if (auto src = node_index.find(edge.src_symbol_id); src != node_index.end())
            {
                ++graph.nodes[src->second].out_degree;
            }
            if (auto dst = node_index.find(edge.dst_symbol_id); dst != node_index.end())
            {
                ++graph.nodes[dst->second].in_degree;
            }
            graph.edges.push_back(std::move(edge));
        }
        return graph;
    }
} // namespace kaarne::Storage
