// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Mcp/Tools/ToolsSearch.hpp"
#include "kaarne/Brand.hpp"

#include "kaarne/Json.hpp"
#include "kaarne/Mcp/ToolDeps.hpp"
#include "kaarne/Mcp/Tools/RepoTarget.hpp"
#include "kaarne/Mcp/Tools/ToolHelpers.hpp"
#include "kaarne/Mcp/Tools/ToolsMemory.hpp" // default_scope_for_call
#include "kaarne/Orchestrator/Worktree.hpp" // run_git_bounded for the trail's one git call
#include "kaarne/Storage/RemoteVectorStore.hpp"
#include "kaarne/Storage/RepoStore.hpp" // list_repos for the repo-scope disclosure
#include "kaarne/Storage/Search.hpp"
#include "kaarne/Storage/Statement.hpp"
#include "kaarne/Storage/Staleness.hpp"
#include "kaarne/Storage/SymbolStore.hpp"
#include "kaarne/Storage/WorkspaceStore.hpp" // repo_workspace_id, file_visible_repo_ids
#include "kaarne/Storage/WorkStore.hpp" // resolve_work_id(_prefix) for graph(trail="caused", workId)
#include "kaarne/TextUtils.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>

namespace kaarne::Mcp::Tools
{
    namespace
    {
        // per-hit body cap for `search` (bytes).
        inline constexpr std::size_t kSearchHitBodyCapBytes = 2048;

        // The per-request memo over
        // Storage::path_is_stale, so hits sharing a file cost one stat,
        // not one per hit. A storage error deliberately degrades to
        // "unknown" (no annotation) rather than failing the whole search:
        // staleness marking is an honesty add-on, never the reason a
        // query dies.
        class StaleAnnotator
        {
        public:
            explicit StaleAnnotator(Storage::Database& db) : db_(db) {}

            // true = mark the hit stale; anything else (fresh, unknown,
            // error) = no mark. The flag is only ever ADDED, matching the
            // doc's own sketch (`"stale": true` on mismatch) — a fresh
            // hit carries no noise.
            [[nodiscard]] bool is_stale(const std::string& path, const std::string& repo_root)
            {
                const std::string key = repo_root + "\n" + path;
                if (auto found = cache_.find(key); found != cache_.end())
                {
                    return found->second;
                }
                auto verdict = Storage::path_is_stale(db_, path, repo_root);
                const bool stale = verdict.has_value() && verdict->has_value() && **verdict;
                cache_.emplace(key, stale);
                return stale;
            }

        private:
            Storage::Database& db_;
            std::unordered_map<std::string, bool> cache_;
        };

        // The same per-request memo shape over
        // Storage::path_is_partial (file_state.analysis_mode =
        // 'declarations'). A storage error degrades to "not partial":
        // the marker is an honesty add-on, never the reason a search dies.
        class PartialAnnotator
        {
        public:
            explicit PartialAnnotator(Storage::Database& db) : db_(db) {}

            [[nodiscard]] bool is_partial(const std::string& path, const std::string& repo_root)
            {
                const std::string key = repo_root + "\n" + path;
                if (auto found = cache_.find(key); found != cache_.end())
                {
                    return found->second;
                }
                auto verdict = Storage::path_is_partial(db_, path, repo_root);
                const bool partial = verdict.has_value() && *verdict;
                cache_.emplace(key, partial);
                return partial;
            }

        private:
            Storage::Database& db_;
            std::unordered_map<std::string, bool> cache_;
        };

        std::expected<nlohmann::json, Error> handle_search_tool(ToolDeps& deps, const nlohmann::json& arguments, const CallContext& context)
        {
            auto query = invalid_params(require_field<std::string>(arguments, "query"), "search requires a string `query` argument");
            if (!query)
            {
                return std::unexpected(std::move(query).error());
            }

            // require_field only supports string/bool/int/vector<string>/
            // json today (see Json.hpp) — `limit` is read as a bare int
            // off the raw JSON here rather than adding a case for the one
            // call site that wants a lenient (not error-on-wrong-type)
            // fallback; that leniency is deliberate and not something the
            // new extractors should override.
            //
            // Clamped, not rejected:
            // `hits.resize(static_cast<std::size_t>(limit))` in Search.cpp
            // turns a negative limit into a resize to roughly SIZE_MAX --
            // std::length_error, uncaught in run()'s stdio loop, kills the
            // whole server from one message (HTTP only survived because
            // httplib catches and 500s). [1, 200] matches the existing
            // "default 20" leniency instead of making every caller's typo
            // an InvalidParams round trip.
            int limit = 20;
            if (arguments.contains("limit") && arguments.at("limit").is_number_integer())
            {
                limit = std::clamp(arguments.at("limit").get<int>(), 1, 200);
            }

            // `page`/`pageSize` opt a caller into
            // Storage::search's paginated overload instead of the plain
            // `limit`-only one — boundary validation happens here via
            // Pagination.hpp's resolve_page_request (default pageSize 25,
            // capped at 100), the same place `limit` above is already
            // clamped, rather than trusting either value into
            // Storage::search unchecked. Neither field is required: a
            // caller that only ever wants "top N, no page controls" can
            // keep using bare `limit` exactly as before — `page`/
            // `pageSize` given at all (either one) is what switches this
            // handler onto the paginated code path below.
            const bool wants_pagination = arguments.contains("page") || arguments.contains("pageSize");
            std::optional<int> page_arg;
            if (arguments.contains("page") && arguments.at("page").is_number_integer())
            {
                page_arg = arguments.at("page").get<int>();
            }
            std::optional<int> page_size_arg;
            if (arguments.contains("pageSize") && arguments.at("pageSize").is_number_integer())
            {
                page_size_arg = arguments.at("pageSize").get<int>();
            }
            const Storage::PageRequest page_request = Storage::resolve_page_request(page_arg, page_size_arg);

            // Each hit's `body` is capped at
            // kSearchHitBodyCapBytes unless `full=true` (a memory/work/file
            // hit body can be many KB; a lead's 15 searches averaged 19.8 KB
            // per hit list). A capped hit carries `truncated:true` and
            // `bodyChars` (the original body's byte length); hit metadata
            // and score are unchanged.
            bool full_bodies = false;
            if (arguments.contains("full") && arguments.at("full").is_boolean())
            {
                full_bodies = arguments.at("full").get<bool>();
            }

            // omitted scope now defaults to All (the auto
            // ladder — symbols+memories first, file content only as a
            // last-rung fallback when NEITHER finds anything, see
            // Storage::search's own comment on that fallback) instead of
            // the old literal Symbols-only default, so a plain query
            // without an explicit `scope` argument can still reach
            // CMakeLists.txt/config-file content when nothing else
            // answers it — the entire point of the coverage leg. An
            // explicit `scope: "symbols"` still opts fully out of both the
            // memory merge and the fallback.
            Storage::SearchScope scope = Storage::SearchScope::All;
            if (arguments.contains("scope") && arguments.at("scope").is_string())
            {
                const auto scope_str = arguments.at("scope").get<std::string>();
                if (auto parsed = Storage::parse_search_scope(scope_str))
                {
                    scope = *parsed;
                }
                else
                {
                    return std::unexpected(Error{
                        .code = ErrorCode::InvalidParams,
                        .message = "search: unsupported `scope`: " + scope_str + " (expected \"symbols\", \"memories\", \"files\", \"work\", or \"all\")",
                    });
                }
            }

            // Optional, additive scoping. `repo` not given at all:
            // unscoped — exactly today's original behavior, deliberately
            // preserved even over HTTP (that only requires
            // the cwd DEFAULT to die, not that every read becomes
            // mandatorily scoped — "a memory isn't necessarily about one
            // project" is the same reasoning Search.hpp's own repo_id
            // comment gives). `repo` given but never indexed: an empty
            // result, not an error — same "absence is a normal answer"
            // convention find_repo_id itself documents, not a caller
            // mistake worth failing the whole call over. `repo` given,
            // found, but over HTTP not assigned to a workspace the caller
            // belongs to: Forbidden — this is the mandatory,
            // principal-derived half step 7 adds on top of step 6's
            // query-layer scoping.
            std::optional<std::int64_t> repo_id;
            if (arguments.contains("repo") && arguments.at("repo").is_string())
            {
                const auto repo_arg = arguments.at("repo").get<std::string>();
                if (!repo_arg.empty())
                {
                    // A name, read through the one resolver -- an old
                    // name of a renamed or moved repo answers to its row (authorized on the row's seed).
                    auto found = find_named_repo(deps.db, repo_arg, context, Storage::Role::Viewer);
                    if (!found)
                    {
                        return std::unexpected(std::move(found).error());
                    }
                    if (!*found)
                    {
                        return tool_result(
                            "0 hit(s) — \"" + repo_arg + "\" has never been indexed", nlohmann::json{{"hits", nlohmann::json::array()}});
                    }
                    repo_id = (*found)->repo_id;
                }
            }

            // nullopt (not given at all) keeps
            // Storage::search's own default (kind='session' excluded);
            // given, an explicit allow-list, even an empty one (matches
            // nothing — an unusual request, honored literally rather than
            // silently reinterpreted as "no filter"). Only meaningful for
            // scope="memories"/"all"; harmlessly ignored otherwise.
            std::optional<std::vector<std::string>> kinds;
            if (arguments.contains("kinds") && arguments.at("kinds").is_array())
            {
                std::vector<std::string> parsed_kinds;
                for (const auto& kind_json : arguments.at("kinds"))
                {
                    if (kind_json.is_string())
                    {
                        parsed_kinds.push_back(kind_json.get<std::string>());
                    }
                }
                kinds = std::move(parsed_kinds);
            }

            // The named per-query opt-out from
            // the default workspace_link read-expansion (the OTHER named
            // opt-out, scoping to an explicit `repo`, already works above
            // with no code of its own: it bypasses the whole visible-repos
            // mechanism this flag only has an effect inside of). Default
            // true preserves every existing caller's behavior unchanged.
            bool follow_links = true;
            if (arguments.contains("followLinks") && arguments.at("followLinks").is_boolean())
            {
                follow_links = arguments.at("followLinks").get<bool>();
            }

            // `workspace` (a slug): that workspace's
            // repos (+ the repos of the workspaces it links to, rank-
            // discounted, unless followLinks=false) plus the no-workspace
            // tier — see Storage::SearchWorkspaceFilter. Mutually exclusive
            // with `repo` (digest's own rule); an unknown slug is 0 hits
            // (the read-tool convention `repo` follows above); over HTTP the
            // caller needs Viewer standing in it, same gate as a `repo`.
            // For the stdio operator this is the first narrowing an
            // unscoped search ever had.
            std::optional<Storage::SearchWorkspaceFilter> workspace_filter;
            std::string scope_note;
            nlohmann::json scope_json;
            std::string workspace_arg;
            if (arguments.contains("workspace") && arguments.at("workspace").is_string())
            {
                workspace_arg = arguments.at("workspace").get<std::string>();
            }
            const bool repo_given = arguments.contains("repo") && arguments.at("repo").is_string() && !arguments.at("repo").get<std::string>().empty();
            if (!workspace_arg.empty())
            {
                if (repo_given)
                {
                    return std::unexpected(Error{
                        .code = ErrorCode::InvalidParams,
                        .message = "search: `repo` already implies a workspace — pass one or the other, not both",
                    });
                }
                auto workspace_id = Storage::find_workspace_id(deps.db, workspace_arg);
                if (!workspace_id)
                {
                    return std::unexpected(make_internal_error(workspace_id.error().message));
                }
                if (!*workspace_id)
                {
                    return tool_result(
                        "0 hit(s) — no workspace \"" + workspace_arg + "\"", nlohmann::json{{"hits", nlohmann::json::array()}});
                }
                if (context.transport == CallContext::Transport::Http)
                {
                    if (!context.principal)
                    {
                        return std::unexpected(make_forbidden("search: `workspace` needs an authenticated principal over HTTP"));
                    }
                    auto role = Storage::membership_role(deps.db, **workspace_id, context.principal->principal_id);
                    if (!role)
                    {
                        return std::unexpected(make_internal_error(role.error().message));
                    }
                    if (!*role || **role < Storage::Role::Viewer)
                    {
                        return std::unexpected(make_forbidden("insufficient role in workspace \"" + workspace_arg + "\""));
                    }
                }
                workspace_filter = Storage::SearchWorkspaceFilter{.workspace_id = **workspace_id};
                scope_json = nlohmann::json{{"workspace", workspace_arg}, {"source", "argument"}, {"followLinks", follow_links}};
            }
            else if (!repo_given && context.transport == CallContext::Transport::Stdio)
            {
                // The session-derived default: an
                // unscoped stdio search narrows to the calling session's
                // last touched cwd's workspace; a cwd under no registered
                // repo searches the no-workspace tier only; no resolvable
                // session keeps the legacy everything-search.
                auto derived = default_scope_for_call(deps, context, arguments);
                if (!derived)
                {
                    return std::unexpected(std::move(derived).error());
                }
                if (derived->resolved())
                {
                    std::optional<std::int64_t> derived_workspace_id;
                    if (derived->registered)
                    {
                        auto found = Storage::find_workspace_id(deps.db, derived->workspace_slug);
                        if (!found)
                        {
                            return std::unexpected(make_internal_error(found.error().message));
                        }
                        derived_workspace_id = *found;
                    }
                    if (!derived->registered || derived_workspace_id)
                    {
                        workspace_filter = Storage::SearchWorkspaceFilter{.workspace_id = derived_workspace_id};
                        scope_json = nlohmann::json{
                            {"workspace", derived->registered ? nlohmann::json(derived->workspace_slug) : nlohmann::json(nullptr)},
                            {"source", derived->source == CwdScope::Source::Session ? "session cwd" : "cwd"},
                            {"cwd", derived->cwd},
                            {"followLinks", follow_links},
                        };
                        scope_note = "(scope: " + derived->stamp() +
                            (derived->registered ? "" : " — global rows only") +
                            "; pass `workspace` or `repo` to search elsewhere)\n";
                    }
                }
            }

            // The visibility filter — nullopt (the
            // operator) sees every memory regardless of `visibility`.
            const std::optional<std::int64_t> viewer_principal_id =
                context.principal ? std::optional<std::int64_t>(context.principal->principal_id) : std::nullopt;
            // The query is embedded HERE, with dispatch_mutex_
            // released (it is a network call — never under the lock), via
            // deps.embed_query (Server binds the bounded variant: short
            // timeout, breaker, no retry storm). A vector goes to
            // Storage::search through PrecomputedQueryProvider; a failure
            // means a lexical answer marked "semantic unavailable" — never
            // an error. scope="files" never uses a vector, so it is not
            // embedded at all.
            std::optional<PrecomputedQueryProvider> precomputed;
            std::optional<std::string> semantic_unavailable;
            // vector_store=remote. The
            // setting is read here, under the lock; the remote's candidates are
            // fetched in the unlocked block below, right after the query is
            // embedded (never under the lock: it is a network call); the search
            // then ranks through a RemoteVectorStore holding them, which sends
            // nothing. Anything short of that ranks on the main database and
            // says why.
            std::optional<Storage::RemoteVectorConfig> remote_config;
            std::string remote_unavailable;
            std::shared_ptr<const Storage::RemotePrefetch> remote_prefetch;
            if (deps.provider != nullptr && scope != Storage::SearchScope::Files)
            {
                auto remote = Storage::resolve_remote_vector_store(deps.db);
                if (remote.config)
                {
                    remote_config = std::move(remote.config);
                }
                else if (remote.requested)
                {
                    remote_unavailable = std::move(remote.reason);
                }
            }
            if (deps.provider != nullptr && scope != Storage::SearchScope::Files)
            {
                QueryEmbedResult embedded;
                {
                    UnlockForSlowIo unlocked(deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms, deps.dispatch_holder_for_caller);
                    embedded = deps.embed_query(*deps.provider, *query);
                    if (embedded.vector && remote_config)
                    {
                        const auto remote_kinds = Storage::remote_owner_kinds_for_scope(scope);
                        remote_prefetch = Storage::prefetch_remote_candidates(
                            Storage::RemoteVectorClient(*remote_config), embedded.model, "code", *embedded.vector, remote_kinds);
                    }
                }
                if (embedded.vector)
                {
                    precomputed.emplace(std::move(*embedded.vector), std::move(embedded.model));
                }
                else
                {
                    semantic_unavailable = embedded.unavailable_reason;
                }
            }
            const Embedding::Provider* search_provider = precomputed ? &*precomputed : nullptr;
            std::optional<Storage::RemoteVectorStore> remote_store;
            if (remote_prefetch)
            {
                remote_store.emplace(*remote_config, Storage::RemoteVectorOptions{.network_in_top_k = false}, remote_prefetch);
            }
            Vector::Store* search_store = remote_store ? &*remote_store : nullptr;

            // `page`/`pageSize` route through Storage::
            // search's paginated overload (one shared implementation
            // underneath both — see that overload's own doc comment);
            // the plain-`limit` path below is byte-identical to search's
            // pre-pagination behavior for every caller that never
            // touches `page`/`pageSize` at all.
            std::vector<Storage::SearchHit> hits;
            std::optional<Storage::SearchPage> page_result;
            if (wants_pagination)
            {
                auto paged = Storage::search(
                    deps.db, *query, scope, page_request, search_provider, "code", repo_id, viewer_principal_id, kinds, follow_links, workspace_filter,
                    search_store, &semantic_unavailable);
                if (!paged)
                {
                    return std::unexpected(make_internal_error(paged.error().message));
                }
                hits = paged->hits;
                page_result = std::move(*paged);
            }
            else
            {
                auto found = Storage::search(
                    deps.db, *query, scope, limit, search_provider, "code", repo_id, viewer_principal_id, kinds, follow_links, workspace_filter,
                    search_store, &semantic_unavailable);
                if (!found)
                {
                    return std::unexpected(make_internal_error(found.error().message));
                }
                hits = std::move(*found);
            }

            nlohmann::json hits_json = nlohmann::json::array();
            // true when any hit only surfaced via the zero-hit
            // OR-of-words relaxation retry, not the exact-phrase match —
            // an honest top-level signal alongside each hit's own
            // `relaxed` flag (kept per-hit too since scope="all" can mix
            // a relaxed symbol hit with an exact memory hit in one call).
            bool any_relaxed = false;
            // Whether to append the graph affordance line below
            // — gated on at least one real symbol hit existing to walk
            // from. Also gated on call edges actually working — this
            // line is the cheapest fix for "graph was never invoked
            // despite a textbook use case" precisely because it puts the
            // pointer where the model already is, so it must never point
            // at a walk that's actually broken.
            bool any_symbol_hit = false;
            bool any_stale_hit = false;
            bool any_partial_hit = false;
            StaleAnnotator stale_annotator(deps.db);
            PartialAnnotator partial_annotator(deps.db);
            std::string summary = std::to_string(hits.size()) + " hit(s) for \"" + *query + "\":\n";
            if (semantic_unavailable)
            {
                summary += "(" + *semantic_unavailable + " — answered lexically only)\n";
            }
            if (remote_store && !remote_store->fallback_reason().empty())
            {
                remote_unavailable = remote_store->fallback_reason();
            }
            if (!remote_unavailable.empty() && !semantic_unavailable)
            {
                summary += "(vector store: remote unavailable, ranked on the main database — " + remote_unavailable + ")\n";
            }
            summary += scope_note;
            for (const auto& hit : hits)
            {
                if (hit.relaxed)
                {
                    any_relaxed = true;
                }
                if (hit.result_type == "symbol")
                {
                    any_symbol_hit = true;
                }
                // Every file-backed hit (symbol and
                // file_line alike — memories have no file) is checked
                // against the disk at the moment it's about to be
                // trusted; `[STALE]` in the summary is the honest marker
                // at the exact spot the model reads the answer.
                // Only file-backed hits can be stale — memory and work
                // hits have no path on disk to compare against.
                const bool stale = (hit.result_type == "symbol" || hit.result_type == "file_line") &&
                    stale_annotator.is_stale(hit.path, hit.repo_root);
                any_stale_hit |= stale;
                const bool partial = (hit.result_type == "symbol" || hit.result_type == "file_line") &&
                    partial_annotator.is_partial(hit.path, hit.repo_root);
                any_partial_hit |= partial;
                hits_json.push_back(nlohmann::json{
                    {"resultType", hit.result_type},
                    {"symbolId", hit.symbol_id},
                    {"memoryId", hit.memory_id},
                    {"workId", hit.work_id},
                    {"workKind", hit.work_kind},
                    {"workStatus", hit.work_status},
                    {"kind", hit.kind},
                    {"name", hit.name},
                    {"qualifiedName", hit.qualified_name},
                    {"signature", hit.signature},
                    {"title", hit.title},
                    {"body", hit.body},
                    {"path", hit.path},
                    {"startLine", hit.start_line},
                    {"endLine", hit.end_line},
                    {"entityId", hit.entity_id ? nlohmann::json(*hit.entity_id) : nlohmann::json(nullptr)},
                    {"relaxed", hit.relaxed},
                    {"score", nlohmann::json{
                        {"total", hit.score.total},
                        {"bm25", hit.score.bm25 ? nlohmann::json(*hit.score.bm25) : nlohmann::json(nullptr)},
                        {"exactName", hit.score.exact_name},
                        {"qualifiedPrefix", hit.score.qualified_prefix},
                        {"semanticCosine", hit.score.semantic_cosine ? nlohmann::json(*hit.score.semantic_cosine) : nlohmann::json(nullptr)},
                        {"kindWeight", hit.score.kind_weight},
                        {"recency", hit.score.recency},
                    }},
                });
                if (stale)
                {
                    hits_json.back()["stale"] = true;
                }
                if (partial)
                {
                    hits_json.back()["partial"] = true;
                }
                // A moved memory / work row says so beside its own (unchanged) text.
                if (!hit.moved.empty())
                {
                    hits_json.back()["moved"] = hit.moved;
                }
                if (!full_bodies && hit.body.size() > kSearchHitBodyCapBytes)
                {
                    hits_json.back()["body"] = kaarne::truncate_utf8_safe(hit.body, kSearchHitBodyCapBytes);
                    hits_json.back()["truncated"] = true;
                    hits_json.back()["bodyChars"] = hit.body.size();
                }
                if (hit.result_type == "memory")
                {
                    summary += "  [memory] " + hit.title + " (" + hit.kind + ")\n";
                    if (!hit.moved.empty())
                    {
                        summary += "    (" + hit.moved + ")\n";
                    }
                }
                else if (hit.result_type == "work")
                {
                    // Status inline — a work item's state is usually WHY
                    // it was searched for ("what happened to X?").
                    summary += "  [" + hit.work_kind + "/" + hit.work_status + "] " + hit.title + "\n";
                    if (!hit.moved.empty())
                    {
                        summary += "    (" + hit.moved + ")\n";
                    }
                }
                else if (hit.result_type == "file_line")
                {
                    summary += "  " + hit.path + ":" + std::to_string(hit.start_line) + "  " + hit.signature + (stale ? "  [STALE]" : "") +
                        (partial ? "  [PARTIAL]" : "") + "\n";
                }
                else
                {
                    summary += "  " + hit.qualified_name + " (" + hit.kind + ", " + hit.path + ":" + std::to_string(hit.start_line) + ")" +
                        (stale ? "  [STALE]" : "") + (partial ? "  [PARTIAL]" : "") + "\n";
                }
            }
            if (any_relaxed)
            {
                summary += "(relaxed: some hits matched a looser OR-of-words retry, not an exact phrase — see each hit's own `relaxed` flag)\n";
            }
            if (any_stale_hit)
            {
                summary += "(STALE: marked hits' files changed on disk since they were indexed — line numbers/contents may be outdated; re-run " + mcp_tool_name("index") + " action=\"directory\")\n";
            }
            if (any_partial_hit)
            {
                summary += "(PARTIAL: marked hits come from declarations-only indexed files — signatures and locations only, no bodies, no call/inherit/import edges, file content not stored.)\n";
            }
            if (any_symbol_hit)
            {
                summary += "(walk members/callers: `" + mcp_tool_name("graph") + "` path+line)\n";
            }

            nlohmann::json payload{{"hits", hits_json}, {"relaxed", any_relaxed}};
            // Present whenever a workspace narrowing
            // applied — which one, and where it came from.
            if (!scope_json.is_null())
            {
                payload["scope"] = std::move(scope_json);
            }
            // Present whenever a provider is configured (and
            // the scope uses vectors) — absent means "no provider", the
            // unchanged shape.
            // A healthy provider can still meet a failing vector
            // store; Storage::search then answered lexically and set
            // semantic_unavailable itself, so the marker wins over "available".
            if (precomputed && !semantic_unavailable)
            {
                payload["semantic"] = nlohmann::json{{"available", true}, {"model", std::string(precomputed->model())}};
            }
            else if (semantic_unavailable)
            {
                payload["semantic"] = nlohmann::json{{"available", false}, {"reason", *semantic_unavailable}};
            }
            // Present only when vector_store=remote and the query had a vector.
            if (remote_store && remote_unavailable.empty() && !semantic_unavailable)
            {
                payload["vectorStore"] = nlohmann::json{{"backend", "remote"}, {"remoteAnswers", remote_store->remote_answers()}};
            }
            else if (!remote_unavailable.empty() && !semantic_unavailable)
            {
                payload["vectorStore"] = nlohmann::json{{"backend", "main"}, {"reason", remote_unavailable}};
            }
            if (page_result)
            {
                // `total` is deliberately absent here (see SearchPage's
                // own doc comment) — `hasMore` is the honest signal for
                // scope="all"'s cross-arm merge, and this same shape
                // applies uniformly regardless of which scope was asked
                // for, so a caller doesn't need to special-case scope to
                // read pagination metadata.
                payload["page"] = page_result->page;
                payload["pageSize"] = page_result->page_size;
                payload["hasMore"] = page_result->has_more;
                summary += "(page " + std::to_string(page_result->page) + ", " + std::to_string(page_result->page_size) +
                    "/page" + (page_result->has_more ? ", more results available" : "") + ")\n";
            }
            return tool_result(summary, payload);
        }

        // The graph tool's text summary of a trail (both directions).
        [[nodiscard]] std::string trail_summary(const Storage::ProvenanceTrail& t)
        {
            std::map<std::string, int> per_kind;
            for (const auto& node : t.nodes)
            {
                ++per_kind[node.kind];
            }
            std::string summary = t.direction + " trail for " + (t.nodes.empty() ? t.root_id : t.nodes.front().title) + ": " +
                std::to_string(t.nodes.size()) + " node(s), " + std::to_string(t.edges.size()) + " edge(s) (";
            bool first = true;
            for (const auto& [kind, count] : per_kind)
            {
                summary += (first ? "" : ", ") + std::to_string(count) + " " + kind;
                first = false;
            }
            summary += ")\n";
            for (const auto& [kind, count] : t.truncated)
            {
                if (count > 0)
                {
                    summary += "  +" + std::to_string(count) + " more " + kind + " (capped)\n";
                }
            }
            for (const auto& warning : t.warnings)
            {
                summary += "  warning: " + warning + "\n";
            }
            return summary;
        }

        // graph(trail="caused") -- the forward
        // trail from a question/task/plan (`workId`, a full id or a unique
        // >= 8-hex prefix) or a memory (`memoryId`). Git runs through the
        // same unlocked runner as trail="why"; the commit history comes from
        // the process-wide cache keyed by (checkout, HEAD sha).
        std::expected<nlohmann::json, Error> trail_caused_result(
            ToolDeps& deps, const nlohmann::json& arguments, std::optional<std::int64_t> viewer_principal_id)
        {
            const auto text_arg = [&](const char* key) -> std::optional<std::string> {
                if (arguments.contains(key) && arguments.at(key).is_string() && !arguments.at(key).get<std::string>().empty())
                {
                    return arguments.at(key).get<std::string>();
                }
                return std::nullopt;
            };
            const auto work_id = text_arg("workId");
            const auto memory_id = text_arg("memoryId");
            if (work_id.has_value() == memory_id.has_value())
            {
                return std::unexpected(Error{
                    .code = ErrorCode::InvalidParams,
                    .message = "graph trail=\"caused\" takes exactly one of `workId` (a question, task or plan id) or `memoryId`",
                });
            }
            Storage::CausedQuery query{.kind = "memory", .id = memory_id.value_or("")};
            if (work_id)
            {
                auto kind = Storage::resolve_work_id(deps.db, *work_id);
                if (!kind)
                {
                    return std::unexpected(make_internal_error(kind.error().message));
                }
                std::string id = *work_id;
                std::optional<std::string> resolved_kind = *kind;
                if (!resolved_kind)
                {
                    auto prefix = Storage::resolve_work_id_prefix(deps.db, *work_id);
                    if (!prefix)
                    {
                        return std::unexpected(make_internal_error(prefix.error().message));
                    }
                    if (!prefix->match)
                    {
                        return std::unexpected(Error{
                            .code = ErrorCode::InvalidParams,
                            .message = prefix->candidates.size() > 1
                                ? "graph trail: `" + *work_id + "` matches " + std::to_string(prefix->candidates.size()) + " work items; pass more of the id"
                                : "graph trail: no work item `" + *work_id + "`",
                        });
                    }
                    resolved_kind = prefix->match->kind;
                    id = prefix->match->id;
                }
                if (*resolved_kind != "question" && *resolved_kind != "task" && *resolved_kind != "plan")
                {
                    return std::unexpected(Error{
                        .code = ErrorCode::InvalidParams,
                        .message = "graph trail=\"caused\": `" + *work_id + "` is a " + *resolved_kind + "; start from a question, task or plan",
                    });
                }
                query = Storage::CausedQuery{.kind = *resolved_kind, .id = id};
            }
            const Storage::TrailGitRunner run_git = [&deps](const std::filesystem::path& cwd, const std::vector<std::string>& args, int timeout_ms) {
                Orchestrator::ScopedGitLogLabel label("provenance-trail");
                UnlockForSlowIo unlocked(deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms, deps.dispatch_holder_for_caller);
                return Orchestrator::run_git_bounded(cwd, args, timeout_ms);
            };
            auto trail = Storage::caused_trail(deps.db, query, viewer_principal_id, Storage::TrailCaps{}, run_git);
            if (!trail)
            {
                return std::unexpected(make_internal_error(trail.error().message));
            }
            if (!*trail)
            {
                return std::unexpected(Error{
                    .code = ErrorCode::InvalidParams,
                    .message = "graph trail: no " + query.kind + " `" + query.id + "` (unknown, an ambiguous prefix, or not visible to you)",
                });
            }
            return tool_result(trail_summary(**trail), provenance_trail_json(**trail));
        }

        // graph(trail="why"). The one git call
        // runs with the dispatch mutex released (run_git_tool's pattern,
        // ToolsGit.cpp); every DB read stays under it.
        std::expected<nlohmann::json, Error> trail_why_result(
            ToolDeps& deps, const Storage::TrailQuery& query, std::optional<std::int64_t> viewer_principal_id)
        {
            const Storage::TrailGitRunner run_git = [&deps](const std::filesystem::path& cwd, const std::vector<std::string>& args, int timeout_ms) {
                Orchestrator::ScopedGitLogLabel label("provenance-trail");
                UnlockForSlowIo unlocked(deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms, deps.dispatch_holder_for_caller);
                return Orchestrator::run_git_bounded(cwd, args, timeout_ms);
            };
            auto trail = Storage::why_trail(deps.db, query, viewer_principal_id, Storage::TrailCaps{}, run_git);
            if (!trail)
            {
                return std::unexpected(make_internal_error(trail.error().message));
            }
            if (!*trail)
            {
                return std::unexpected(Error{
                    .code = ErrorCode::InvalidParams,
                    .message = "graph trail: no symbol found (bad symbolId, no symbol at that path/line, or not visible to you)",
                });
            }
            return tool_result(trail_summary(**trail), provenance_trail_json(**trail));
        }

        // graph(trail="changes", repo, base,
        // head?) -- changed and impacted symbols since `base` (head omitted =
        // the working tree). Git runs through the per-call unlocked runner;
        // the parse runs in one unlocked slow phase that touches neither the
        // DB nor git (so the two unlocks never nest). Same JSON as
        // GET /api/provenance/changes.
        std::expected<nlohmann::json, Error> trail_changes_result(ToolDeps& deps, const nlohmann::json& arguments, const CallContext& context)
        {
            const auto text_arg = [&](const char* key) -> std::optional<std::string> {
                if (arguments.contains(key) && arguments.at(key).is_string() && !arguments.at(key).get<std::string>().empty())
                {
                    return arguments.at(key).get<std::string>();
                }
                return std::nullopt;
            };
            const auto repo_arg = text_arg("repo");
            const auto base = text_arg("base");
            const auto head = text_arg("head");
            if (!repo_arg || !base)
            {
                return std::unexpected(Error{
                    .code = ErrorCode::InvalidParams,
                    .message = "graph trail=\"changes\" takes `repo` and `base` (a ref or sha), and optionally `head` (omitted = the working tree)",
                });
            }
            // The name through the one resolver, as search's `repo`.
            auto named = find_named_repo(deps.db, *repo_arg, context, Storage::Role::Viewer);
            if (!named)
            {
                return std::unexpected(std::move(named).error());
            }
            if (!*named)
            {
                return std::unexpected(Error{.code = ErrorCode::InvalidParams, .message = "graph trail: \"" + *repo_arg + "\" has never been indexed"});
            }
            const std::int64_t named_repo_id = (*named)->repo_id;
            const std::optional<std::int64_t> viewer_principal_id =
                context.principal ? std::optional<std::int64_t>(context.principal->principal_id) : std::nullopt;
            const Storage::TrailGitRunner run_git = [&deps](const std::filesystem::path& cwd, const std::vector<std::string>& args, int timeout_ms) {
                Orchestrator::ScopedGitLogLabel label("provenance-changes");
                UnlockForSlowIo unlocked(deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms, deps.dispatch_holder_for_caller);
                return Orchestrator::run_git_bounded(cwd, args, timeout_ms);
            };
            const Storage::SlowPhaseRunner slow_phase = [&deps](const std::function<void()>& work) {
                UnlockForSlowIo unlocked(deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms, deps.dispatch_holder_for_caller);
                work();
            };
            auto changes = Storage::provenance_changes(deps.db, named_repo_id, *base, head ? std::optional<std::string_view>(*head) : std::nullopt,
                viewer_principal_id, Storage::ChangesCaps{}, run_git, slow_phase);
            if (!changes)
            {
                if (changes.error().code == Storage::kProvenanceBadRequest)
                {
                    return std::unexpected(Error{.code = ErrorCode::InvalidParams, .message = changes.error().message});
                }
                return std::unexpected(make_internal_error(changes.error().message));
            }
            if (!*changes)
            {
                return std::unexpected(Error{.code = ErrorCode::InvalidParams, .message = "graph trail: repo \"" + *repo_arg + "\" is not visible to you"});
            }
            const Storage::ProvenanceChanges& c = **changes;
            std::string summary = "changes since " + c.base_ref + (c.working_tree ? " (working tree)" : " .. " + c.head_ref) + ": +" +
                std::to_string(c.added) + " added, ~" + std::to_string(c.modified) + " modified, -" + std::to_string(c.removed) + " removed in " +
                std::to_string(c.files_total) + " file(s); " + std::to_string(c.impacted.size()) + " impacted caller(s)\n";
            // The text is a digest; structuredContent has everything. At most
            // kSummaryLines file/symbol/ref/caller lines, then a count.
            constexpr std::size_t kSummaryLines = 80;
            std::size_t lines = 0;
            std::size_t omitted = 0;
            const auto line_out = [&](const std::string& text) {
                if (lines < kSummaryLines)
                {
                    summary += text;
                    ++lines;
                }
                else
                {
                    ++omitted;
                }
            };
            for (const auto& file : c.files)
            {
                line_out("  " + file.status + " " + file.path + (file.symbols_known ? "" : " (no symbols: " + file.symbols_note + ")") + "\n");
                for (const auto& s : file.symbols)
                {
                    line_out("    " + s.status + " " + s.qualified_name + " :" + std::to_string(s.start_line) + "-" + std::to_string(s.end_line) + "\n");
                }
                for (const auto& ref : file.refs)
                {
                    line_out("    ref " + ref.kind + " " + (ref.id.empty() ? ref.token + " (unresolved)" : ref.id.substr(0, 8) + " " + ref.title) + "\n");
                }
            }
            for (const auto& caller : c.impacted)
            {
                line_out("  impacted " + caller.qualified_name + " (" + caller.path + ":" + std::to_string(caller.start_line) + ")" +
                    (caller.test ? " [test]" : "") + "\n");
            }
            if (omitted > 0)
            {
                summary += "  (+" + std::to_string(omitted) + " more lines: see structuredContent)\n";
            }
            for (const auto& warning : c.warnings)
            {
                summary += "  warning: " + warning + "\n";
            }
            return tool_result(summary, provenance_changes_json(c));
        }

        // call/inherits/imports edges are resolved within ONE repo
        // (Storage/CallResolve.cpp: resolution is repo-scoped on purpose), so an empty or short
        // calls/inherits/imports walk may be missing edges that cross a repo boundary. True when the start symbol's
        // workspace (or, for a repo assigned to none, the unassigned pool) holds more than one repo this caller can
        // see -- a repo reached through a repo_link counts. No start repo found: false, there is nothing to say.
        std::expected<bool, Error> cross_repo_edges_may_be_missing(
            ToolDeps& deps, const std::string& start_symbol_id, const std::optional<std::int64_t>& viewer_principal_id)
        {
            auto start_repo = Storage::find_symbol_repo_id(deps.db, start_symbol_id);
            if (!start_repo)
            {
                return std::unexpected(start_repo.error());
            }
            if (!*start_repo)
            {
                return false;
            }
            const std::int64_t start_repo_id = **start_repo;

            auto workspace_id = Storage::repo_workspace_id(deps.db, start_repo_id);
            if (!workspace_id)
            {
                return std::unexpected(workspace_id.error());
            }
            auto repos = Storage::list_repos(deps.db, *workspace_id);
            if (!repos)
            {
                return std::unexpected(repos.error());
            }
            std::unordered_set<std::int64_t> reachable{start_repo_id};
            if (viewer_principal_id)
            {
                auto visible = Storage::file_visible_repo_ids(deps.db, *viewer_principal_id);
                auto link_only = Storage::repo_link_repo_ids(deps.db, *viewer_principal_id);
                if (!visible || !link_only)
                {
                    return std::unexpected(!visible ? visible.error() : link_only.error());
                }
                for (const auto& repo : *repos)
                {
                    if (visible->contains(repo.repo_id))
                    {
                        reachable.insert(repo.repo_id);
                    }
                }
                reachable.insert(link_only->begin(), link_only->end());
            }
            else
            {
                for (const auto& repo : *repos)
                {
                    reachable.insert(repo.repo_id);
                }
            }
            return reachable.size() > 1;
        }

        std::expected<nlohmann::json, Error> handle_graph_tool(ToolDeps& deps, const nlohmann::json& arguments, const CallContext& context)
        {
            // trail="caused" starts from work or
            // a memory, not a symbol -- decided before the symbol checks.
            if (arguments.contains("trail") && arguments.at("trail").is_string() && arguments.at("trail").get<std::string>() == "caused")
            {
                return trail_caused_result(
                    deps, arguments, context.principal ? std::optional<std::int64_t>(context.principal->principal_id) : std::nullopt);
            }
            // trail="changes" starts from a repo and a ref.
            if (arguments.contains("trail") && arguments.at("trail").is_string() && arguments.at("trail").get<std::string>() == "changes")
            {
                return trail_changes_result(deps, arguments, context);
            }

            std::optional<std::string> symbol_id;
            if (arguments.contains("symbolId") && arguments.at("symbolId").is_string())
            {
                symbol_id = arguments.at("symbolId").get<std::string>();
            }

            std::optional<std::string> path;
            if (arguments.contains("path") && arguments.at("path").is_string())
            {
                path = arguments.at("path").get<std::string>();
            }

            std::optional<std::uint32_t> line;
            if (arguments.contains("line") && arguments.at("line").is_number_integer())
            {
                line = static_cast<std::uint32_t>(arguments.at("line").get<int>());
            }

            if (!symbol_id && (!path || !line))
            {
                return std::unexpected(Error{
                    .code = ErrorCode::InvalidParams,
                    .message = "graph requires either `symbolId`, or both `path` and `line`",
                });
            }

            // trail="why" answers "why does this
            // code exist" -- the same JSON GET /api/provenance/trail returns.
            bool trail_why = false;
            if (arguments.contains("trail") && !arguments.at("trail").is_null())
            {
                if (!arguments.at("trail").is_string() || arguments.at("trail").get<std::string>() != "why")
                {
                    return std::unexpected(Error{
                        .code = ErrorCode::InvalidParams,
                        .message = "graph: unsupported `trail` (expected \"why\", \"caused\" or \"changes\")",
                    });
                }
                trail_why = true;
            }

            Storage::GraphDirection direction = Storage::GraphDirection::Both;
            if (arguments.contains("direction") && arguments.at("direction").is_string())
            {
                const auto direction_str = arguments.at("direction").get<std::string>();
                if (direction_str == "parents")
                {
                    direction = Storage::GraphDirection::Parents;
                }
                else if (direction_str == "children")
                {
                    direction = Storage::GraphDirection::Children;
                }
                else if (direction_str != "both")
                {
                    return std::unexpected(Error{
                        .code = ErrorCode::InvalidParams,
                        .message = "graph: unsupported `direction`: " + direction_str + " (expected \"parents\", \"children\", or \"both\")",
                    });
                }
            }

            // Clamped for the same reason `limit` is
            // — not a crash here (walk_graph's `for (hop = 0; hop <=
            // depth; ...)` just never executes for a negative depth,
            // silently returning no nodes at all instead of at least the
            // start node), but an unbounded positive value still means an
            // unbounded BFS walk, and "silently returns nothing" for a
            // negative value is exactly the kind of surprising-not-
            // crashing behavior worth a regression test, as limit has.
            int depth = 1;
            if (arguments.contains("depth") && arguments.at("depth").is_number_integer())
            {
                depth = std::clamp(arguments.at("depth").get<int>(), 0, 50);
            }

            bool include_memories = false;
            if (arguments.contains("includeMemories") && arguments.at("includeMemories").is_boolean())
            {
                include_memories = arguments.at("includeMemories").get<bool>();
            }

            // default stays "contains" for byte-
            // compatibility with every caller written before this field
            // existed.
            std::string edge_kind = "contains";
            if (arguments.contains("edgeKind") && arguments.at("edgeKind").is_string())
            {
                edge_kind = arguments.at("edgeKind").get<std::string>();
                if (edge_kind != "contains" && edge_kind != "calls" && edge_kind != "inherits" && edge_kind != "imports" && edge_kind != "all")
                {
                    return std::unexpected(Error{
                        .code = ErrorCode::InvalidParams,
                        .message = "graph: unsupported `edgeKind`: " + edge_kind + " (expected \"contains\", \"calls\", \"inherits\", \"imports\", or \"all\")",
                    });
                }
            }

            // Same repo-scoping shape as search()'s own `repo` argument —
            // see that handler's comment for the full "additive, not
            // mandatory" reasoning, extended here to graph specifically.
            std::optional<std::int64_t> repo_id;
            if (arguments.contains("repo") && arguments.at("repo").is_string())
            {
                const auto repo_arg = arguments.at("repo").get<std::string>();
                if (!repo_arg.empty())
                {
                    // The name through the one resolver, as search's `repo`.
                    auto found = find_named_repo(deps.db, repo_arg, context, Storage::Role::Viewer);
                    if (!found)
                    {
                        return std::unexpected(std::move(found).error());
                    }
                    if (!*found)
                    {
                        if (trail_why)
                        {
                            return std::unexpected(
                                Error{.code = ErrorCode::InvalidParams, .message = "graph trail: \"" + repo_arg + "\" has never been indexed"});
                        }
                        return tool_result("0 node(s) — \"" + repo_arg + "\" has never been indexed", nlohmann::json{{"nodes", nlohmann::json::array()}});
                    }
                    repo_id = (*found)->repo_id;
                }
            }

            const std::optional<std::int64_t> viewer_principal_id =
                context.principal ? std::optional<std::int64_t>(context.principal->principal_id) : std::nullopt;
            if (trail_why)
            {
                return trail_why_result(
                    deps, Storage::TrailQuery{.symbol_id = symbol_id, .path = path, .line = line, .repo_id = repo_id}, viewer_principal_id);
            }
            auto nodes = Storage::walk_graph(
                deps.db,
                symbol_id ? std::optional<std::string_view>(*symbol_id) : std::nullopt,
                path ? std::optional<std::string_view>(*path) : std::nullopt,
                line,
                direction,
                depth,
                include_memories,
                viewer_principal_id,
                edge_kind,
                repo_id);
            if (!nodes)
            {
                return std::unexpected(make_internal_error(nodes.error().message));
            }

            nlohmann::json nodes_json = nlohmann::json::array();
            // graph nodes get the same per-hit staleness
            // mark as search hits — a stale duplicate row can otherwise
            // answer a graph walk with wrong lines and no call edges.
            StaleAnnotator stale_annotator(deps.db);
            PartialAnnotator partial_annotator(deps.db);
            bool any_stale_node = false;
            bool any_partial_node = false;
            std::string summary = std::to_string(nodes->size()) + " node(s):\n";
            for (const auto& node : *nodes)
            {
                nlohmann::json memories_json = nlohmann::json::array();
                for (const auto& memory : node.memories)
                {
                    memories_json.push_back(nlohmann::json{
                        {"memoryId", memory.memory_id},
                        {"kind", memory.kind},
                        {"title", memory.title},
                        {"body", memory.body},
                    });
                }

                const bool stale = stale_annotator.is_stale(node.path, "");
                any_stale_node |= stale;
                const bool partial = partial_annotator.is_partial(node.path, "");
                any_partial_node |= partial;
                nodes_json.push_back(nlohmann::json{
                    {"symbolId", node.symbol_id},
                    {"kind", node.kind},
                    {"qualifiedName", node.qualified_name},
                    {"path", node.path},
                    {"startLine", node.start_line},
                    {"endLine", node.end_line},
                    {"depth", node.depth},
                    {"memories", memories_json},
                });
                if (stale)
                {
                    nodes_json.back()["stale"] = true;
                }
                if (partial)
                {
                    nodes_json.back()["partial"] = true;
                }
                summary += "  [" + std::to_string(node.depth) + "] " + node.qualified_name + " (" + node.kind + ")" + (stale ? "  [STALE]" : "") +
                    (partial ? "  [PARTIAL]" : "") + "\n";
            }
            if (any_stale_node)
            {
                summary += "(STALE: marked nodes' files changed on disk since they were indexed — line numbers/edges may be outdated; re-run " + mcp_tool_name("index") + " action=\"directory\")\n";
            }
            if (any_partial_node)
            {
                summary += "(PARTIAL: marked nodes come from declarations-only indexed files — call/inherit/import edges are not indexed for partial files, so an empty walk from them is expected, not 'no callers'.)\n";
            }

            nlohmann::json result_json{{"nodes", nodes_json}};
            // Never for the "contains" walk (containment stays inside one file, hence one repo).
            if (edge_kind != "contains" && !nodes->empty())
            {
                auto may_be_missing = cross_repo_edges_may_be_missing(deps, nodes->front().symbol_id, viewer_principal_id);
                if (!may_be_missing)
                {
                    return std::unexpected(make_internal_error(may_be_missing.error().message));
                }
                if (*may_be_missing)
                {
                    result_json["crossRepoEdgesMayBeMissing"] = true;
                    summary +=
                        "(REPO-SCOPED: call/inherit/import edges are resolved within one repo only and this workspace has more than one "
                        "repo, so edges across repos are not resolved: callers or callees in another repo are not listed. An empty or "
                        "short result is not proof of no callers.)\n";
                }
            }

            return tool_result(summary, std::move(result_json));
        }
    } // namespace

    nlohmann::json provenance_trail_json(const Storage::ProvenanceTrail& trail)
    {
        const auto opt = [](const std::optional<std::string>& value) { return value ? nlohmann::json(*value) : nlohmann::json(nullptr); };
        nlohmann::json nodes = nlohmann::json::array();
        for (const auto& node : trail.nodes)
        {
            nodes.push_back(nlohmann::json{{"id", node.id}, {"kind", node.kind}, {"title", node.title}, {"subtitle", node.subtitle},
                {"status", opt(node.status)}, {"href", opt(node.href)}, {"stale", node.stale}});
        }
        nlohmann::json edges = nlohmann::json::array();
        for (const auto& edge : trail.edges)
        {
            edges.push_back(nlohmann::json{{"src", edge.src}, {"dst", edge.dst}, {"kind", edge.kind}, {"basis", edge.basis}, {"source", edge.source}});
        }
        nlohmann::json truncated = nlohmann::json::object();
        for (const auto& [kind, count] : trail.truncated)
        {
            truncated[kind] = count;
        }
        return nlohmann::json{
            {"root", nlohmann::json{{"kind", trail.root_kind}, {"id", trail.root_id}}},
            {"direction", trail.direction},
            {"nodes", std::move(nodes)},
            {"edges", std::move(edges)},
            {"truncated", std::move(truncated)},
            {"warnings", trail.warnings},
        };
    }

    nlohmann::json provenance_changes_json(const Storage::ProvenanceChanges& changes)
    {
        const auto text_or_null = [](const std::string& value) { return value.empty() ? nlohmann::json(nullptr) : nlohmann::json(value); };
        nlohmann::json files = nlohmann::json::array();
        for (const auto& file : changes.files)
        {
            nlohmann::json symbols = nlohmann::json::array();
            for (const auto& s : file.symbols)
            {
                nlohmann::json j{{"name", s.name}, {"qualifiedName", s.qualified_name}, {"kind", s.kind}, {"status", s.status},
                    {"startLine", s.start_line}, {"endLine", s.end_line}, {"linesAdded", s.lines_added}, {"linesRemoved", s.lines_removed},
                    {"symbolId", s.symbol_id ? nlohmann::json(*s.symbol_id) : nlohmann::json(nullptr)}};
                if (s.base_lines)
                {
                    j["baseStartLine"] = s.base_lines->first;
                    j["baseEndLine"] = s.base_lines->second;
                }
                symbols.push_back(std::move(j));
            }
            nlohmann::json refs = nlohmann::json::array();
            for (const auto& ref : file.refs)
            {
                refs.push_back(nlohmann::json{{"kind", ref.kind}, {"id", text_or_null(ref.id)}, {"token", ref.token}, {"title", text_or_null(ref.title)},
                    {"sha", ref.sha}, {"date", ref.date}});
            }
            files.push_back(nlohmann::json{{"path", file.path}, {"status", file.status}, {"symbolsKnown", file.symbols_known},
                {"symbolsNote", text_or_null(file.symbols_note)}, {"parseError", file.parse_error}, {"indexed", file.indexed}, {"stale", file.stale},
                {"commits", file.commits}, {"refs", std::move(refs)}, {"symbols", std::move(symbols)}});
        }
        nlohmann::json impacted = nlohmann::json::array();
        for (const auto& caller : changes.impacted)
        {
            impacted.push_back(nlohmann::json{{"symbolId", caller.symbol_id}, {"name", caller.name}, {"qualifiedName", caller.qualified_name},
                {"kind", caller.kind}, {"path", caller.path}, {"startLine", caller.start_line}, {"endLine", caller.end_line}, {"test", caller.test},
                {"stale", caller.stale}, {"calls", caller.calls}});
        }
        nlohmann::json truncated = nlohmann::json::object();
        for (const auto& [kind, count] : changes.truncated)
        {
            truncated[kind] = count;
        }
        return nlohmann::json{
            {"repoId", changes.repo_id},
            {"base", nlohmann::json{{"ref", changes.base_ref}, {"sha", text_or_null(changes.base_sha)}}},
            {"head", nlohmann::json{{"ref", text_or_null(changes.head_ref)}, {"sha", text_or_null(changes.head_sha)}, {"workingTree", changes.working_tree}}},
            {"counts", nlohmann::json{{"added", changes.added}, {"modified", changes.modified}, {"removed", changes.removed}, {"files", changes.files_total},
                           {"impacted", static_cast<std::int64_t>(changes.impacted.size())}}},
            {"files", std::move(files)},
            {"impacted", std::move(impacted)},
            {"truncated", std::move(truncated)},
            {"warnings", changes.warnings},
            {"computedMs", changes.computed_ms},
        };
    }

    void register_search_tools(std::vector<Server::Tool>& tools)
    {
        tools.push_back(Server::Tool{
            .name = "search",
            .description = "Searches indexed symbols by lexical match (FTS5) and exact name/qualified-name match, ranked by a score breakdown (bm25, exactName, qualifiedPrefix, semanticCosine, kindWeight, recency). semanticCosine is always null until an embedding provider is configured. entityId is shared by a C++ declaration and its definition once index_directory has paired them (null when there's no counterpart, or the pairing is ambiguous — e.g. an overloaded function). `repo` optionally scopes results to one previously-indexed repo (matched against the same root path `index`/`index_directory` used) — memories with no repo of their own still appear regardless, since a memory isn't necessarily about one project. Omitted `repo` AND `workspace`: over HTTP the caller's visible repos (unchanged); on stdio, when the calling session's last touched cwd is known (session touch), the search narrows to that cwd's workspace exactly as if `workspace` had been passed, or to the no-workspace (global) tier when that cwd is under no registered repo — the summary's `(scope: ...)` line and the payload's `scope` say so; with no known session cwd it searches everything, as before. `workspace` (a slug, mutually exclusive with `repo`): that workspace's repos plus repos assigned to no workspace, memories of that workspace or of none, that workspace's work rows; with `followLinks` (default true) the workspaces it links to join, ranked below its own hits. Unknown slug = 0 hits; over HTTP it needs Viewer standing in the workspace. `kinds` (memory scopes only): an array of memory kinds to allow through — omitted, kind=\"session\" is excluded by default (session-boundary records are log-shaped and recency-queried, not what an ordinary search wants mixed in; use the `digest` tool for those). Pass `[\"session\"]` explicitly to include them. `scope`: omitted or \"all\" merges symbols+memories, then falls back to `scope:\"files\"` (raw line-text hits, resultType \"file_line\", from files with no symbol grammar — CMakeLists.txt, *.cpp.in, markdown, JSON) only when that merge finds nothing at all — every hit surfaced through that fallback, or through 1c's own zero-hit query-relaxation retry, carries `relaxed:true` so you know matching was looser than an exact hit. `scope:\"symbols\"`/`\"memories\"`/`\"files\"`/`\"work\"` each opt out of the other scopes and the fallback entirely. `scope:\"work\"` searches plans and tasks (resultType \"work\": workId, workKind plan|task, workStatus, title, body) — superseded plans never surface (their successor should), and \"all\"'s merge includes work hits too. Per-hit freshness: a file-backed hit whose file changed on disk (or vanished) since it was indexed carries `stale: true` and a [STALE] marker in the summary — trust it accordingly and re-index; no flag means the file still matches the index (or freshness is honestly unknown for rows indexed without stat data). A hit whose file was indexed as `partial` (declarations only, e.g. a vendored sub-repo) carries `partial: true` and a [PARTIAL] marker: its signature and location are real, but it has no body text, no call/inherit/import edges and no embedding, and its file content is not stored. `page`/`pageSize`: given either, the response gains numbered-page metadata (`page`, `pageSize`, `hasMore` — 1-based page, LIMIT/OFFSET pages, not a cursor) and `hits` becomes exactly that page's slice instead of a flat top-`limit` list; omit both to keep the original plain-`limit` behavior unchanged. `pageSize` defaults to 25 and is capped at 100; `page` defaults to 1. `hasMore` (not an exact `total`) is the honest signal here since scope=\"all\" merges several independently-ranked arms with no single cheap COUNT. `full` (default false): each hit's `body` is capped at ~2 KB by default — a capped hit carries `truncated:true` and `bodyChars` (the original body's byte length) while every other hit field and the score are unchanged; pass `full:true` for whole bodies (or fetch one item by id with `memory`/`work get` instead).",
            .input_schema = nlohmann::json{
                {"type", "object"},
                {"properties", nlohmann::json{
                    {"query", nlohmann::json{{"type", "string"}}},
                    {"scope", nlohmann::json{{"type", "string"}, {"enum", nlohmann::json::array({"symbols", "memories", "files", "work", "all"})}}},
                    {"limit", nlohmann::json{{"type", "integer"}}},
                    {"page", nlohmann::json{{"type", "integer"}, {"description", "1-based page number; given (with/without pageSize), switches the response to paginated mode."}}},
                    {"pageSize", nlohmann::json{{"type", "integer"}, {"description", "Results per page, default 25, max 100."}}},
                    {"repo", nlohmann::json{{"type", "string"}}},
                    {"workspace", nlohmann::json{{"type", "string"}, {"description", "A workspace slug: search only its repos (+ linked workspaces' when followLinks), memories of it or of no workspace, and its work rows. Mutually exclusive with `repo`."}}},
                    {"kinds", nlohmann::json{{"type", "array"}, {"items", nlohmann::json{{"type", "string"}}}}},
                    {"full", nlohmann::json{{"type", "boolean"}, {"description", "Default false: each hit's `body` is capped at ~2 KB (`truncated:true` + `bodyChars` mark a capped hit). Pass true for whole bodies."}}},
                    {"followLinks", nlohmann::json{{"type", "boolean"}, {"description", "Default true: an unscoped search default-expands into every workspace this caller's own workspace links to (read-only, ranked below own-workspace hits) — and a `workspace`-scoped (or session-cwd-scoped) one into every workspace THAT workspace links to. Pass false to see only this workspace's own repos, same as if no link existed. No effect when `repo` is given — an explicit repo already bypasses the whole visible-repos mechanism this controls."}}},
                }},
                {"required", nlohmann::json::array({"query"})},
            },
            .handler = handle_search_tool,
            .min_role = Storage::Role::Viewer,
        });

        tools.push_back(Server::Tool{
            .name = "graph",
            .description = "Walks the stored graph from a symbol (given directly by symbolId, or resolved from path+line — the tightest symbol containing that line), one edge kind at a time (edgeKind, default \"contains\" for a namespace/class to its members; \"all\" walks every kind at once). \"calls\" walks function/method call references — direction \"parents\" means callers (who calls this), \"children\" means callees (what this calls); a call edge is honestly incomplete by construction (see the parse tool's own limitations): virtual dispatch, function pointers, and ambiguous overloads never resolve, no fabricated pick. Call, inherits and imports edges are also REPO-SCOPED: they are resolved within one repo only, so an edge from one repo into another repo of the same workspace is never stored and never returned. When edgeKind is not \"contains\" and the start symbol's workspace has more than one visible repo, the result carries crossRepoEdgesMayBeMissing:true and the summary a line starting \"(REPO-SCOPED\": an empty or short calls/inherits/imports/all walk then does not prove there are no callers. \"inherits\" walks base-class references the same way (C++ and Java — direction \"children\" means base classes/interfaces (what this type extends/implements), \"parents\" means derived/implementing types (what extends/implements this)); same conservative resolution, same no-fabricated-pick rule. \"imports\" walks Java import references the same way (\"children\" means what this type imports, \"parents\" means what imports this type) — package-qualified exact match only, no unscoped bare-name fallback, so it never guesses across same-named classes in different packages; a wildcard import (`import com.foo.*;`) never resolves, by design. File-level 'includes' relationships (#include) aren't reachable through this tool at all — they're file-to-file, not symbol-to-symbol, and live behind /api/graph instead. `repo` optionally scopes the walk to one previously-indexed repo, same convention as search()'s own `repo` argument; omitted, the walk still only reaches symbols the caller's principal can see (unchanged for the operator/stdio). Per-hit freshness: a file-backed hit whose file changed on disk (or vanished) since it was indexed carries `stale: true` and a [STALE] marker in the summary — trust it accordingly and re-index; no flag means the file still matches the index (or freshness is honestly unknown for rows indexed without stat data). A node whose file was indexed as `partial` (declarations only) carries `partial: true` and a [PARTIAL] marker: it has no call/inherit/import edges, so an empty calls/inherits/imports walk from it is expected, not 'no callers'.",
            .input_schema = nlohmann::json{
                {"type", "object"},
                {"properties", nlohmann::json{
                    {"symbolId", nlohmann::json{{"type", "string"}}},
                    {"path", nlohmann::json{{"type", "string"}}},
                    {"line", nlohmann::json{{"type", "integer"}}},
                    {"direction", nlohmann::json{{"type", "string"}, {"enum", nlohmann::json::array({"parents", "children", "both"})}}},
                    {"depth", nlohmann::json{{"type", "integer"}}},
                    {"includeMemories", nlohmann::json{{"type", "boolean"}}},
                    {"edgeKind", nlohmann::json{{"type", "string"}, {"enum", nlohmann::json::array({"contains", "calls", "inherits", "imports", "all"})}}},
                    {"repo", nlohmann::json{{"type", "string"}}},
                    {"workId", nlohmann::json{{"type", "string"}, {"description", "trail=\"caused\": the question, task or plan to start from (full id or a unique 8+ hex prefix)."}}},
                    {"memoryId", nlohmann::json{{"type", "string"}, {"description", "trail=\"caused\": the ruling/decision memory to start from (full id or a unique 8+ hex prefix)."}}},
                    {"base", nlohmann::json{{"type", "string"}, {"description", "trail=\"changes\": the ref or sha to compare from (e.g. \"a35636d~1\", \"HEAD~5\")."}}},
                    {"head", nlohmann::json{{"type", "string"}, {"description", "trail=\"changes\": the ref or sha to compare to; omitted = the checkout's working tree."}}},
                    {"trail", nlohmann::json{{"type", "string"}, {"enum", nlohmann::json::array({"why", "caused", "changes"})},
                                  {"description", "\"why\": instead of a walk, the provenance trail of the symbol (same symbolId | path+line, optional repo): the commits that wrote its lines (git log -L), the tasks/plans those commits cite, each plan's questions and their rulings, the sessions that ran the tasks, gate/build results at those commits, and one hop of callers. Every edge carries basis stored|derived|heuristic and its source; caps report `truncated` counts; no local checkout or no git gives the stored part plus a warning. Same JSON as GET /api/provenance/trail. \"caused\": the forward trail \"what did this decision cause\", from `workId` (question/task/plan) or `memoryId` (ruling) instead of a symbol: the question's rulings and plan, the tasks it motivated (edge motivated_by: stored when the task links it, derived when the task names its id, else derived \"same plan\"), their sessions (spawned/closed_by), the commits citing those tasks or the plan, the files they touched, the symbols now in those files the commits' hunks overlap, gate/build results on the commits and the plan's \"Plan shipped\" decision. Same JSON as GET /api/provenance/trail?question=|memory=|task=|plan=<id>. \"changes\": what changed since `base` in `repo` (to `head`, or the working tree): changed files (git diff --name-status; status added|modified|removed), per file the changed symbols (both sides parsed from the diff; status added|modified|removed, line ranges, +/- line counts, the index's symbolId when it holds one), `impacted` = callers one `calls` hop upstream of a changed symbol (from the index; `test` when the caller's file looks like a test; capped), per file the task/plan refs of the commits in base..head that touched it, counts {added, modified, removed, files, impacted}, and every limit in `warnings` (index behind the tree / stale files, a moved symbol reads as removed plus added, untracked files, caps). No diff text. Same JSON as GET /api/provenance/changes?repo=<id>&base=<ref>[&head=<ref>]."}}},
                }},
            },
            .handler = handle_graph_tool,
            .min_role = Storage::Role::Viewer,
        });
    }
} // namespace kaarne::Mcp::Tools
