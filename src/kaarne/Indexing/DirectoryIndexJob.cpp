// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Indexing/DirectoryIndexJob.hpp"

#include "kaarne/Discovery/GitDiscovery.hpp"
#include "kaarne/Hash.hpp"
#include "kaarne/Indexing/DirectoryWalk.hpp"
#include "kaarne/Indexing/IndexConfig.hpp"
#include "kaarne/Parsing/Languages.hpp"
#include "kaarne/Storage/BlobStore.hpp"
#include "kaarne/Storage/Embeddings.hpp"
#include "kaarne/Storage/PathNormalize.hpp"
#include "kaarne/Storage/RenamePath.hpp" // forget_extraction_cache, the force of force_reindex_files
#include "kaarne/Storage/Retry.hpp"
#include "kaarne/Storage/Staleness.hpp"
#include "kaarne/Storage/WorkspaceStore.hpp"
#include "kaarne/Storage/WriteQueue.hpp"
#include "kaarne/Utf8Path.hpp"

#include <nlohmann/json.hpp> // the quoted arguments of the forget call a kept row's warning names

#include <algorithm>
#include <atomic>
#include <chrono>
#include <fstream>
#include <functional>
#include <optional>
#include <sstream>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <unordered_set>

namespace kaarne::Indexing
{
    namespace
    {
        // The stored spelling of a walked file — relative to the
        // repo's local_root when one is set, the walked path as-is
        // (normalized) otherwise. Falls back to the absolute spelling if
        // the file somehow isn't under local_root (shouldn't happen — the
        // handler refuses out-of-root walks — but a wrong stored path is
        // worse than an absolute one).
        [[nodiscard]] std::string stored_path_for(const std::filesystem::path& file, const std::filesystem::path& local_root)
        {
            const std::string full = kaarne::utf8_string(file.lexically_normal());
            if (local_root.empty())
            {
                return Storage::normalize_path(full);
            }
            if (auto relative = Storage::repo_relative_path(kaarne::utf8_string(local_root), full))
            {
                return *relative;
            }
            return Storage::normalize_path(full);
        }
        // The spelling the dot rule, the denylist and the exclude globs
        // judge — `file` relative to `rules_root`, forward slashes. A file
        // outside `rules_root` (an absolute `include` elsewhere) is judged
        // by its whole normalized path, so a dot component anywhere in it
        // still refuses it.
        [[nodiscard]] std::string rules_path_for(const std::filesystem::path& file, const std::filesystem::path& rules_root)
        {
            const std::filesystem::path relative = file.lexically_normal().lexically_relative(rules_root.lexically_normal());
            if (relative.empty() || relative.begin()->native() == std::filesystem::path("..").native())
            {
                return Storage::normalize_path(kaarne::utf8_string(file.lexically_normal()));
            }
            return Storage::normalize_path(kaarne::utf8_string(relative));
        }

        // The index of the LONGEST of `prefixes` (each ending in
        // '/') that `normalized` starts with; nullopt when none does.
        [[nodiscard]] std::optional<std::size_t> innermost_prefix(const std::vector<std::string>& prefixes, const std::string& normalized)
        {
            std::optional<std::size_t> best;
            std::size_t best_length = 0;
            for (std::size_t i = 0; i < prefixes.size(); ++i)
            {
                if (prefixes[i].size() > best_length && normalized.starts_with(prefixes[i]))
                {
                    best = i;
                    best_length = prefixes[i].size();
                }
            }
            return best;
        }

        // Declarations-only indexing is defined for code grammars only
        // (Storage::index_file refuses anything else): a language with a
        // grammar that does not index bodies into FTS (markdown does).
        [[nodiscard]] bool has_declarations_grammar(std::string_view language)
        {
            const auto spec = Parsing::Languages::find_by_name(language);
            return spec.has_value() && !spec->index_body_in_fts;
        }

        // 0 = no override (use kLargeDirectoryFileCap). Test seam only.
        std::atomic<std::size_t> g_file_cap_override{0};
        std::atomic<std::size_t> g_walk_budget_override{0};
        // The unfinished-search rule's test override (0 = none, 1 = Remove, 2 = Keep).
        std::atomic<int> g_unfinished_search_rule_override{0};
    } // namespace

    std::vector<ExtensionCount> top_extensions(const std::vector<std::filesystem::path>& files, std::size_t limit)
    {
        std::unordered_map<std::string, std::size_t> counts;
        for (const auto& file : files)
        {
            std::string extension = kaarne::utf8_string(file.extension());
            counts[extension.empty() ? std::string("(none)") : std::move(extension)] += 1;
        }
        std::vector<ExtensionCount> ranked;
        ranked.reserve(counts.size());
        for (auto& [extension, count] : counts)
        {
            ranked.push_back(ExtensionCount{.extension = extension, .count = count});
        }
        std::sort(ranked.begin(), ranked.end(), [](const ExtensionCount& a, const ExtensionCount& b) {
            return a.count != b.count ? a.count > b.count : a.extension < b.extension;
        });
        if (ranked.size() > limit)
        {
            ranked.resize(limit);
        }
        return ranked;
    }

    std::size_t large_directory_file_cap()
    {
        const std::size_t override_value = g_file_cap_override.load();
        return override_value != 0 ? override_value : kLargeDirectoryFileCap;
    }

    void set_large_directory_file_cap_for_test(std::optional<std::size_t> cap)
    {
        g_file_cap_override.store(cap.value_or(0));
    }

    std::size_t effective_walk_budget(std::size_t configured)
    {
        const std::size_t override_value = g_walk_budget_override.load();
        return override_value != 0 ? override_value : configured;
    }

    void set_walk_budget_for_test(std::optional<std::size_t> budget)
    {
        g_walk_budget_override.store(budget.value_or(0));
    }

    UnfinishedSearchRule unfinished_search_rule()
    {
        switch (g_unfinished_search_rule_override.load())
        {
            case 1: return UnfinishedSearchRule::Remove;
            case 2: return UnfinishedSearchRule::Keep;
            default: return kUnfinishedSearchRule;
        }
    }

    void set_unfinished_search_rule_for_test(std::optional<UnfinishedSearchRule> rule)
    {
        g_unfinished_search_rule_override.store(!rule ? 0 : *rule == UnfinishedSearchRule::Remove ? 1 : 2);
    }

    // ---- RECONCILE: move candidates -- see DirectoryIndexJob.hpp ------------------------------

    namespace
    {
        [[nodiscard]] std::string ascii_lower(std::string text)
        {
            for (auto& c : text)
            {
                if (c >= 'A' && c <= 'Z')
                {
                    c = static_cast<char>(c - 'A' + 'a');
                }
            }
            return text;
        }

        // Without a local root (absolute stored paths, the kaarne-index CLI) the folder an extra walk searches
        // is the deepest one that holds every tracked row; empty when that is a drive or filesystem root, or when a
        // row is not absolute (nothing to walk: the search is incomplete).
        [[nodiscard]] std::filesystem::path common_folder(const std::vector<Storage::MoveEvidenceRow>& rows)
        {
            std::optional<std::vector<std::string>> common;
            for (const auto& row : rows)
            {
                const std::string normalized = Storage::normalize_path(row.path);
                if (!kaarne::path_from_utf8(normalized).is_absolute())
                {
                    return {};
                }
                std::vector<std::string> parts;
                std::size_t start = 0;
                for (std::size_t slash = normalized.find('/'); slash != std::string::npos; slash = normalized.find('/', start))
                {
                    parts.push_back(normalized.substr(start, slash - start));
                    start = slash + 1;
                }
                // `parts` holds the folders only: the text after the last '/' is the file name.
                if (!common)
                {
                    common = std::move(parts);
                    continue;
                }
                std::size_t same = 0;
                while (same < common->size() && same < parts.size() && (*common)[same] == parts[same])
                {
                    ++same;
                }
                common->resize(same);
            }
            if (!common || common->size() < 2) // "D:" or "" alone: a drive or filesystem root
            {
                return {};
            }
            std::string joined;
            for (std::size_t i = 0; i < common->size(); ++i)
            {
                joined += (i == 0 ? "" : "/") + (*common)[i];
            }
            return kaarne::path_from_utf8(joined);
        }

        // Rule (B), then (A) over the run's own walk (`use_walked`, already through the index rules), then -- with
        // `use_disk`, only while a row has no candidate yet -- (A) over a walk of the search root. See the header.
        [[nodiscard]] MoveCandidateScan find_move_candidates(const MoveCandidateQuery& query, bool use_walked, bool use_disk,
                                                             std::size_t entry_budget, std::size_t hash_byte_budget)
        {
            MoveCandidateScan scan;
            if (query.gone.empty())
            {
                return scan;
            }
            std::vector<std::optional<MoveCandidate>> found(query.gone.size());
            // A scan that stops keeps the candidates it HAS found -- a row with one is
            // decided (it looks moved); complete = false says that every other row of `gone` is undecided.
            const auto incomplete = [&scan, &found](std::string reason) {
                scan.complete = false;
                scan.incomplete_reason = std::move(reason);
                for (auto& slot : found)
                {
                    if (slot)
                    {
                        scan.candidates.push_back(std::move(*slot));
                    }
                }
                return scan;
            };
            const std::string local_root_text = kaarne::utf8_string(query.local_root);
            const std::filesystem::path search_root = query.local_root.empty() ? query.search_root : query.local_root;

            // What the rows look like: their file names, their indexed content and its length, their stamps.
            std::unordered_map<std::int64_t, const Storage::MoveEvidenceRow*> evidence_of;
            std::unordered_map<std::string, const Storage::MoveEvidenceRow*> evidence_at;
            for (const auto& row : query.tracked)
            {
                evidence_of[row.file_id] = &row;
                evidence_at[row.path] = &row;
            }
            std::unordered_map<std::string, std::vector<std::size_t>> by_name;
            std::unordered_map<std::string, std::vector<std::size_t>> by_hash;
            std::unordered_set<std::int64_t> sizes; // indexed byte lengths: only a file of one of these sizes is read
            std::vector<std::string> blob_of(query.gone.size());
            for (std::size_t i = 0; i < query.gone.size(); ++i)
            {
                const auto as_path = kaarne::path_from_utf8(query.gone[i].path);
                by_name[ascii_lower(kaarne::utf8_string(as_path.filename()))].push_back(i);
                if (const auto blob = query.indexed_blobs.find(query.gone[i].path); blob != query.indexed_blobs.end())
                {
                    blob_of[i] = blob->second;
                }
                const auto evidence = evidence_at.find(query.gone[i].path);
                if (blob_of[i].empty() && evidence != evidence_at.end())
                {
                    blob_of[i] = evidence->second->blob_id;
                }
                if (!blob_of[i].empty())
                {
                    by_hash[blob_of[i]].push_back(i);
                    if (evidence != evidence_at.end() && evidence->second->byte_len)
                    {
                        sizes.insert(*evidence->second->byte_len);
                    }
                    else
                    {
                        sizes.insert(-1); // length unknown: every file is read, within the byte budget (see below)
                    }
                }
            }

            // `more` counts distinct places, not offers -- the number of places minus the one named ("and 2
            // more" for exactly two places). A place is offered to a row more than once only within ONE visit of that
            // place: once for its content and once for its name, or twice from rule B's row list. Rule B visits each
            // tracked row once; rule A each file once (`seen`) and never a tracked row's own file (tracked_paths, every
            // tracked row by MoveCandidateQuery's contract). So each row keeps the number of the last visit that offered
            // to it: O(rows) memory and one compare per offer (a per-row set of places would be O(rows x
            // places)).
            std::vector<std::size_t> offered_in_visit(query.gone.size(), 0);
            std::size_t visit = 0; // the place being visited; 0 = none yet
            const auto offer = [&](std::size_t row, const std::string& destination, bool same_content, bool tracked) {
                auto& slot = found[row];
                const bool new_place = offered_in_visit[row] != visit;
                offered_in_visit[row] = visit;
                if (!slot)
                {
                    slot = MoveCandidate{.file_id = query.gone[row].file_id,
                                         .missing_path = query.gone[row].path,
                                         .destination = destination,
                                         .same_content = same_content,
                                         .destination_tracked = tracked};
                    return;
                }
                if (slot->destination == destination)
                {
                    slot->same_content = slot->same_content || same_content;
                    return;
                }
                if (new_place)
                {
                    ++slot->more;
                }
                // The better candidate is named: the same content first, then a file without a row of its own.
                if ((same_content && !slot->same_content) || (same_content == slot->same_content && !tracked && slot->destination_tracked))
                {
                    slot->destination = destination;
                    slot->same_content = same_content;
                    slot->destination_tracked = tracked;
                }
            };

            // (B) A tracked row with the missing row's content or name, created after it and first indexed at or after
            // it was last indexed, whose file is there. A stamp the index never wrote cannot disprove.
            const auto newer_than = [&evidence_of](const Storage::MoveEvidenceRow& place, std::int64_t missing_id) {
                if (place.file_id <= missing_id)
                {
                    return false; // its row existed before the missing one's: never its new place
                }
                const auto missing = evidence_of.find(missing_id);
                if (missing == evidence_of.end() || missing->second->last_seen.empty() || place.first_seen.empty())
                {
                    return true;
                }
                return place.first_seen >= missing->second->last_seen; // 'YYYY-MM-DD HH:MM:SS': a tie counts
            };
            // Each asked row is asked on its own -- another asked row is never excluded as
            // its candidate because it is asked too, only by the not-Gone test below (a row asked here is Gone, so it
            // can be no place; one whose file came back since it was listed is a place like any other).
            for (const auto& place : query.tracked)
            {
                std::vector<std::size_t> rows;
                if (const auto named = by_name.find(ascii_lower(kaarne::utf8_string(kaarne::path_from_utf8(place.path).filename())));
                    named != by_name.end())
                {
                    rows = named->second;
                }
                if (const auto same = by_hash.find(place.blob_id); !place.blob_id.empty() && same != by_hash.end())
                {
                    rows.insert(rows.end(), same->second.begin(), same->second.end());
                }
                std::erase_if(rows, [&](std::size_t row) { return !newer_than(place, query.gone[row].file_id); });
                if (rows.empty())
                {
                    continue;
                }
                const std::string absolute =
                    Storage::normalize_path(query.local_root.empty() ? place.path
                                                                     : kaarne::utf8_string(query.local_root / kaarne::path_from_utf8(place.path)));
                if (innermost_prefix(query.child_root_prefixes, absolute))
                {
                    continue; // a row this repo keeps of another registered repo's file
                }
                if (Storage::disk_state(place.path, local_root_text) == Storage::DiskState::Gone)
                {
                    continue; // missing itself: not a new place
                }
                // A row the asking run created counts as a place without a row of its own (see created_by_run).
                const bool own_row = !query.created_by_run.contains(Storage::normalize_path(place.path));
                ++visit;
                for (const std::size_t row : rows)
                {
                    offer(row, place.path, place.blob_id == blob_of[row] && !blob_of[row].empty(), own_row);
                }
            }

            // (A) An untracked file. Returns a reason when the scan cannot be complete.
            std::unordered_set<std::string> seen;
            std::size_t hashed_bytes = 0;
            const auto consider = [&](const std::filesystem::path& file, bool apply_rules, const std::filesystem::path& canonical_root,
                                      const EffectiveIndexConfig& config) -> std::optional<std::string> {
                const std::string stored = stored_path_for(file, query.local_root);
                const std::string normalized = Storage::normalize_path(stored);
                if (!seen.insert(normalized).second || query.tracked_paths.contains(normalized))
                {
                    return std::nullopt; // seen already, or a tracked row's own file (rule B's)
                }
                ++visit; // every offer below is of this one place
                if (innermost_prefix(query.child_root_prefixes, Storage::normalize_path(kaarne::utf8_string(file.lexically_normal()))))
                {
                    return std::nullopt; // another registered repo's file
                }
                const std::filesystem::path& rules_root = apply_rules ? search_root : query.local_root;
                const std::string rules_path = rules_root.empty() ? stored : rules_path_for(file, rules_root);
                if (apply_rules &&
                    (classify_path_for_index(rules_path, file) != IndexRefusal::None ||
                     classify_real_path_for_index(file, canonical_root) != IndexRefusal::None || is_excluded_by_extension(config, rules_path) ||
                     is_excluded_by_glob(config, rules_path)))
                {
                    return std::nullopt; // the index would never hold it
                }
                const auto name_rows = by_name.find(ascii_lower(kaarne::utf8_string(file.filename())));
                std::optional<std::string> hash;
                if (!sizes.empty())
                {
                    std::error_code size_ec;
                    const auto size = std::filesystem::file_size(file, size_ec);
                    if (size_ec)
                    {
                        return "\"" + stored + "\" could not be read";
                    }
                    if (sizes.contains(static_cast<std::int64_t>(size)) || sizes.contains(-1))
                    {
                        // Counted BEFORE the read, by the file's stat size: a length that is unknown
                        // reads every file, but never past the budget.
                        if (hashed_bytes + size > hash_byte_budget)
                        {
                            return "its content comparison stopped at the budget of " + std::to_string(hash_byte_budget / (1024 * 1024)) + " MB";
                        }
                        hashed_bytes += size;
                        std::ifstream in(file, std::ios::binary);
                        if (!in)
                        {
                            return "\"" + stored + "\" could not be read";
                        }
                        std::ostringstream buffer;
                        buffer << in.rdbuf();
                        const std::string content = buffer.str();
                        if (is_denied_secret_content(rules_path, content))
                        {
                            return std::nullopt;
                        }
                        hash = kaarne::sha256_hex(content);
                        if (const auto rows = by_hash.find(*hash); rows != by_hash.end())
                        {
                            for (const std::size_t row : rows->second)
                            {
                                offer(row, stored, true, false);
                            }
                        }
                    }
                }
                if (name_rows != by_name.end())
                {
                    for (const std::size_t row : name_rows->second)
                    {
                        offer(row, stored, hash && *hash == blob_of[row], false);
                    }
                }
                return std::nullopt;
            };

            if (use_walked)
            {
                std::vector<std::filesystem::path> files = query.walked;
                std::sort(files.begin(), files.end());
                scan.entries_visited += files.size();
                for (const auto& file : files)
                {
                    if (auto reason = consider(file, false, {}, EffectiveIndexConfig{}))
                    {
                        return incomplete(std::move(*reason));
                    }
                }
            }

            const bool undecided = std::any_of(found.begin(), found.end(), [](const auto& slot) { return !slot.has_value(); });
            if (use_disk && undecided)
            {
                const std::string root_text = kaarne::utf8_string(search_root);
                std::error_code ec;
                if (search_root.empty())
                {
                    return incomplete("no folder holds every tracked file of the repo, so there is nowhere to search");
                }
                if (!std::filesystem::is_directory(search_root, ec) || ec)
                {
                    return incomplete("the repo's root \"" + root_text + "\" is not a readable folder");
                }
                // The index rules the directory planner applies to a walked file (plan_directory_index).
                const std::filesystem::path canonical_root = canonical_rules_root(search_root);
                std::error_code godot_ec;
                const bool godot = std::filesystem::is_regular_file(search_root / "project.godot", godot_ec);
                const EffectiveIndexConfig config = resolve_index_config(IndexConfigArgs{}, load_index_config(search_root), godot, false);
                bool walk_complete = true;
                bool budget_exceeded = false;
                const std::size_t budget = effective_walk_budget(entry_budget);
                std::size_t visited = 0;
                std::vector<std::filesystem::path> files = find_matching_files(search_root, std::nullopt, nullptr, &walk_complete, std::nullopt, nullptr,
                                                                               budget, &visited, &budget_exceeded);
                scan.entries_visited += visited;
                if (!walk_complete)
                {
                    return incomplete(budget_exceeded ? "its walk stopped at the budget of " + std::to_string(budget) +
                                                            " directory entries (the index_walk_budget_entries setting)"
                                                      : "the walk of \"" + root_text + "\" did not finish");
                }
                std::sort(files.begin(), files.end());
                for (const auto& file : files)
                {
                    if (auto reason = consider(file, true, canonical_root, config))
                    {
                        return incomplete(std::move(*reason));
                    }
                }
            }
            for (auto& slot : found)
            {
                if (slot)
                {
                    scan.candidates.push_back(std::move(*slot));
                }
            }
            return scan;
        }
    } // namespace

    const MoveCandidate* MoveCandidateScan::for_file(std::int64_t file_id) const
    {
        const auto found = std::find_if(candidates.begin(), candidates.end(), [file_id](const MoveCandidate& c) { return c.file_id == file_id; });
        return found == candidates.end() ? nullptr : &*found;
    }

    std::expected<MoveCandidateQuery, Error> move_candidate_query(Storage::Database& db, std::string_view repo_root,
                                                                  const std::filesystem::path& local_root, std::vector<Storage::TrackedFile> gone)
    {
        MoveCandidateQuery query{.local_root = local_root, .gone = std::move(gone)};
        auto tracked = Storage::list_move_evidence(db, repo_root);
        if (!tracked)
        {
            return std::unexpected(tracked.error());
        }
        query.tracked = std::move(*tracked);
        for (const auto& row : query.tracked)
        {
            query.tracked_paths.insert(Storage::normalize_path(row.path));
            if (!row.blob_id.empty())
            {
                query.indexed_blobs.emplace(row.path, row.blob_id);
            }
        }
        query.search_root = local_root.empty() ? common_folder(query.tracked) : local_root;
        auto registered = Storage::list_registered_local_roots(db);
        if (!registered)
        {
            return std::unexpected(registered.error());
        }
        const std::string root_text = Storage::normalize_path(kaarne::utf8_string(query.search_root.lexically_normal()));
        for (const auto& other : *registered)
        {
            if (other.root_path == repo_root || root_text.empty() || !Storage::repo_relative_path(root_text, other.local_root))
            {
                continue; // the repo itself, or a root that is not strictly inside this one
            }
            std::string prefix = Storage::normalize_path(other.local_root);
            if (prefix.empty() || prefix.back() != '/')
            {
                prefix += '/';
            }
            query.child_root_prefixes.push_back(std::move(prefix));
        }
        return query;
    }

    MoveCandidateSource disk_move_candidate_source(std::size_t entry_budget, std::size_t hash_byte_budget)
    {
        return [entry_budget, hash_byte_budget](const MoveCandidateQuery& query) {
            return find_move_candidates(query, /*use_walked=*/false, /*use_disk=*/true, entry_budget, hash_byte_budget);
        };
    }

    MoveCandidateSource run_move_candidate_source(std::size_t entry_budget, std::size_t hash_byte_budget)
    {
        return [entry_budget, hash_byte_budget](const MoveCandidateQuery& query) {
            return find_move_candidates(query, /*use_walked=*/true, /*use_disk=*/true, entry_budget, hash_byte_budget);
        };
    }

    std::string move_candidate_text(const MoveCandidate& candidate)
    {
        return "looks moved to " + candidate.destination + (candidate.same_content ? " (same content)" : " (same file name, edited)") +
            (candidate.destination_tracked ? ", which has its own row" : "") +
            (candidate.more == 0 ? std::string() : " and " + std::to_string(candidate.more) + " more");
    }

    std::expected<DirectoryIndexPlan, Error> plan_directory_index(
        Storage::Database& db,
        const std::filesystem::path& root,
        std::optional<std::string> extension,
        std::string_view repo_root,
        const std::vector<std::string>& explicit_includes,
        const std::filesystem::path& local_root,
        std::optional<int> max_depth,
        bool first_onboarding,
        std::size_t walk_budget_entries,
        const IndexConfigArgs& config_args)
    {
        DirectoryIndexPlan plan;

        // The per-repo config file lives at the repo's recorded root
        // (or the walk root for direct calls with no local_root). Read
        // first: its maxDepth shapes the walk; its exclude lists filter it.
        const std::filesystem::path rules_root = local_root.empty() ? root : local_root;
        // Junction bypass: every rule is ALSO
        // judged on the real location of the file, against the real root.
        const std::filesystem::path canonical_root = canonical_rules_root(rules_root);
        IndexConfigFile config_file = load_index_config(rules_root, config_args.max_depth_ceiling);
        if (config_file.status == "invalid" || !config_file.error.empty())
        {
            plan.warnings.push_back(Warning{
                .code = "index_config_invalid", .path = kaarne::utf8_string(config_file.path), .detail = config_file.error});
        }
        for (const auto& refused : config_file.refused_dot_entries)
        {
            plan.warnings.push_back(Warning{.code = "include_refused_dotfile", .path = refused});
        }
        const bool max_depth_from_argument = max_depth.has_value();
        if (!max_depth_from_argument && config_file.max_depth_present)
        {
            max_depth = config_file.max_depth; // nullopt here = index.json says unbounded
        }

        // Try git first — its answer, when available, is authoritative
        // (real .gitignore semantics, including nested submodule
        // boundaries — see Discovery::discover_git_tracked_files) and
        // replaces the built-in heuristic entirely rather than
        // supplementing it.
        //
        // The nested-repo modes are resolved first (they
        // decide which boundaries' files git's answer contains). Keys are
        // repo-root-relative; discovery wants them relative to the walk
        // root, so a key outside the walk root simply has nothing to match.
        NestedConfig nested_config = resolve_nested_config(config_args, config_file, first_onboarding);
        if (!nested_config.argument_error.empty())
        {
            plan.warnings.push_back(Warning{.code = "nested_argument_invalid", .path = "nested", .detail = nested_config.argument_error});
        }
        for (const auto& refused : nested_config.argument_refused_dot)
        {
            plan.warnings.push_back(Warning{.code = "include_refused_dotfile", .path = refused});
        }
        Discovery::NestedModes nested_modes;
        nested_modes.default_mode = Discovery::parse_nested_mode(nested_config.default_mode).value_or(Discovery::NestedMode::Exclude);
        if (!nested_config.argument_applies_to_all)
        {
            for (const auto& entry : nested_config.entries)
            {
                const std::filesystem::path relative_to_walk =
                    (rules_root / kaarne::path_from_utf8(entry.path)).lexically_normal().lexically_relative(root.lexically_normal());
                if (relative_to_walk.empty() || *relative_to_walk.begin() == ".." || relative_to_walk == ".")
                {
                    continue;
                }
                std::string key = kaarne::utf8_string(relative_to_walk);
                std::replace(key.begin(), key.end(), '\\', '/');
                nested_modes.modes[key] = Discovery::parse_nested_mode(entry.mode).value_or(Discovery::NestedMode::Exclude);
            }
        }

        Discovery::GitDiscoveryReport git_report;
        auto git_tracked_files = Discovery::discover_git_tracked_files(root, nested_modes, git_report);
        const std::vector<std::string>& failed_git_boundaries = git_report.failed_boundaries;
        const std::vector<std::string>& skipped_worktrees = git_report.skipped_worktrees;
        const std::vector<std::string>& dot_rule_dropped = git_report.dot_rule_dropped;
        if (!git_tracked_files)
        {
            plan.warnings.push_back(Warning{
                .code = has_git_ancestor(root) ? "git_unavailable" : "no_git_root",
                .path = kaarne::utf8_string(root),
            });
        }
        for (const auto& failed_boundary : failed_git_boundaries)
        {
            plan.warnings.push_back(Warning{.code = "broken_git_boundary", .path = failed_boundary});
        }
        for (const auto& skipped_worktree : skipped_worktrees)
        {
            plan.warnings.push_back(Warning{.code = "skipped_worktree", .path = skipped_worktree});
        }

        // One report row per top-level boundary, the mode it got and
        // why; `partial` and an unresolvable `link` are warnings, never a
        // failed plan (their files are already out of git's answer).
        for (const auto& boundary : git_report.boundaries)
        {
            DirectoryIndexPlan::NestedRepo row;
            row.path = rules_path_for(boundary.absolute, rules_root);
            row.kind = boundary.kind;
            row.file_count = boundary.file_count;
            row.url = boundary.url;
            const ResolvedNestedMode resolved = resolve_nested_mode(nested_config, row.path);
            row.mode = std::string(Discovery::nested_mode_name(boundary.mode));
            row.mode_source = resolved.source;
            row.files_included = boundary.files_included;
            row.broken = boundary.broken;
            if (boundary.mode == Discovery::NestedMode::Link)
            {
                row.link_repo = resolved.link_repo;
                std::string problem;
                if (row.link_repo.empty())
                {
                    problem = "no repo named (expected {\"mode\":\"link\",\"repo\":\"workspace/repo_key\"})";
                }
                else if (!Storage::parse_canonical_repo(row.link_repo))
                {
                    problem = "\"" + row.link_repo + "\" is not a canonical \"workspace/repo_key\"";
                }
                else if (row.link_repo == repo_root)
                {
                    problem = "\"" + row.link_repo + "\" is the repo being indexed";
                }
                else
                {
                    auto linked_id = Storage::find_repo_id(db, row.link_repo);
                    if (!linked_id)
                    {
                        return std::unexpected(linked_id.error());
                    }
                    row.link_resolved = linked_id->has_value();
                    if (!row.link_resolved)
                    {
                        problem = "\"" + row.link_repo + "\" is not an indexed repo in this database";
                    }
                }
                if (!problem.empty())
                {
                    plan.warnings.push_back(Warning{.code = "nested_link_target_unknown", .path = row.path, .detail = problem});
                }
            }
            if (!row.files_included)
            {
                plan.excluded_by_nested += row.file_count;
            }
            plan.nested_repos.push_back(std::move(row));
        }
        // The boundaries indexed declarations-only (and those the
        // caller explicitly asked to be full), in the stored spelling.
        {
            std::vector<std::string> boundary_paths;
            boundary_paths.reserve(plan.nested_repos.size());
            for (const auto& row : plan.nested_repos)
            {
                boundary_paths.push_back(row.path);
            }
            DepthPrefixes depth = resolve_depth_prefixes(nested_config, &boundary_paths, local_root.empty() ? rules_root : std::filesystem::path{});
            // The top-level `depth` adds a root-wide prefix.
            add_root_depth_prefix(depth, resolve_index_depth(config_args, config_file));
            plan.declarations_prefixes = std::move(depth.declarations);
            plan.full_prefixes = std::move(depth.full);
        }
        // The registered child roots under the walk root.
        std::vector<std::string> child_absolute_prefixes; // parallel to plan.registered_child_roots: normalized absolute + '/'
        {
            auto registered = Storage::list_registered_local_roots(db);
            if (!registered)
            {
                return std::unexpected(registered.error());
            }
            const std::string walk_root_normalized = Storage::normalize_path(kaarne::utf8_string(root.lexically_normal()));
            for (const auto& other : *registered)
            {
                if (other.root_path == repo_root)
                {
                    continue; // the repo being indexed is not its own child
                }
                // Strictly under the walk root: the root itself (a duplicate
                // registration of this very folder) and anything above or
                // beside it are not children.
                if (!Storage::repo_relative_path(walk_root_normalized, other.local_root))
                {
                    continue;
                }
                DirectoryIndexPlan::RegisteredChildRoot child;
                child.path = rules_path_for(kaarne::path_from_utf8(other.local_root), rules_root);
                child.repo = other.root_path;
                if (!nested_config.argument_applies_to_all)
                {
                    // Only a per-path entry sets one back on purpose; the
                    // blanket `nested` string and any nestedDefault (whatever
                    // its source) never do.
                    const ResolvedNestedMode resolved = resolve_nested_mode(nested_config, child.path);
                    if (resolved.mode == "full" && resolved.from_entry)
                    {
                        child.mode = "full";
                        child.mode_source = resolved.source;
                    }
                }
                std::string prefix = Storage::normalize_path(other.local_root);
                if (prefix.empty() || prefix.back() != '/')
                {
                    prefix += '/';
                }
                child_absolute_prefixes.push_back(std::move(prefix));
                plan.registered_child_roots.push_back(std::move(child));
            }
        }

        if (git_tracked_files && !nested_config.argument_applies_to_all)
        {
            const std::string walk_prefix = rules_path_for(root, rules_root);
            for (const auto& entry : nested_config.entries)
            {
                const bool under_walk = root.lexically_normal() == rules_root.lexically_normal() || entry.path.starts_with(walk_prefix + "/");
                const bool matched = std::any_of(plan.nested_repos.begin(), plan.nested_repos.end(), [&](const DirectoryIndexPlan::NestedRepo& r) {
                                         return r.path == entry.path;
                                     }) ||
                    std::any_of(plan.registered_child_roots.begin(), plan.registered_child_roots.end(),
                                [&](const DirectoryIndexPlan::RegisteredChildRoot& c) { return c.path == entry.path; });
                if (under_walk && !matched)
                {
                    plan.warnings.push_back(Warning{.code = "nested_entry_unmatched", .path = entry.path, .detail = entry.source});
                }
            }
        }

        // First onboarding with no explicit cap -- unbounded when git
        // answered authoritatively, a shallow default for the heuristic walk.
        if (!max_depth.has_value() && !config_file.max_depth_present && first_onboarding && !git_tracked_files)
        {
            max_depth = kHeuristicOnboardingMaxDepth;
        }
        plan.effective_max_depth = max_depth;

        bool walk_complete = true;
        std::size_t depth_pruned_directories = 0;
        std::size_t walk_dot_entries_skipped = 0;
        const std::size_t budget = effective_walk_budget(walk_budget_entries);
        plan.files = find_matching_files(
            root, extension, git_tracked_files ? &*git_tracked_files : nullptr, &walk_complete, max_depth, &depth_pruned_directories,
            budget, &plan.walk_budget.visited, &plan.walk_budget.exceeded, &walk_dot_entries_skipped);
        plan.walk_budget.limit = budget;

        // files under another registered repo's root. The
        // innermost child root a file sits in decides (a `full` child inside
        // an excluded one is a deliberate choice for its own subtree).
        if (!plan.registered_child_roots.empty())
        {
            std::erase_if(plan.files, [&](const std::filesystem::path& f) {
                const auto child = innermost_prefix(child_absolute_prefixes, Storage::normalize_path(kaarne::utf8_string(f.lexically_normal())));
                if (!child)
                {
                    return false;
                }
                auto& row = plan.registered_child_roots[*child];
                ++row.files;
                if (row.mode == "full")
                {
                    return false;
                }
                ++plan.excluded_by_child_root;
                return true;
            });
        }
        if (git_tracked_files)
        {
            for (const auto& dropped : dot_rule_dropped)
            {
                if (!extension.has_value() || kaarne::utf8_string(kaarne::path_from_utf8(dropped).extension()) == *extension)
                {
                    ++plan.dot_rule_excluded;
                }
            }
        }
        else
        {
            plan.dot_rule_excluded = walk_dot_entries_skipped;
        }

        // The Godot preset applies when a project.godot exists anywhere
        // under the root — in the walk, in git's answer (an `extension`
        // filter may hide it from the walk) or directly at the root.
        bool godot_detected = std::any_of(plan.files.begin(), plan.files.end(), [](const std::filesystem::path& f) {
            return f.filename() == "project.godot";
        });
        if (!godot_detected && git_tracked_files)
        {
            godot_detected = std::any_of(git_tracked_files->begin(), git_tracked_files->end(), [](const std::string& f) {
                return kaarne::path_from_utf8(f).filename() == "project.godot";
            });
        }
        if (!godot_detected)
        {
            std::error_code godot_ec;
            godot_detected = std::filesystem::is_regular_file(root / "project.godot", godot_ec);
        }
        IndexConfigArgs resolved_args = config_args;
        if (max_depth_from_argument)
        {
            resolved_args.max_depth = max_depth;
        }
        plan.config = resolve_index_config(resolved_args, std::move(config_file), godot_detected, first_onboarding);
        plan.config.nested = std::move(nested_config);

        // index.json/argument excludes filter the WALK only — an explicit
        // `include` below is a stronger, named-path statement and wins.
        if (!plan.config.exclude.empty() || !plan.config.exclude_extensions.empty())
        {
            std::erase_if(plan.files, [&](const std::filesystem::path& f) {
                const std::string rules_path = rules_path_for(f, rules_root);
                if (is_excluded_by_extension(plan.config, rules_path))
                {
                    ++plan.excluded_by_extension;
                    return true;
                }
                if (is_excluded_by_glob(plan.config, rules_path))
                {
                    ++plan.excluded_by_glob;
                    return true;
                }
                return false;
            });
        }
        if (plan.walk_budget.exceeded)
        {
            plan.warnings.push_back(
                Warning{.code = "walk_budget_exceeded", .path = kaarne::utf8_string(root), .count = plan.walk_budget.visited});
        }
        if (depth_pruned_directories > 0)
        {
            plan.warnings.push_back(Warning{.code = "depth_capped", .path = kaarne::utf8_string(root), .count = depth_pruned_directories});
        }

        // Apply the `include` override: still has to actually exist as a
        // regular file and match `extension` — this widens WHICH files are
        // considered, not what kind of thing counts as a file.
        std::unordered_set<std::string> included_paths;
        if (!explicit_includes.empty())
        {
            std::unordered_set<std::string> already_found;
            for (const auto& found_file : plan.files)
            {
                already_found.insert(kaarne::utf8_string(found_file.lexically_normal()));
            }
            for (const auto& include_path : explicit_includes)
            {
                const std::filesystem::path include_as_path = kaarne::path_from_utf8(include_path);
                const std::filesystem::path candidate = include_as_path.is_absolute() ? include_as_path : root / include_as_path;
                // The HARD dotfile rule beats every include, checked
                // before the entry is even looked at on disk.
                if (has_hidden_component(rules_path_for(candidate, rules_root)))
                {
                    plan.warnings.push_back(Warning{.code = "include_refused_dotfile", .path = include_path});
                    continue;
                }
                std::error_code include_ec;
                if (!std::filesystem::is_regular_file(candidate, include_ec) || include_ec)
                {
                    plan.warnings.push_back(Warning{.code = "include_not_regular_file", .path = include_path});
                    continue;
                }
                // An omitted `extension` already widened the walk to every
                // file — an `include` entry has nothing left to mismatch
                // against in that mode, only a caller-supplied `extension`
                // can still be violated.
                if (extension.has_value() && kaarne::utf8_string(candidate.extension()) != *extension)
                {
                    plan.warnings.push_back(Warning{.code = "include_extension_mismatch", .path = include_path});
                    continue;
                }
                // The spelling above was judged textually; now the REAL file
                // (junctions, symlinks, 8.3 names resolved). `jct/x.yml` with
                // jct -> .github, `jct/config` with jct -> .git, a junction or
                // an absolute path leaving the root: all refused here, before
                // the entry can join the plan.
                switch (classify_real_path_for_index(candidate, canonical_root))
                {
                    case IndexRefusal::None:
                        break;
                    case IndexRefusal::Dotfile:
                        plan.warnings.push_back(Warning{.code = "include_refused_dotfile", .path = include_path});
                        continue;
                    case IndexRefusal::Secret:
                        plan.warnings.push_back(Warning{.code = "include_refused_secret", .path = include_path});
                        continue;
                    case IndexRefusal::OutsideRoot:
                        plan.warnings.push_back(Warning{
                            .code = "include_refused_outside_root",
                            .path = include_path,
                            .detail = "its real location (links and junctions resolved) is not inside the repo root " +
                                kaarne::utf8_string(rules_root)});
                        continue;
                }
                const std::string normalized = kaarne::utf8_string(candidate.lexically_normal());
                included_paths.insert(normalized); // named by an include, even if the walk found it too
                if (already_found.contains(normalized))
                {
                    continue; // already going to be indexed anyway
                }
                plan.files.push_back(candidate);
                already_found.insert(normalized);
            }
        }

        // THE choke point: every file this plan hands the job, walked
        // or included, passes the dot rule (again — defence in depth) and
        // the secrets denylist here. Nothing refused is ever read into a
        // blob; denied paths are reported, never indexed.
        std::erase_if(plan.files, [&](const std::filesystem::path& f) {
            const std::string rules_path = rules_path_for(f, rules_root);
            // The caller's spelling first, then the REAL location (the
            // junction/symlink bypass): either refusal refuses the file.
            IndexRefusal refusal = classify_path_for_index(rules_path, f);
            if (refusal == IndexRefusal::None)
            {
                refusal = classify_real_path_for_index(f, canonical_root);
            }
            switch (refusal)
            {
                case IndexRefusal::None:
                    return false;
                case IndexRefusal::OutsideRoot:
                    plan.warnings.push_back(Warning{
                        .code = included_paths.contains(kaarne::utf8_string(f.lexically_normal())) ? "include_refused_outside_root"
                                                                                                  : "path_refused_outside_root",
                        .path = rules_path,
                        .detail = "its real location (links and junctions resolved) is not inside the repo root"});
                    return true;
                case IndexRefusal::Dotfile:
                    ++plan.dot_rule_excluded;
                    return true;
                case IndexRefusal::Secret:
                    plan.denied_secrets.push_back(rules_path);
                    if (included_paths.contains(kaarne::utf8_string(f.lexically_normal())))
                    {
                        plan.warnings.push_back(Warning{.code = "include_refused_secret", .path = rules_path});
                    }
                    return true;
            }
            return false;
        });

        // A `partial` boundary keeps only files that HAVE declarations.
        // Text, markdown (it indexes bodies), images, fonts, .rml, CMake...
        // have none, so they leave the plan here -- BEFORE the deletion
        // comparison below, so rows a previous full run stored for them fall
        // out through the ordinary deletion pass ("tracked but no longer in
        // the walk"). Everything else under the boundary stays and is indexed
        // as IndexDepth::Declarations by run_directory_index.
        if (!plan.declarations_prefixes.empty())
        {
            const DepthPrefixes depth{.declarations = plan.declarations_prefixes, .full = plan.full_prefixes};
            std::vector<std::pair<std::string, std::size_t>> boundary_by_prefix;
            for (std::size_t i = 0; i < plan.nested_repos.size(); ++i)
            {
                if (plan.nested_repos[i].mode == "partial")
                {
                    boundary_by_prefix.emplace_back(
                        depth_prefix_for_path(plan.nested_repos[i].path, local_root.empty() ? rules_root : std::filesystem::path{}), i);
                }
            }
            const auto owner_of = [&](const std::string& stored) -> DirectoryIndexPlan::NestedRepo* {
                std::size_t best_length = 0;
                DirectoryIndexPlan::NestedRepo* owner = nullptr;
                for (const auto& [prefix, index] : boundary_by_prefix)
                {
                    if (prefix.size() > best_length && stored.starts_with(prefix))
                    {
                        best_length = prefix.size();
                        owner = &plan.nested_repos[index];
                    }
                }
                return owner;
            };
            std::erase_if(plan.files, [&](const std::filesystem::path& f) {
                const std::string stored = stored_path_for(f, local_root);
                if (depth_for_stored_path(stored, depth) != 1)
                {
                    return false;
                }
                DirectoryIndexPlan::NestedRepo* owner = owner_of(stored);
                if (has_declarations_grammar(infer_language(stored)))
                {
                    if (owner != nullptr)
                    {
                        ++owner->files_declarations;
                    }
                    else
                    {
                        ++plan.root_files_declarations;
                    }
                    return false;
                }
                if (owner != nullptr)
                {
                    ++owner->files_skipped_non_code;
                }
                else
                {
                    ++plan.root_files_skipped_non_code;
                }
                return true;
            });
        }

        // A find_matching_files that didn't finish cleanly
        // (walk_complete false — see its header comment) means `plan.files`
        // is NOT a confirmed exhaustive answer, most dangerously when it's
        // empty: that's indistinguishable from "this directory genuinely
        // has zero matching files" to everything below, and deletion
        // detection would then read a merely-incomplete walk as "every
        // previously-indexed file was deleted" and wipe the lot. Skip
        // deletion detection entirely in that case — still index whatever
        // *was* found (available > perfect), just never treat an
        // unconfirmed result as license to delete: that would wipe a
        // repo's entire index in one call (tests/directory_index_test.cpp
        // covers this case).
        if (!walk_complete)
        {
            // A budget stop already carries its own, more specific warning.
            if (!plan.walk_budget.exceeded)
            {
                plan.warnings.push_back(Warning{.code = "walk_incomplete", .path = kaarne::utf8_string(root)});
            }
            return plan;
        }

        // Deletion detection: any file this repo already has current state
        // for, under this same root and with this same extension, that the
        // fresh walk above didn't find — scoped by both so a .gd-only call
        // never touches current state from an unrelated .cpp walk of the
        // same repo. The historical/current split already says what to do
        // with such a file: clear symbol_current
        // (via forget_deleted_file), leave symbol/symbol_occurrence alone.
        auto tracked = Storage::list_indexed_paths(db, repo_root);
        if (!tracked)
        {
            return std::unexpected(tracked.error());
        }
        // Compare in STORED spellings: with a local_root, both
        // sides are repo-relative; without one (direct-call tests, legacy
        // behavior), both sides are normalized absolute paths.
        //
        // Grouped by each found file's own real filesystem
        // extension (".cpp", ".md", "" for extensionless), not one flat
        // set — this is the load-bearing part of the omitted-`extension`
        // mode. An explicit `extension` call only ever populates ONE key
        // here (find_matching_files/the include check above already
        // filtered everything to match it), so this is a strict
        // generalization of the pre-existing single-extension behavior,
        // not a change to it.
        std::unordered_map<std::string, std::unordered_set<std::string>> found_by_extension;
        for (const auto& f : plan.files)
        {
            found_by_extension[kaarne::utf8_string(f.extension())].insert(stored_path_for(f, local_root));
        }

        // The scan scope, in stored-spelling space. With a local_root:
        // walking the root itself scopes to everything ("" prefix);
        // walking a subdirectory scopes to that subtree's relative
        // prefix — files outside the walked subtree survive, same
        // property the old absolute prefix provided. The trailing '/'
        // carries the sibling-directory lesson
        // ("C:\Projects\Foo" must never prefix-match "C:\Projects\FooBar\...")
        // into relative space: "src/Foo/" can't match "src/FooBar/x".
        std::string scan_prefix;
        if (local_root.empty())
        {
            // Storage::normalize_path, not a bare lexically_normal +
            // utf8_string: the latter converts every separator to
            // preferred_separator (backslash on Windows) and stops there,
            // while `found_paths`/`normalized_tracked_path` below are
            // always in normalize_path's forward-slash generic form (see
            // this function's own comment further down for
            // the bug this exact mismatch caused when the two sides
            // disagreed on separator style).
            scan_prefix = Storage::normalize_path(kaarne::utf8_string(root));
            if (!scan_prefix.empty() && scan_prefix.back() != '/')
            {
                scan_prefix += '/';
            }
        }
        else if (auto walk_relative = Storage::repo_relative_path(kaarne::utf8_string(local_root), kaarne::utf8_string(root.lexically_normal())))
        {
            scan_prefix = *walk_relative + "/";
        }
        // else: root == local_root — empty prefix, whole repo in scope.

        // Each tracked row's own real extension, computed once up front —
        // NOT the caller-supplied `extension` string, and NOT a
        // std::string::ends_with suffix test against the full path (what
        // this function used before). That distinction
        // matters specifically for the extensionless group (group_extension
        // == "", e.g. a walked "Makefile"/"Dockerfile" in omitted-`extension`
        // mode): every string ends_with("") trivially, so a naive suffix
        // check would have made the "" group silently match — and mark
        // for deletion — every OTHER tracked file too, regardless of its
        // real extension. Equality against each row's own parsed
        // extension has no such degenerate case and is exactly equivalent
        // to the old ends_with() check for every well-formed, dot-prefixed
        // extension (the only kind an explicit `extension` argument was
        // ever allowed to be — see ToolsIndex.cpp's dot-prefix validation).
        std::vector<std::string> tracked_extensions(tracked->size());
        for (std::size_t i = 0; i < tracked->size(); ++i)
        {
            tracked_extensions[i] = kaarne::utf8_string(kaarne::path_from_utf8((*tracked)[i].path).extension());
        }

        // The extension groups deletion detection actually walks. An
        // explicit `extension` checks exactly that one group — byte-for-
        // byte the pre-existing behavior. An omitted `extension` checks
        // every group this walk actually found PLUS every extension still
        // present among this repo's tracked rows (within scope): the
        // latter is what still catches "every file of extension X was
        // deleted" even though a walk that found zero of them left no key
        // for X in found_by_extension at all. That's only trustworthy
        // because walk_complete is already confirmed true above — an
        // empty group here means "this walk confirmed zero," never "the
        // walk didn't get that far" (see DirectoryWalk.hpp's own comment
        // and the walk_complete branch above, which exists to guard against it).
        std::unordered_set<std::string> extension_groups;
        if (extension.has_value())
        {
            extension_groups.insert(*extension);
        }
        else
        {
            for (const auto& [found_extension, unused_paths] : found_by_extension)
            {
                extension_groups.insert(found_extension);
            }
            for (const auto& tracked_extension : tracked_extensions)
            {
                extension_groups.insert(tracked_extension);
            }
        }

        static const std::unordered_set<std::string> kNoFilesFoundForThisGroup;
        for (const auto& group_extension : extension_groups)
        {
            const auto found_group = found_by_extension.find(group_extension);
            const std::unordered_set<std::string>& found_paths =
                found_group != found_by_extension.end() ? found_group->second : kNoFilesFoundForThisGroup;

            for (std::size_t i = 0; i < tracked->size(); ++i)
            {
                // Scoped to files whose own extension is THIS group —
                // every other tracked row (any extension, including the
                // "" group) is simply not this group's concern, the same
                // blast-radius-limiting property an explicit single-
                // extension call has always had.
                if (tracked_extensions[i] != group_extension)
                {
                    continue;
                }
                const auto& tracked_file = (*tracked)[i];

                // A relative-mode walk never deletes legacy ABSOLUTE rows
                // (and vice versa): a two-convention database is the
                // wipe's job to clean, not deletion detection's to guess
                // at.
                const bool tracked_is_absolute = kaarne::path_from_utf8(tracked_file.path).is_absolute();
                if (tracked_is_absolute != local_root.empty())
                {
                    continue;
                }
                // This used to branch on
                // `local_root.empty()` and, for the empty case, compute
                // `kaarne::utf8_string(kaarne::path_from_utf8(tracked_file.path)
                // .lexically_normal())` instead of calling
                // Storage::normalize_path like the other branch already
                // did. lexically_normal() converts every separator to
                // preferred_separator (backslash on Windows) but does
                // nothing else — no generic_string() conversion, no
                // drive-letter uppercasing — while `found_paths` above is
                // always populated via stored_path_for()/normalize_path,
                // which DOES end in generic_string() (forward slashes).
                // The result: a tracked row whose stored path was already
                // forward-slash (every real write already is — index_file
                // itself calls normalize_path) came out of this branch as
                // a backslash string that could never equal anything in
                // `found_paths`, so a file that was genuinely still
                // present and unchanged got silently treated as deleted.
                // No prior test caught this because none combined a
                // directly-tracked, on-disk, local_root-empty file into
                // this exact comparison — the CLI's local (non-remote)
                // mode goes through this exact `local_root.empty()` path
                // in real use (KaarneIndex.cpp's run_local_index never
                // passes a local_root), so this was live, not
                // hypothetical. Storage::normalize_path is correct and
                // sufficient for BOTH modes — it lexically normalizes,
                // generic-string's, and drive-uppercases regardless of
                // whether the input is absolute (local_root empty) or
                // repo-relative (local_root set) — so the branch is gone
                // entirely rather than patched to match the other side by
                // hand a second time.
                const std::string normalized_tracked_path = Storage::normalize_path(tracked_file.path);
                if ((scan_prefix.empty() || normalized_tracked_path.starts_with(scan_prefix)) &&
                    !found_paths.contains(normalized_tracked_path))
                {
                    // A depth-capped walk never saw anything deeper than the
                    // cap, so "not found" there is not evidence of deletion --
                    // leave such rows alone rather than wiping them.
                    if (max_depth.has_value())
                    {
                        const std::string_view below_walk_root =
                            std::string_view(normalized_tracked_path).substr(scan_prefix.size());
                        const auto tracked_depth = std::count(below_walk_root.begin(), below_walk_root.end(), '/');
                        if (tracked_depth > *max_depth)
                        {
                            continue;
                        }
                    }
                    plan.deletions.push_back(tracked_file);
                }
            }
        }

        // Which of those removals are the duplicates of an
        // excluded child root (the same innermost-root rule as the walk).
        if (!plan.registered_child_roots.empty() && !plan.deletions.empty())
        {
            std::vector<std::string> stored_prefixes;
            stored_prefixes.reserve(plan.registered_child_roots.size());
            for (std::size_t c = 0; c < plan.registered_child_roots.size(); ++c)
            {
                // Stored spelling: repo-relative with a local_root, the
                // normalized absolute path without one.
                stored_prefixes.push_back(
                    local_root.empty() ? child_absolute_prefixes[c]
                                       : stored_path_for(local_root / kaarne::path_from_utf8(plan.registered_child_roots[c].path), local_root) + "/");
            }
            for (const auto& deletion : plan.deletions)
            {
                const auto child = innermost_prefix(stored_prefixes, Storage::normalize_path(deletion.path));
                if (child && plan.registered_child_roots[*child].mode != "full")
                {
                    ++plan.registered_child_roots[*child].rows_to_remove;
                    ++plan.deletions_in_child_roots;
                }
            }
        }

        return plan;
    }

    void run_directory_index(DirectoryIndexJob job)
    {
        // Per-file/per-phase acquisition of the db serialization lock (see
        // DirectoryIndexJob.db_mutex's own comment): a bulk index yields
        // to tool calls and routes between files instead of holding the
        // connection for minutes — and nested transactions on the shared
        // connection become impossible. No-op when db_mutex is null
        // (single-threaded direct-call tests).
        const auto lock_db = [&job] {
            return job.db_mutex != nullptr ? std::unique_lock<std::mutex>(*job.db_mutex) : std::unique_lock<std::mutex>();
        };

        // Runs `fn` through job's
        // shared WriteQueue when one was handed in (real Server dispatch),
        // or a direct Storage::retry_on_busy call over `*job.db` otherwise
        // (job.write_queue == nullptr -- kaarne-index's standalone CLI job
        // today, same single-shot/no-contention reasoning as job.db_mutex
        // staying null there). WriteQueue
        // now OWNS its Database (moved in) and spins up a real writer
        // jthread -- `Storage::WriteQueue(*job.db)` would try to MOVE the
        // caller's own, externally-owned `*job.db` out from under it (and
        // fail to even compile: Database has no copy constructor), and
        // spinning up a whole thread per file for a single-shot CLI with
        // nothing else contending over `*job.db` would be pure overhead
        // even if it could. retry_on_busy directly is the right-sized
        // fallback -- same BUSY-retry protection this path always wanted,
        // no ownership conflict, no extra thread.
        const auto submit_write = [&job](auto fn) {
            if (job.write_queue != nullptr)
            {
                return job.write_queue->submit(std::move(fn)).get();
            }
            return Storage::retry_on_busy([&]() { return fn(*job.db); });
        };

        // The real-path backstop's root, resolved once (see the per-file
        // check below). Empty local_root: no root to contain against.
        const std::filesystem::path canonical_local_root = job.local_root.empty() ? std::filesystem::path() : canonical_rules_root(job.local_root);

        const DepthPrefixes depth_prefixes{.declarations = job.declarations_prefixes, .full = job.full_prefixes};

        // Auto-repair of refused paths: a tracked path this job refuses by the dot
        // rule or the secrets denylist is removed from the index when
        // job.forget_refused_tracked is set (see its comment). Returns true
        // when a row was removed. The tracked list is read once, on the first
        // refusal. Takes the db lock itself; callers hold none.
        std::optional<std::vector<Storage::TrackedFile>> tracked_for_refusals;
        std::size_t refused_rows_removed = 0;
        const auto forget_refused_row = [&](const std::string& stored_path) -> bool {
            if (!job.forget_refused_tracked)
            {
                return false;
            }
            const auto db_guard = lock_db();
            if (!tracked_for_refusals.has_value())
            {
                auto listed = submit_write([&](Storage::Database& db) { return Storage::list_indexed_paths(db, job.repo_label); });
                if (!listed)
                {
                    job.registry->record_error(job.task_id, "list_indexed_paths (refused-row cleanup): " + listed.error().message);
                    return false;
                }
                tracked_for_refusals = std::move(*listed);
            }
            for (const auto& tracked : *tracked_for_refusals)
            {
                if (tracked.path != stored_path)
                {
                    continue;
                }
                auto removed = submit_write([&](Storage::Database& db) { return Storage::forget_deleted_file(db, tracked.file_id); });
                if (!removed)
                {
                    job.registry->record_error(job.task_id, stored_path + " (refused-row cleanup): " + removed.error().message);
                    return false;
                }
                ++refused_rows_removed;
                return true;
            }
            return false;
        };

        // The deletions that need a "gone" from the disk right
        // before they are forgotten -- see job.deletions_read_missing.
        const std::string local_root_text = kaarne::utf8_string(job.local_root);
        std::unordered_set<std::int64_t> must_be_gone;
        for (const auto& deleted : job.deletions)
        {
            if (job.deletions_read_missing || Storage::disk_state(deleted.path, local_root_text) != Storage::DiskState::Present)
            {
                must_be_gone.insert(deleted.file_id);
            }
        }
        const auto may_forget = [&](const Storage::TrackedFile& deleted) {
            return !must_be_gone.contains(deleted.file_id) ||
                Storage::disk_state(deleted.path, local_root_text) == Storage::DiskState::Gone;
        };
        const bool scoped_dirty = !job.scoped_dirty_paths.empty(); // a kept row may empty the list below; empty means "clear all"

        // Auto-rename: a missing file and a new file of
        // this run with the same content are ONE file renamed -- its row moves
        // (by the row-move statements) and keeps its file_id and history -- but only when
        // that is unambiguous: exactly one missing file and exactly one new file
        // carry the hash, and no other tracked file holds it. Anything else stays
        // forget + create and is listed in the job's warnings. Runs BEFORE the
        // file loop so the new path's row is the moved one, never a fresh one.
        std::unordered_set<std::int64_t> moved_file_ids; // rows moved by the auto-rename or forgotten by a give-way: nothing for the loops below
        // A give-way move whose re-check failed defers BOTH ends to the next
        // run -- its target path is not indexed by this run (the file loop skips it) and the moving row is neither
        // forgotten nor recorded (the scan and the deletion loop leave it alone).
        std::unordered_set<std::string> deferred_paths;
        std::unordered_map<std::int64_t, std::string> deferred_rows; // the moving row -> its target
        // A deletion this block does NOT move is said here, before the file loop,
        // with what is known here only -- never what then happens to its row (it may be kept, the disk may say it is
        // back, the forget may fail, the run may be cancelled). Recorded here, the line is stored ahead of the file
        // loop's per-file warnings (the registry keeps the first 20); fix 2 recorded it after the loop, where it was lost.
        // The paths that had a row before this run's file loop (normalized), read once by the block
        // below, plus the destinations its auto-rename moves gave such a row; with indexed_now it gives the
        // move-candidate question the rows this run created (created_by_run).
        // Unknown (no file to index, or the read failed): no row is treated as created by this run.
        std::unordered_set<std::string> tracked_before;
        // The rows this run's auto-rename moves carried (normalized new path -> the stored path they came from).
        // Such a row may still be named for a missing row (it may be that file moved on); its warning then
        // says where the row came from, so that nobody takes it for a new place without knowing.
        std::unordered_map<std::string, std::string> carried_from;
        bool tracked_before_known = false;
        // This repo's kept-row records (file_kept), read whatever the run holds. A recorded row
        // is a decided "kept as missing" row (Storage::KeptRow): it counts in no auto-rename uniqueness rule of other rows; its
        // path, when a file sits there again, is offered to the auto-rename like a new file's (another indexed file moved there by
        // its own rules makes it give way); any other content at its path is index_file's case
        // (it gives way there, or clears the record when its own content is back); a path the file loop reaches and does
        // not index gives way after the loop.
        std::vector<Storage::KeptRow> kept_rows;
        std::unordered_set<std::int64_t> recorded_ids;
        // The content a deletion's record is matched on: its own TrackedFile::blob_id (list_indexed_paths), or -- for a
        // hand-made entry without one -- the row's content when this run started.
        std::unordered_map<std::int64_t, std::string> snapshot_blob;
        {
            const auto db_guard = lock_db();
            auto rows = submit_write([&](Storage::Database& db) { return Storage::list_kept(db, job.repo_label); });
            if (rows)
            {
                kept_rows = std::move(*rows);
            }
            else
            {
                job.registry->record_warning(job.task_id, "kept-row records could not be read (" + rows.error().message + ")");
            }
            const bool any_without_blob =
                std::any_of(job.deletions.begin(), job.deletions.end(), [](const Storage::TrackedFile& deleted) { return !deleted.blob_id.has_value(); });
            if (any_without_blob)
            {
                auto blobs0 = submit_write([&](Storage::Database& db) { return Storage::current_blob_ids(db, job.repo_label); });
                if (blobs0)
                {
                    for (const auto& deleted : job.deletions)
                    {
                        if (const auto found = blobs0->find(deleted.path); found != blobs0->end() && !deleted.blob_id)
                        {
                            snapshot_blob[deleted.file_id] = found->second;
                        }
                    }
                }
            }
            for (const auto& deleted : job.deletions)
            {
                if (deleted.blob_id)
                {
                    snapshot_blob[deleted.file_id] = *deleted.blob_id;
                }
            }
        }
        struct PresentKept
        {
            Storage::TrackedFile row;
            std::string kept_at;  // its record's "missing since"
            std::string blob;     // the row's own content
            std::string disk_hash; // what sits at its path now
            std::uintmax_t size = 0;
            std::filesystem::file_time_type mtime{};
        };
        std::vector<PresentKept> present_kept; // reserved below: pointers into it are held (a recorded row whose path holds other bytes)
        std::unordered_map<std::string, std::size_t> present_kept_at; // normalized path -> index
        for (const auto& kept : kept_rows)
        {
            recorded_ids.insert(kept.file_id);
        }
        const bool any_present_kept = std::any_of(kept_rows.begin(), kept_rows.end(), [&](const Storage::KeptRow& kept) {
            return Storage::disk_state(kept.path, local_root_text) == Storage::DiskState::Present;
        });
        if ((!job.deletions.empty() || any_present_kept) && !job.files.empty() && !job.cancel_token.stop_requested())
        {
            const auto db_guard = lock_db();
            auto tracked = submit_write([&](Storage::Database& db) { return Storage::list_indexed_paths(db, job.repo_label); });
            auto blobs = submit_write([&](Storage::Database& db) { return Storage::current_blob_ids(db, job.repo_label); });
            auto repo_id = submit_write([&](Storage::Database& db) { return Storage::find_repo_id(db, job.repo_label); });
            if (!tracked || !blobs || !repo_id || !repo_id->has_value())
            {
                job.registry->record_warning(job.task_id, "rename recognition skipped: could not read the tracked files");
            }
            else
            {
                std::unordered_set<std::string> tracked_paths;
                for (const auto& row : *tracked)
                {
                    tracked_paths.insert(Storage::normalize_path(row.path));
                }
                tracked_before = tracked_paths;
                tracked_before_known = true;
                std::unordered_map<std::string, std::size_t> holders; // blob hash -> tracked files holding it (records not counted)
                for (const auto& row : *tracked)
                {
                    if (recorded_ids.contains(row.file_id))
                    {
                        continue;
                    }
                    if (const auto found = blobs->find(row.path); found != blobs->end())
                    {
                        ++holders[found->second];
                    }
                }
                // A recorded row whose path holds a file again (of this run's files). Same bytes: the row is back
                // (index_file clears the record). Other bytes: the row is missing for the auto-rename (its own content may have
                // moved on), and its path is a new-file candidate. Read within the move search's byte budget,
                // counted before each read; a path past it, or unreadable, is left to index_file (it gives way there).
                present_kept.reserve(kept_rows.size());
                std::size_t kept_bytes_read = 0;
                bool kept_budget_spent = false;
                std::unordered_set<std::string> files_normalized;
                for (const auto& file_path : job.files)
                {
                    files_normalized.insert(Storage::normalize_path(stored_path_for(file_path, job.local_root)));
                }
                for (const auto& kept : kept_rows)
                {
                    const std::string norm = Storage::normalize_path(kept.path);
                    if (!files_normalized.contains(norm) || Storage::disk_state(kept.path, local_root_text) != Storage::DiskState::Present)
                    {
                        continue;
                    }
                    const std::filesystem::path disk = kaarne::path_from_utf8(kept.path).is_absolute() || job.local_root.empty()
                        ? kaarne::path_from_utf8(kept.path)
                        : job.local_root / kaarne::path_from_utf8(kept.path);
                    std::error_code size_ec;
                    std::error_code time_ec;
                    const auto size = std::filesystem::file_size(disk, size_ec);
                    const auto mtime = std::filesystem::last_write_time(disk, time_ec);
                    if (size_ec || time_ec)
                    {
                        continue; // unreadable: the file loop's index_file decides (it reads the same bytes it stores)
                    }
                    if (kept_bytes_read + size > kMoveCandidateHashByteBudget)
                    {
                        kept_budget_spent = true;
                        continue;
                    }
                    kept_bytes_read += size;
                    std::ifstream in(disk, std::ios::binary);
                    if (!in)
                    {
                        continue;
                    }
                    std::ostringstream buffer;
                    buffer << in.rdbuf();
                    const std::string hash = kaarne::sha256_hex(buffer.str());
                    if (hash == kept.blob_id)
                    {
                        continue; // the kept file is back unchanged
                    }
                    present_kept_at[norm] = present_kept.size();
                    present_kept.push_back(PresentKept{.row = Storage::TrackedFile{.file_id = kept.file_id, .path = kept.path, .blob_id = kept.blob_id},
                                                       .kept_at = kept.kept_at,
                                                       .blob = kept.blob_id,
                                                       .disk_hash = hash,
                                                       .size = size,
                                                       .mtime = mtime});
                }
                if (kept_budget_spent)
                {
                    job.registry->record_warning(job.task_id, "a kept missing row's path that holds a file again was not compared with the missing files "
                                                              "(the read budget of " + std::to_string(kMoveCandidateHashByteBudget / (1024 * 1024)) +
                                                              " MB is spent); indexing it decides");
                }
                std::unordered_map<std::string, std::vector<const Storage::TrackedFile*>> missing_unrecorded;
                std::unordered_map<std::string, std::vector<const Storage::TrackedFile*>> missing_recorded;
                for (const auto& deleted : job.deletions)
                {
                    if (const auto found = blobs->find(deleted.path); found != blobs->end() && may_forget(deleted))
                    {
                        (recorded_ids.contains(deleted.file_id) ? missing_recorded : missing_unrecorded)[found->second].push_back(&deleted);
                    }
                }
                for (const auto& kept : present_kept)
                {
                    if (!kept.blob.empty())
                    {
                        missing_recorded[kept.blob].push_back(&kept.row);
                    }
                }
                // A recorded row competes only where no unrecorded missing row carries the content.
                std::unordered_map<std::string, std::vector<const Storage::TrackedFile*>> missing_by_hash = missing_unrecorded;
                for (const auto& [hash, rows] : missing_recorded)
                {
                    if (!missing_by_hash.contains(hash))
                    {
                        missing_by_hash[hash] = rows;
                    }
                }
                std::unordered_map<std::string, std::vector<std::string>> new_by_hash; // blob hash -> stored paths of new files
                for (const auto& kept : present_kept)
                {
                    if (missing_by_hash.contains(kept.disk_hash))
                    {
                        new_by_hash[kept.disk_hash].push_back(kept.row.path);
                    }
                }
                for (const auto& file_path : job.files)
                {
                    if (job.cancel_token.stop_requested())
                    {
                        break;
                    }
                    const std::string stored = stored_path_for(file_path, job.local_root);
                    if (tracked_paths.contains(Storage::normalize_path(stored)))
                    {
                        continue; // an existing row, not a new file (a recorded path with other bytes was offered above)
                    }
                    const std::string rules_path =
                        kaarne::path_from_utf8(stored).is_absolute() ? kaarne::utf8_string(file_path.filename()) : stored;
                    std::string real_rules_path;
                    IndexRefusal refusal = classify_path_for_index(rules_path);
                    if (refusal == IndexRefusal::None && !job.local_root.empty())
                    {
                        refusal = classify_real_path_for_index(file_path, canonical_local_root, &real_rules_path);
                    }
                    if (refusal != IndexRefusal::None)
                    {
                        continue; // the loop below refuses it: never a move target
                    }
                    std::ifstream in(file_path, std::ios::binary);
                    if (!in)
                    {
                        continue;
                    }
                    std::ostringstream buffer;
                    buffer << in.rdbuf();
                    const std::string content = buffer.str();
                    if (is_denied_secret_content(rules_path, content) || (!real_rules_path.empty() && is_denied_secret_content(real_rules_path, content)))
                    {
                        continue;
                    }
                    const std::string hash = kaarne::sha256_hex(content);
                    if (missing_by_hash.contains(hash))
                    {
                        new_by_hash[hash].push_back(stored);
                    }
                }
                struct PlannedMove
                {
                    const Storage::TrackedFile* gone;
                    std::string to;
                    std::string hash;
                };
                std::vector<PlannedMove> planned;
                for (const auto& [hash, news] : new_by_hash)
                {
                    const auto& missing = missing_by_hash[hash];
                    const std::size_t held = holders[hash];
                    std::string why;
                    if (missing.size() > 1)
                    {
                        why = std::to_string(missing.size()) + " missing files share this content";
                    }
                    else if (news.size() > 1)
                    {
                        why = std::to_string(news.size()) + " new files share this content";
                    }
                    else if (held > 1)
                    {
                        why = "another tracked file holds the same content";
                    }
                    if (!why.empty())
                    {
                        for (const auto* gone : missing)
                        {
                            job.registry->record_warning(job.task_id, "not a recognised move (" + why + "): " + gone->path +
                                                                          " is missing, same content as " + news.front() +
                                                                          (news.size() > 1 ? " and " + std::to_string(news.size() - 1) + " more"
                                                                                           : std::string()));
                        }
                        continue;
                    }
                    planned.push_back(PlannedMove{.gone = missing.front(), .to = Storage::normalize_path(news.front()), .hash = hash});
                }
                // A recorded row that itself moves out of its path goes first (its path is another move's target).
                std::stable_sort(planned.begin(), planned.end(), [&](const PlannedMove& a, const PlannedMove& b) {
                    const bool a_out = present_kept_at.contains(Storage::normalize_path(a.gone->path));
                    const bool b_out = present_kept_at.contains(Storage::normalize_path(b.gone->path));
                    return a_out && !b_out;
                });
                for (const auto& move : planned)
                {
                    const Storage::TrackedFile& gone = *move.gone;
                    const std::string& to = move.to;
                    const std::string& hash = move.hash;
                    // The target is a recorded row's path and that row did not move out: it gives way (the
                    // case where another indexed file moved onto it, by the auto-rename's uniqueness rules).
                    const PresentKept* giving_way = nullptr;
                    if (const auto at = present_kept_at.find(to); at != present_kept_at.end() && !moved_file_ids.contains(present_kept[at->second].row.file_id))
                    {
                        giving_way = &present_kept[at->second];
                    }
                    bool recheck_failed = false;
                    if (giving_way != nullptr && job.test_before_give_way)
                    {
                        job.test_before_give_way(to);
                    }
                    auto moved = submit_write([&](Storage::Database& db) -> std::expected<void, Error> {
                        auto txn = Storage::Transaction::begin(db);
                        if (!txn)
                        {
                            return std::unexpected(txn.error());
                        }
                        if (giving_way != nullptr)
                        {
                            // Re-checked in THIS write job -- the record still names this row at
                            // this path with this content, and the file there has the stat it had when it was hashed. The
                            // forget and the move are ONE transaction.
                            auto still = Storage::kept_row_at(db, **repo_id, giving_way->row.path);
                            if (!still)
                            {
                                return std::unexpected(still.error());
                            }
                            const std::filesystem::path disk = kaarne::path_from_utf8(giving_way->row.path).is_absolute() || job.local_root.empty()
                                ? kaarne::path_from_utf8(giving_way->row.path)
                                : job.local_root / kaarne::path_from_utf8(giving_way->row.path);
                            std::error_code size_ec;
                            std::error_code time_ec;
                            const auto size = std::filesystem::file_size(disk, size_ec);
                            const auto mtime = std::filesystem::last_write_time(disk, time_ec);
                            if (!*still || (*still)->file_id != giving_way->row.file_id || (*still)->blob_id != giving_way->blob || size_ec || time_ec ||
                                size != giving_way->size || mtime != giving_way->mtime)
                            {
                                recheck_failed = true;
                                return {}; // nothing written: the transaction rolls back
                            }
                            if (auto r = Storage::forget_deleted_file_in_transaction(db, giving_way->row.file_id); !r)
                            {
                                return std::unexpected(r.error());
                            }
                        }
                        if (auto r = Storage::move_file_row(db, **repo_id, gone.file_id, gone.path, to); !r)
                        {
                            return std::unexpected(r.error());
                        }
                        // Symbol ids hash the path: the cached extraction of this content must not short-cut the re-index.
                        if (auto r = Storage::forget_extraction_cache(db, hash); !r)
                        {
                            return std::unexpected(r.error());
                        }
                        return txn->commit();
                    });
                    if (recheck_failed)
                    {
                        deferred_paths.insert(to);
                        deferred_rows[gone.file_id] = to;
                        job.registry->record_warning(job.task_id, "rename not applied (" + gone.path + " -> " + to +
                                                                      "): the file at the target changed while this run read it; " + to +
                                                                      " is not indexed in this run, the next run decides");
                        continue;
                    }
                    if (!moved)
                    {
                        job.registry->record_warning(job.task_id, "rename not applied (" + gone.path + " -> " + to + "): " + moved.error().message);
                        continue;
                    }
                    if (giving_way != nullptr)
                    {
                        moved_file_ids.insert(giving_way->row.file_id); // gone: nothing for the loops below
                        job.registry->record_warning(job.task_id, giving_way->row.path + ": kept missing row forgotten (missing since " +
                                                                      giving_way->kept_at + ") -- " + gone.path +
                                                                      " was moved onto its path; its history is removed");
                    }
                    moved_file_ids.insert(gone.file_id);
                    // The moved row is a row from before this run, now at `to` -- never "created by
                    // this run" (created_by_run), whatever the file loop does with that path.
                    tracked_before.insert(to);
                    carried_from[to] = gone.path;
                    job.registry->record_warning(job.task_id, "moved " + gone.path + " -> " + to + " (same content; the row and its history are kept)");
                }
            }
        }

        // RECONCILE: a deletion whose file is Gone and that looks moved is kept
        // (DirectoryIndexJob::move_candidates) and recorded. A row the source could not decide
        // because its search did not finish follows the unfinished-search switch (unfinished_search_rule(): Remove = forgotten, as
        // before the reconcile; Keep = kept and recorded). Asked AFTER the file loop, right before the deletion loop
        // (below); a destination the loop indexed as a new row counts there by rule B as a place without a row of its own
        // (MoveCandidateQuery::created_by_run).
        struct KeptAsMoved
        {
            std::optional<MoveCandidate> candidate; // nullopt: the search did not finish
            std::string incomplete_reason;
        };
        std::unordered_map<std::int64_t, KeptAsMoved> kept_as_moved; // file_id -> why; its warning is written when it is said
        // Rule Remove: the rows an unfinished search left undecided, forgotten as before the reconcile -- file_id -> the reason, said
        // in the row's forget warning.
        std::unordered_map<std::int64_t, std::string> unfinished_forgotten;
        // The one command that removes a row (the explicit forget, Maintainer), spelled out so that a person
        // can run it as it stands: the kaarne MCP tool `index`, the repo's seed (which the tool's `repo` argument
        // accepts), the exact stored path.
        const auto forget_call = [&job](const std::string& path) {
            return "index(action=\"forget\", repo=" + nlohmann::json(job.repo_label).dump() + ", path=" + nlohmann::json(path).dump() + ")";
        };
        std::unordered_set<std::string> indexed_now; // the stored paths the file loop below indexed (normalized)
        // A kept row's warning, written after the file loop so that what it says this run did is what it did.
        const auto kept_text = [&](const Storage::TrackedFile& row, const KeptAsMoved& kept) {
            if (!kept.candidate)
            {
                return "the search for a moved copy did not finish: " + kept.incomplete_reason +
                    "; this run forgets no missing row on incomplete evidence -- to remove this row: " + forget_call(row.path) + " (Maintainer)";
            }
            const MoveCandidate& candidate = *kept.candidate;
            // A row the file loop created for the destination (created_by_run: not a row of its own from before).
            const bool new_row = !candidate.destination_tracked && indexed_now.contains(Storage::normalize_path(candidate.destination));
            // Facts only, and the one call named is the removal of THIS (missing) row:
            // the place may be another file that only shares the name or content (the accepted over-keep), so no text
            // advises anything about the place's row, nor says what removing it would delete. Moving history onto an
            // occupied path gets its own surface with a preview and a confirmation.
            const std::string remove = "; to remove this row: " + forget_call(row.path) + " (Maintainer)";
            // A place whose row this run's auto-rename carried there: kept (it may be this file moved on), but
            // never called a move -- the facts only.
            if (const auto carried = carried_from.find(Storage::normalize_path(candidate.destination)); carried != carried_from.end())
            {
                return std::string("a newer row with the same ") + (candidate.same_content ? "content" : "file name") + " is " +
                    candidate.destination +
                    (candidate.more == 0 ? std::string() : " (and " + std::to_string(candidate.more) + " more places with its name or content)") +
                    "; this run moved that row there from " + carried->second + remove;
            }
            return "it " + move_candidate_text(candidate) + (new_row ? "; this run indexes that path as a new row" : "") + remove;
        };
        bool cancelled = false;
        std::size_t files_index_jobs_run = 0; // test_after_index_file's count only
        // The stored paths the file loop reached (normalized), and why one was
        // not indexed. A RECORDED path the loop reached and did not store gives way after the loop, whatever the reason
        // -- otherwise every prompt would route it to a new job again.
        std::unordered_set<std::string> reached_paths;
        std::unordered_map<std::string, std::string> not_indexed_why;
        // The reached paths that failed for a cause that may be momentary (a FILE that could not be
        // opened, an index_file error) -- a recorded one is tried once more after the loop.
        std::unordered_map<std::string, std::filesystem::path> transient_paths;

        // One file of the loop: the dot/secret/real-location rules, stat, read, the content sniff, the declarations
        // boundary, index_file, the embedding. Shared by the loop and the one retry, so the retry applies
        // exactly the loop's rules. `retry`: nothing is counted or reported in the registry except index_file's
        // give-way notice and the text-mode note -- the caller says what the retry did. Returns true when the file was
        // stored; otherwise not_indexed_why (and, for a momentary cause, transient_paths) says why.
        const auto index_one = [&](const std::filesystem::path& file_path, bool retry) -> bool {
            // .string() converts through the platform's native encoding —
            // the active Windows codepage, NOT UTF-8 — silently mangling
            // any character it can't represent losslessly (an
            // em-dash becomes a single raw Windows-1252 byte this way,
            // corrupting `symbol_current.path` and later crashing the
            // whole server when a JSON response tries to dump() it;
            // the same class of bug DirectoryWalk.cpp/GitDiscovery.cpp
            // already fixed).
            const std::string file_path_str = stored_path_for(file_path, job.local_root); // The stored (repo-relative) spelling
            const std::string loop_norm = Storage::normalize_path(file_path_str);
            const auto processed = [&](bool skipped) {
                if (!retry)
                {
                    job.registry->record_processed(job.task_id, skipped);
                }
            };
            const auto warn = [&](const std::string& text) {
                if (!retry)
                {
                    job.registry->record_warning(job.task_id, text);
                }
            };
            const auto error = [&](const std::string& text) {
                if (!retry)
                {
                    job.registry->record_error(job.task_id, text);
                }
            };

            // Defence in depth: plan_directory_index
            // already filtered its own plans, but a job can be built without
            // one — auto-repair (ToolsMemory.cpp) re-reads tracked/dirty
            // paths, and a previously-indexed dot path or secret must not
            // be re-read on that route either. A repo-relative stored path
            // is judged whole; an absolute one (no local_root: the CLI's
            // local mode, direct-call tests) by its file name only, since
            // the walk root is unknown here.
            const std::string rules_path = kaarne::path_from_utf8(file_path_str).is_absolute()
                ? kaarne::utf8_string(file_path.filename())
                : file_path_str;
            // The REAL location too (a junction could bypass the rules):
            // with a local_root, the resolved path must stay inside it and
            // pass both rules; without one, the resolved file NAME must (a
            // file symlink `notes.txt -> .env`). `real_rules_path` feeds the
            // content sniff below as well.
            std::string real_rules_path;
            IndexRefusal refusal = classify_path_for_index(rules_path);
            if (refusal == IndexRefusal::None)
            {
                if (!job.local_root.empty())
                {
                    refusal = classify_real_path_for_index(file_path, canonical_local_root, &real_rules_path);
                }
                else
                {
                    std::error_code real_ec;
                    const std::filesystem::path real = std::filesystem::weakly_canonical(file_path, real_ec);
                    real_rules_path = real_ec ? std::string() : kaarne::utf8_string(real.filename());
                    refusal = real_ec ? IndexRefusal::OutsideRoot : classify_path_for_index(real_rules_path);
                }
            }
            if (refusal != IndexRefusal::None)
            {
                const std::string why = refusal == IndexRefusal::Dotfile ? std::string("dot-prefixed path (hard dotfile rule)")
                    : refusal == IndexRefusal::Secret                    ? std::string("secrets denylist")
                                                                         : std::string("real location outside the repo root (link/junction resolved)");
                warn(file_path_str + ": refused — " + why + ", not indexed");
                not_indexed_why[loop_norm] = "refused: " + why;
                if (refusal != IndexRefusal::OutsideRoot && !retry)
                {
                    forget_refused_row(file_path_str);
                }
                processed(/*skipped=*/true);
                return false;
            }

            // Stat BEFORE read (Storage::FileStat's ordering rule): a
            // write racing this loop then leaves an older mtime next to
            // the newer content — read as stale later, which is the safe
            // direction. Stat failure just downgrades to nullopt
            // ("unknown"), never skips the file: indexing worked without
            // these columns for thirteen schema versions.
            std::optional<Storage::FileStat> stat;
            {
                std::error_code mtime_ec;
                std::error_code size_ec;
                const auto mtime = std::filesystem::last_write_time(file_path, mtime_ec);
                const auto size = std::filesystem::file_size(file_path, size_ec);
                if (!mtime_ec && !size_ec)
                {
                    stat = Storage::FileStat{
                        .mtime = static_cast<std::int64_t>(mtime.time_since_epoch().count()),
                        .size = static_cast<std::int64_t>(size),
                    };
                }
            }

            std::ifstream in(file_path, std::ios::binary);
            if (!in)
            {
                error("could not open " + file_path_str);
                std::error_code dir_ec;
                if (std::filesystem::is_directory(file_path, dir_ec))
                {
                    not_indexed_why[loop_norm] = "a folder now sits at its path"; // deterministic, never retried
                }
                else
                {
                    not_indexed_why[loop_norm] = retry ? "it could not be opened, also on a second try" : "it could not be opened";
                    transient_paths[loop_norm] = file_path;
                }
                processed(false);
                return false;
            }
            std::ostringstream buffer;
            buffer << in.rdbuf();
            in.close();
            const std::string content = buffer.str();
            if (is_denied_secret_content(rules_path, content) || (!real_rules_path.empty() && is_denied_secret_content(real_rules_path, content)))
            {
                // A sniff candidate (config.json, ...) carrying a token-
                // shaped key: dropped before index_file ever sees it.
                warn(file_path_str + ": refused — secrets denylist (token-shaped key), not indexed");
                not_indexed_why[loop_norm] = "refused: secrets denylist (token-shaped key)";
                if (!retry)
                {
                    forget_refused_row(file_path_str);
                }
                processed(/*skipped=*/true);
                return false;
            }

            const std::string resolved_language = job.language.empty() ? infer_language(file_path_str) : job.language;

            const auto db_guard = lock_db();

            // How deep this file is indexed. A declarations prefix wins
            // (longest-prefix); an explicit full prefix upgrades; with no
            // prefix the stored mode decides -- a file stored as
            // 'declarations' stays Declarations, so a job built without the
            // boundary config (auto-repair of an edited partial header) can
            // never re-read it as Full and store its bytes.
            const int prefix_depth = depth_for_stored_path(file_path_str, depth_prefixes);
            bool declarations = prefix_depth == 1;
            if (prefix_depth < 0)
            {
                auto stored_partial = Storage::path_is_partial(*job.db, file_path_str, job.repo_label);
                declarations = stored_partial.has_value() && *stored_partial;
            }
            if (declarations && !has_declarations_grammar(resolved_language))
            {
                // No declarations to keep (a text/markdown file that reached
                // the job under a partial prefix): not indexed, not an error.
                warn(file_path_str + ": no code grammar — a partial (declarations-only) boundary does not index it");
                not_indexed_why[loop_norm] = "no code grammar under a declarations-only boundary";
                processed(/*skipped=*/true);
                return false;
            }
            // This read is of a local disk, so a binary file (NUL byte) gets a row and no bytes.
            const Storage::IndexDepth depth = declarations ? Storage::IndexDepth::Declarations : Storage::IndexDepth::FullNoBinaryBytes;
            // index_file is an RW-hybrid -- runs whole,
            // inside one submit() job, under the same dispatch_mutex_
            // db_guard already holds for this file (inline mode: submit()
            // just runs it synchronously on this thread, same as the direct
            // call it replaces).
            auto result = submit_write([&](Storage::Database& db) {
                return Storage::index_file(db, job.repo_label, job.repo_label, file_path_str, resolved_language, content, stat, depth);
            });
            ++files_index_jobs_run;
            if (job.test_after_index_file)
            {
                job.test_after_index_file(files_index_jobs_run);
            }
            if (!result)
            {
                error(file_path_str + ": " + result.error().message);
                not_indexed_why[loop_norm] = (retry ? "indexing failed twice: " : "indexing failed: ") + result.error().message;
                transient_paths[loop_norm] = file_path;
                processed(false);
                return false;
            }
            indexed_now.insert(loop_norm);
            if (!result->gave_way.empty())
            {
                // index_file forgot a kept row at this path (other content now sits there)
                // -- said in every mode, the retry's too.
                job.registry->record_warning(job.task_id, result->gave_way);
            }

            if (result->analysis_mode == "text")
            {
                job.registry->record_warning(job.task_id, file_path_str + ": " + result->classification_why);
            }

            if (job.provider != nullptr)
            {
                // Low priority: background work must never make an
                // interactive High-priority request on the shared pool
                // wait behind it.
                //
                // The embed pass (embed_symbols, Embeddings.cpp) is a
                // clean three-phase shape (DB read, network call, DB
                // write), with the network phase (run_batches, up to 8
                // requests in parallel) touching
                // `db` not at all. embed_symbols takes an optional
                // mutex to release for exactly that phase — db_guard
                // above (this whole loop body's `lock_db()` — the SAME
                // dispatch_mutex_ every tool call/route serializes on,
                // not a lock private to this worker) is what gets
                // released, so a bulk background index no longer holds
                // the WHOLE server hostage for the duration of every
                // file's embedding HTTP round-trip. Safe because nothing
                // else in this loop iteration holds a reference into
                // `db` across the unlocked window — db_guard itself is
                // still the object protecting THIS call's db access; only
                // embed_symbols's own internal network phase temporarily
                // gives it up.
                auto embedded = Storage::embed_symbols(
                    *job.db, *job.provider, "code", 32, result->file_id, job.pool, /*high_priority=*/false, job.db_mutex,
                    /*note_unlocked_ms=*/{}, job.write_queue);
                if (!embedded)
                {
                    job.registry->record_error(job.task_id, file_path_str + " (embedding): " + embedded.error().message);
                }
            }

            processed(result->was_cached);
            return true;
        };

        for (const auto& file_path : job.files)
        {
            // Checked at the top of the loop, before touching this file —
            // cancellation is file-granular, never mid-file, so a
            // cancelled index is always a consistent prefix of the full
            // one (each file is already its own transaction, through the
            // Storage::Transaction guard inside index_file).
            if (job.cancel_token.stop_requested())
            {
                cancelled = true;
                break;
            }
            const std::string file_path_str = stored_path_for(file_path, job.local_root);
            job.registry->set_current_file(job.task_id, file_path_str);
            const std::string loop_norm = Storage::normalize_path(file_path_str);
            if (deferred_paths.contains(loop_norm))
            {
                job.registry->record_processed(job.task_id, /*skipped=*/true); // the next run decides this path
                continue;
            }
            reached_paths.insert(loop_norm);
            (void)index_one(file_path, /*retry=*/false);
        }

        // A RECORDED path the loop reached and could not store for a cause that may
        // be momentary (a file that could not be opened, an index_file error) is tried ONCE more, after the rest of the
        // loop and one 250 ms wait with no lock held: a kept file that came back unchanged and was held for a moment (an
        // editor, a branch switch, a virus scanner) then clears its record instead of losing its history. No state
        // is kept: a second failure gives way in the pass below.
        if (!cancelled && !job.cancel_token.stop_requested())
        {
            bool waited = false;
            for (const auto& kept : kept_rows)
            {
                const std::string norm = Storage::normalize_path(kept.path);
                const auto transient = transient_paths.find(norm);
                if (transient == transient_paths.end() || indexed_now.contains(norm) || moved_file_ids.contains(kept.file_id))
                {
                    continue;
                }
                if (!waited)
                {
                    waited = true;
                    if (job.test_before_retry)
                    {
                        job.test_before_retry();
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(250));
                }
                if (index_one(transient->second, /*retry=*/true))
                {
                    job.registry->record_warning(job.task_id, kept.path + ": indexed on a second try");
                }
            }
        }

        // A RECORDED row whose path the loop reached and did not store gives way --
        // forgotten with its record and its history, the state the tool reached before it kept missing rows (it forgot
        // the row at the keep run). One write job per row, re-checked inside it: still recorded under this id, and
        // ANYTHING still at the path (a file or a folder). Nothing there any more (gone again) or a
        // status error leaves the row kept and recorded. A cancelled run decides nothing here.
        if (!cancelled && !job.cancel_token.stop_requested())
        {
            for (const auto& kept : kept_rows)
            {
                const std::string norm = Storage::normalize_path(kept.path);
                if (!reached_paths.contains(norm) || indexed_now.contains(norm) || moved_file_ids.contains(kept.file_id))
                {
                    continue;
                }
                const std::filesystem::path at = kaarne::path_from_utf8(kept.path).is_absolute() || job.local_root.empty()
                    ? kaarne::path_from_utf8(kept.path)
                    : job.local_root / kaarne::path_from_utf8(kept.path);
                bool forgotten = false;
                std::expected<void, Error> gave = {};
                {
                    const auto db_guard = lock_db();
                    gave = submit_write([&](Storage::Database& db) -> std::expected<void, Error> {
                        auto still = Storage::kept_row_at(db, job.repo_label, kept.path);
                        if (!still)
                        {
                            return std::unexpected(still.error());
                        }
                        std::error_code status_ec;
                        const auto type = std::filesystem::status(at, status_ec).type();
                        const bool something_there = !status_ec && type != std::filesystem::file_type::not_found &&
                            type != std::filesystem::file_type::none && type != std::filesystem::file_type::unknown;
                        if (!*still || (*still)->file_id != kept.file_id || !something_there)
                        {
                            return {};
                        }
                        if (auto r = Storage::forget_deleted_file(db, kept.file_id); !r)
                        {
                            return std::unexpected(r.error());
                        }
                        forgotten = true;
                        return {};
                    });
                }
                if (!gave)
                {
                    job.registry->record_error(job.task_id, kept.path + " (kept row give-way): " + gave.error().message);
                    continue;
                }
                if (forgotten)
                {
                    moved_file_ids.insert(kept.file_id);
                    const auto why = not_indexed_why.find(norm);
                    job.registry->record_warning(job.task_id, kept.path + ": kept missing row forgotten (missing since " + kept.kept_at +
                                                                  ") -- what now sits at its path is not indexed by this run (" +
                                                                  (why != not_indexed_why.end() ? why->second : std::string("not indexed")) +
                                                                  "); its history is removed, as before R3");
                }
            }
        }

        // The question used to be asked BEFORE the file loop, so everything the loop did
        // -- indexing every walked file -- lay between the answer and the forget, and a destination that appeared
        // meanwhile was never seen (the row and its versions were forgotten while its file was on disk). Asked here,
        // the only work between the answer and a row's forget is the rest of the scan's own walk and the forgets of the
        // rows before it. Locks: move_candidate_query is one short write-queue read under the dispatch lock; the scan
        // (a bounded walk and bounded reads) runs with NO lock and inside NO transaction; each forget below is its own
        // short write transaction. WINDOW LEFT OPEN (no schema change can close it): a destination that appears after
        // the scan's walk has passed its folder and before that row's forget commits is not seen -- the filesystem is
        // not part of the SQLite transaction, so "look, then delete" cannot be one atomic step; closing it would need
        // stored state (a forgotten row kept restorable for a grace period). Pinned by the "window left open" test.
        if (!cancelled && job.move_candidates && !job.deletions.empty() && !job.cancel_token.stop_requested())
        {
            std::vector<Storage::TrackedFile> gone;
            for (const auto& deleted : job.deletions)
            {
                if (!moved_file_ids.contains(deleted.file_id) && !deferred_rows.contains(deleted.file_id) &&
                    Storage::disk_state(deleted.path, local_root_text) == Storage::DiskState::Gone)
                {
                    gone.push_back(deleted);
                }
            }
            if (!gone.empty())
            {
                std::expected<MoveCandidateQuery, Error> query = std::unexpected(Error{});
                {
                    const auto db_guard = lock_db();
                    query = submit_write([&](Storage::Database& db) { return move_candidate_query(db, job.repo_label, job.local_root, gone); });
                }
                MoveCandidateScan scan;
                if (!query)
                {
                    scan.complete = false;
                    scan.incomplete_reason = "the tracked files could not be read (" + query.error().message + ")";
                }
                else
                {
                    query->walked = job.files; // the walked source's input; the disk source ignores it
                    if (tracked_before_known)
                    {
                        for (const auto& path : indexed_now)
                        {
                            if (!tracked_before.contains(path))
                            {
                                query->created_by_run.insert(path);
                            }
                        }
                    }
                    scan = job.move_candidates(*query);
                }
                const UnfinishedSearchRule unfinished = unfinished_search_rule(); // see the header
                for (const auto& row : gone)
                {
                    if (const MoveCandidate* candidate = scan.for_file(row.file_id))
                    {
                        kept_as_moved[row.file_id] = KeptAsMoved{.candidate = *candidate, .incomplete_reason = {}};
                    }
                    else if (!scan.complete && unfinished == UnfinishedSearchRule::Keep)
                    {
                        kept_as_moved[row.file_id] = KeptAsMoved{.candidate = std::nullopt, .incomplete_reason = scan.incomplete_reason};
                    }
                    else if (!scan.complete)
                    {
                        unfinished_forgotten[row.file_id] = scan.incomplete_reason;
                    }
                }
            }
            if (job.test_after_move_scan)
            {
                job.test_after_move_scan();
            }
        }

        // Records for a row this run keeps and for a row the sweep kept (job.record_if_gone): one write
        // job per record -- the disk is read Gone and the row is matched on (file_id, path, content) in that same job
        // (Storage::record_kept), so a file back on disk, a moved row, a re-indexed row or a re-used id never gets one.
        const auto write_record = [&](const Storage::TrackedFile& row, const std::string& blob) {
            const auto db_guard = lock_db();
            bool back = false;
            auto recorded = submit_write([&](Storage::Database& db) -> std::expected<bool, Error> {
                if (Storage::disk_state(row.path, local_root_text) != Storage::DiskState::Gone)
                {
                    back = true;
                    return false;
                }
                return Storage::record_kept(db, row.file_id, row.path, blob);
            });
            if (!recorded)
            {
                job.registry->record_error(job.task_id, row.path + " (kept record): " + recorded.error().message);
            }
            else if (!*recorded && !recorded_ids.contains(row.file_id))
            {
                job.registry->record_warning(job.task_id, row.path + ": not recorded as kept -- " +
                                                              (back ? std::string("the file is back on disk") : std::string("the row changed since this run's list was made")));
            }
        };

        if (refused_rows_removed > 0)
        {
            // The one disclosure for the whole job (the per-file lines above
            // say "refused"; this says what happened to the rows).
            job.registry->record_warning(
                job.task_id,
                "removed " + std::to_string(refused_rows_removed) +
                    " tracked row(s) from the index: refused by the dot rule or the secrets denylist, never indexed by rule");
        }

        if (!cancelled)
        {
            for (const auto& deleted : job.deletions)
            {
                if (job.cancel_token.stop_requested())
                {
                    cancelled = true;
                    break;
                }

                if (moved_file_ids.contains(deleted.file_id))
                {
                    job.registry->record_processed(job.task_id, false); // its row moved: nothing to forget
                    continue;
                }
                if (const auto deferred = deferred_rows.find(deleted.file_id); deferred != deferred_rows.end())
                {
                    // Its move was not applied (the re-check failed): left exactly as it was for the next run.
                    job.registry->record_warning(job.task_id, deleted.path + ": not forgotten -- its move onto " + deferred->second +
                                                                  " was not applied in this run; the next run decides");
                    std::erase(job.scoped_dirty_paths, deleted.path);
                    job.registry->record_processed(job.task_id, /*skipped=*/true);
                    continue;
                }
                if (const auto kept = kept_as_moved.find(deleted.file_id); kept != kept_as_moved.end())
                {
                    // The row stays (missing), and so does its dirty mark; it is recorded.
                    job.registry->record_warning(job.task_id, deleted.path + ": not forgotten -- " + kept_text(deleted, kept->second));
                    const auto snapshot = snapshot_blob.find(deleted.file_id);
                    write_record(deleted, snapshot != snapshot_blob.end() ? snapshot->second : std::string());
                    std::erase(job.scoped_dirty_paths, deleted.path);
                    job.registry->record_processed(job.task_id, /*skipped=*/true);
                    continue;
                }
                job.registry->set_current_file(job.task_id, deleted.path + " (removing — no longer on disk)");
                const auto db_guard = lock_db();
                if (!may_forget(deleted))
                {
                    // Back on disk since the list was made, or its root went away: the row stays, and so does its dirty mark.
                    job.registry->record_warning(job.task_id, deleted.path + ": not forgotten — the disk does not say it is gone");
                    std::erase(job.scoped_dirty_paths, deleted.path);
                    job.registry->record_processed(job.task_id, /*skipped=*/true);
                    continue;
                }
                // This deletion is (file_id, path) as of when the list was made. Another run
                // may have moved that row since (an auto-rename move of a job queued earlier, a rename_path): the row at its new
                // place is a live file, not this deletion. The content is checked too, when the
                // list carried it -- a give-way that forgot the row and indexed other bytes at the same path can create a
                // fresh row under the SAME id (SQLite re-uses the highest file_id), and a re-indexed row is not this
                // deletion either. Read and forgotten in ONE write job, under this lock.
                std::string row_changed;
                auto removed = submit_write([&](Storage::Database& db) -> std::expected<void, Error> {
                    auto now = Storage::file_row_now(db, deleted.file_id);
                    if (!now)
                    {
                        return std::unexpected(now.error());
                    }
                    if (!now->has_value())
                    {
                        return {}; // already gone: nothing to forget
                    }
                    if ((*now)->path != deleted.path)
                    {
                        row_changed = "its row is now at " + (*now)->path + " (moved after this run's list was made)";
                        return {};
                    }
                    if (deleted.blob_id && (*now)->blob_id != *deleted.blob_id)
                    {
                        row_changed = "its row changed after this run's list was made (other content, or a new row at its path)";
                        return {};
                    }
                    return Storage::forget_deleted_file(db, deleted.file_id);
                });
                if (!removed)
                {
                    job.registry->record_error(job.task_id, deleted.path + " (cleanup): " + removed.error().message);
                    job.registry->record_processed(job.task_id, /*skipped=*/true);
                    continue;
                }
                if (!row_changed.empty())
                {
                    job.registry->record_warning(job.task_id, deleted.path + ": not forgotten -- " + row_changed);
                    job.registry->record_processed(job.task_id, /*skipped=*/true);
                    continue;
                }
                if (const auto unfinished = unfinished_forgotten.find(deleted.file_id); unfinished != unfinished_forgotten.end())
                {
                    // Rule = Remove: say why a row that may have moved is forgotten all the same.
                    job.registry->record_warning(job.task_id, deleted.path + ": forgotten -- the search for a moved copy did not finish (" +
                                                                  unfinished->second + "); as before R3, a missing row is not kept on incomplete evidence");
                }
                job.registry->record_processed(job.task_id, false);
            }
        }
        if (!cancelled)
        {
            for (const auto& row : job.record_if_gone) // the rows the sweep kept, with the content it saw
            {
                write_record(row, row.blob_id.value_or(std::string()));
            }
        }
        if (cancelled)
        {
            job.registry->mark_cancelled(job.task_id);
        }
        else
        {
            // Whole-repo recompute, not per-file: a declaration and its
            // definition can only be paired once both sides of the repo
            // are indexed, so this runs once at the end of a complete pass
            // rather than per file (see SymbolStore::resolve_entity_ids).
            // Kept as ONE acquisition/ONE submit() job (unlike the
            // edge-kind passes just below) — it is not a long hold,
            // so it is not re-chunked speculatively.
            // The whole resolve phase honours cancellation not only at its
            // coarse start/end but also between resolve_entity_ids and the
            // three edge-kind passes, and between their own per-file chunks,
            // per the "checked for cancellation once per file/deletion"
            // contract of DirectoryIndexJob.hpp.
            // `resolve_cancelled` tracks that: set after
            // resolve_entity_ids and threaded through each
            // resolve_edges_chunked call (which itself checks per chunk,
            // see its own comment below) so a cancel lands within one
            // chunk's worth of extra work instead of running every
            // remaining pass to completion first.
            bool resolve_cancelled = false;
            {
                const auto db_guard = lock_db();
                job.registry->set_current_file(job.task_id, "(resolving declaration/definition pairs)");
                // resolve_entity_ids is an RW-hybrid (a real prior
                // TOCTOU hazard) -- runs whole,
                // inside one submit() job.
                auto resolved = submit_write([&](Storage::Database& db) { return Storage::resolve_entity_ids(db, job.repo_label); });
                if (!resolved)
                {
                    job.registry->record_error(job.task_id, "resolve_entity_ids: " + resolved.error().message);
                }
            }
            if (job.cancel_token.stop_requested())
            {
                resolve_cancelled = true;
            }

            // The three edge-kind passes below
            // are NOT ONE submit_write() call each — the WHOLE repo's
            // clear-then-rederive for that kind, inside a SINGLE
            // Storage::Transaction (CallResolve.cpp's resolve_edges_
            // of_kind), would hold SQLite's real write lock for the whole
            // pass on a large repo, under two labels at once: the
            // resolve call's own and this file's own submit_write lambda's.
            // Every submit_write() call in this function reports that SAME
            // line as its label (it's the one textual `.submit(...)` call
            // site every closure passed through here shares), so a single
            // submit_write() wrapping an entire whole-repo resolve call
            // times that call's full duration under that label too. Chunking
            // ONLY inside CallResolve.cpp (Storage::resolve_call_edges,
            // still available and still used by every direct caller/test)
            // would have bounded the INNER Storage::Transaction but left
            // this OUTER submit_write() call just as long — the same
            // amount of work, just spread across more, shorter
            // transactions inside ONE WriteQueue job. Instead:
            // list the repo's file population once (its own small,
            // read-only submit_write call — cheap, no lock held for the
            // list itself beyond one SELECT), then call one of the
            // per-file wrappers (SymbolStore.hpp: resolve_call_edges_for_
            // file/_inherits_/_imports_) ONCE PER FILE, each its OWN
            // submit_write() job/Transaction — bounding both labels at
            // once, and (lock_db() reacquired fresh each iteration, same
            // per-file discipline the file-indexing loop above already
            // uses) yielding dispatch_mutex_ between files too, not just
            // the real SQLite write lock. The loop's own trailing yield/
            // throttled-sleep (so other writers get the lock)
            // is explained where it happens, below.
            // Returns false the moment a chunk observes
            // cancellation (checked at the TOP of each iteration, before
            // that file's own work starts -- same "before touching this
            // file" discipline the main index loop above uses), true once
            // every chunk has run. Callers thread this into
            // `resolve_cancelled` so a cancel here skips the remaining
            // edge-kind passes and the dirty-path clear/finish below,
            // going straight to mark_cancelled instead.
            const auto resolve_edges_chunked = [&job, &submit_write, &lock_db](
                                                    const char* progress_label, const char* error_prefix, auto resolve_for_file) -> bool {
                auto file_ids = submit_write([&](Storage::Database& db) { return Storage::list_symbol_file_ids(db, job.repo_label); });
                if (!file_ids)
                {
                    job.registry->record_error(job.task_id, std::string(error_prefix) + ": " + file_ids.error().message);
                    return true;
                }
                job.registry->set_current_file(job.task_id, progress_label);
                // A bare std::this_thread::yield() between every chunk
                // leaves occasional long failure streaks for
                // call_resolve_chunking_test.cpp's own cross-connection
                // probe (busy_timeout=0 every 50ms) on a large repo: many
                // short, genuinely bounded (well under
                // 200ms each, see symbol_current_*_idx in Schema.cpp)
                // chunks back-to-back with no REAL wall-clock gap between
                // them still add up to a long window a coarse, no-retry
                // external poller can miss entirely, even though the
                // SQLite write lock itself is released between every
                // chunk. A genuine sleep_for(1ms) after EVERY chunk closes
                // that gap but is far too expensive to run unconditionally:
                // Windows' default timer/scheduler granularity rounds a
                // "1ms" sleep up to its own tick (commonly ~15ms), so
                // sleeping after each of a repo's many small per-file
                // chunks makes the whole resolve pass many times slower.
                // Splitting
                // the difference: yield() (near-zero cost) after every
                // chunk, but a REAL sleep only when more than
                // kMaxGapBetweenRealSleeps has elapsed since the last one
                // -- bounds the real-sleep tax to roughly one Windows
                // tick per that interval (a few percent overhead even on
                // a huge repo) while still guaranteeing an actual
                // wall-clock gap comfortably more often than any
                // reasonable external poller's own interval (the test's
                // poller uses 50ms).
                constexpr auto kMaxGapBetweenRealSleeps = std::chrono::milliseconds(5);
                auto last_real_sleep = std::chrono::steady_clock::now();
                std::size_t chunks_processed = 0;
                for (const auto file_id : *file_ids)
                {
                    // Checked at the top of each chunk, before this file's
                    // own submit_write -- same "before touching this file"
                    // placement as the main index loop's check above, so a
                    // cancel here still leaves a consistent prefix of this
                    // pass rather than running every remaining file first.
                    if (job.cancel_token.stop_requested())
                    {
                        return false;
                    }

                    const auto db_guard = lock_db();
                    auto resolved = submit_write([&](Storage::Database& db) { return resolve_for_file(db, job.repo_label, file_id); });
                    if (!resolved)
                    {
                        job.registry->record_error(job.task_id, std::string(error_prefix) + ": " + resolved.error().message);
                    }
                    ++chunks_processed;
                    if (job.test_after_resolve_chunk)
                    {
                        job.test_after_resolve_chunk(chunks_processed);
                    }
                    const auto now = std::chrono::steady_clock::now();
                    if (now - last_real_sleep >= kMaxGapBetweenRealSleeps)
                    {
                        std::this_thread::sleep_for(std::chrono::milliseconds(2));
                        last_real_sleep = std::chrono::steady_clock::now();
                    }
                    else
                    {
                        std::this_thread::yield();
                    }
                }
                return true;
            };

            // resolve_entity_ids' sibling, same "whole-repo
            // recompute at the end of a complete pass" reasoning: a call
            // site can only be matched against symbols the repo doesn't
            // finish producing until every file has been indexed. Runs
            // after resolve_entity_ids specifically so a resolved call
            // edge that happens to land on a decl/def pair already has the
            // definition-preferring identity settled (moot in practice per
            // resolve_call_edges' own header comment, but keeps the
            // ordering honest regardless).
            if (!resolve_cancelled)
            {
                resolve_cancelled = !resolve_edges_chunked("(resolving call edges)", "resolve_call_edges", Storage::resolve_call_edges_for_file);
            }

            // Same ordering reasoning as resolve_call_edges
            // just above: runs after both resolve_entity_ids and
            // resolve_call_edges, its own repo-scoped pass over the
            // unresolved 'inherits' edges index_file wrote.
            if (!resolve_cancelled)
            {
                resolve_cancelled =
                    !resolve_edges_chunked("(resolving inherits edges)", "resolve_inherits_edges", Storage::resolve_inherits_edges_for_file);
            }

            // Same ordering reasoning as resolve_call_edges/
            // resolve_inherits_edges above: its own repo-scoped pass over the
            // unresolved 'imports' edges index_file wrote (Java only).
            if (!resolve_cancelled)
            {
                resolve_cancelled = !resolve_edges_chunked("(resolving import edges)", "resolve_import_edges", Storage::resolve_import_edges_for_file);
            }

            // Drain trigger: a complete pass
            // settles the repo's whole dirty set; a scoped auto-repair
            // job settles exactly the marks it drained (see
            // scoped_dirty_paths' own comment). Deliberately NOT on the
            // cancelled path: a cancelled job is a consistent prefix, and
            // unprocessed marks must survive it.
            // clear_dirty_paths/
            // clear_dirty_paths_list are plain W sites — routed through
            // job.write_queue (Server::write_queue_, the same connection
            // job.db already points at) when one is set; direct-call tests
            // that build a DirectoryIndexJob by hand (job.write_queue left
            // nullptr, same convention as job.db_mutex above) fall back to
            // calling Storage directly.
            // One db_guard acquisition for this one bounded call — same
            // discipline resolve_entity_ids above uses, restored here as
            // its own scope now that the edge-kind passes just above
            // manage their own per-file db_guard instead of sharing this
            // one across the whole else-block the way the earlier code did.
            // A resolve-phase cancel (resolve_cancelled,
            // set above) takes the SAME mark_cancelled path the file/
            // deletion loops' own `cancelled` takes -- deliberately NOT
            // clearing dirty marks or calling finish(), for the identical
            // reason the comment above this block already gives: a
            // cancelled job is a consistent prefix, and unprocessed marks
            // (here: the edge-kind passes this cancel skipped the rest of)
            // must survive it so a later pass redoes them.
            if (resolve_cancelled)
            {
                job.registry->mark_cancelled(job.task_id);
            }
            else
            {
                {
                    const auto db_guard = lock_db();
                    if (!scoped_dirty)
                    {
                        auto cleared = job.write_queue != nullptr
                            ? job.write_queue->submit([&](Storage::Database& wq_db) { return Storage::clear_dirty_paths(wq_db, job.repo_label); }).get()
                            : Storage::clear_dirty_paths(*job.db, job.repo_label);
                        if (!cleared)
                        {
                            job.registry->record_error(job.task_id, "clear_dirty_paths: " + cleared.error().message);
                        }
                    }
                    else
                    {
                        auto cleared = job.write_queue != nullptr
                            ? job.write_queue
                                  ->submit([&](Storage::Database& wq_db) {
                                      return Storage::clear_dirty_paths_list(wq_db, job.repo_label, job.scoped_dirty_paths);
                                  })
                                  .get()
                            : Storage::clear_dirty_paths_list(*job.db, job.repo_label, job.scoped_dirty_paths);
                        if (!cleared)
                        {
                            job.registry->record_error(job.task_id, "clear_dirty_paths_list: " + cleared.error().message);
                        }
                    }
                }

                job.registry->finish(job.task_id);
            }
        }
    }

    // See DirectoryIndexJob.hpp. The per-file rules are run_directory_index's own,
    // without the registry, the write queue and the embedding (the caller is a job batch on the writer connection).
    namespace
    {
        // One file of a forced re-index, read and classified by force_reindex_files' per-file rules: `skipped` holds the
        // warning of a file that is not re-indexed; otherwise the arguments index_file gets. The one copy
        // of these rules -- force_reindex_files (APPLY) and rename_symbols_forecaster (--measure) both read it.
        struct ForcedReindexFile
        {
            std::optional<std::string> skipped;
            std::string file_path_str;
            std::string language;
            std::string content;
            std::optional<Storage::FileStat> stat;
            Storage::IndexDepth depth = Storage::IndexDepth::FullNoBinaryBytes;
        };

        struct ForcedReindexRoot
        {
            std::filesystem::path canonical_local_root;
            DepthPrefixes depth_prefixes;

            explicit ForcedReindexRoot(const std::filesystem::path& local_root)
                : canonical_local_root(local_root.empty() ? std::filesystem::path() : canonical_rules_root(local_root)),
                  depth_prefixes(local_root.empty() ? DepthPrefixes{} : resolve_depth_prefixes_for_repo(local_root))
            {
            }
        };

        [[nodiscard]] ForcedReindexFile prepare_forced_reindex_file(Storage::Database& db, const std::string& repo_label,
                                                                    const std::filesystem::path& local_root, const ForcedReindexRoot& root,
                                                                    const std::string& stored)
        {
            ForcedReindexFile out;
            const std::filesystem::path relative = kaarne::path_from_utf8(stored);
            const std::filesystem::path file_path = relative.is_absolute() || local_root.empty() ? relative : local_root / relative;
            out.file_path_str = stored_path_for(file_path, local_root);
            const std::string& file_path_str = out.file_path_str;
            const std::string rules_path = kaarne::path_from_utf8(file_path_str).is_absolute() ? kaarne::utf8_string(file_path.filename()) : file_path_str;
            std::string real_rules_path;
            IndexRefusal refusal = classify_path_for_index(rules_path);
            if (refusal == IndexRefusal::None && !local_root.empty())
            {
                refusal = classify_real_path_for_index(file_path, root.canonical_local_root, &real_rules_path);
            }
            if (refusal != IndexRefusal::None)
            {
                out.skipped = file_path_str + ": refused by the index rules, not re-indexed (its row is kept)";
                return out;
            }
            {
                std::error_code mtime_ec;
                std::error_code size_ec;
                const auto mtime = std::filesystem::last_write_time(file_path, mtime_ec);
                const auto size = std::filesystem::file_size(file_path, size_ec);
                if (!mtime_ec && !size_ec)
                {
                    out.stat = Storage::FileStat{.mtime = static_cast<std::int64_t>(mtime.time_since_epoch().count()), .size = static_cast<std::int64_t>(size)};
                }
            }
            std::ifstream in(file_path, std::ios::binary);
            if (!in)
            {
                out.skipped = "could not open " + file_path_str + ", not re-indexed (its row is kept)";
                return out;
            }
            std::ostringstream buffer;
            buffer << in.rdbuf();
            out.content = buffer.str();
            if (is_denied_secret_content(rules_path, out.content) || (!real_rules_path.empty() && is_denied_secret_content(real_rules_path, out.content)))
            {
                out.skipped = file_path_str + ": refused by the secrets denylist (token-shaped key), not re-indexed (its row is kept)";
                return out;
            }
            out.language = infer_language(file_path_str);
            const int prefix_depth = depth_for_stored_path(file_path_str, root.depth_prefixes);
            bool declarations = prefix_depth == 1;
            if (prefix_depth < 0)
            {
                auto stored_partial = Storage::path_is_partial(db, file_path_str, repo_label);
                declarations = stored_partial.has_value() && *stored_partial;
            }
            if (declarations && !has_declarations_grammar(out.language))
            {
                out.skipped = file_path_str + ": no code grammar under a partial boundary, not re-indexed";
                return out;
            }
            out.depth = declarations ? Storage::IndexDepth::Declarations : Storage::IndexDepth::FullNoBinaryBytes;
            return out;
        }
    } // namespace

    std::expected<ForcedReindexResult, Error> force_reindex_files(Storage::Database& db, const ForcedReindex& request)
    {
        ForcedReindexResult result;
        const ForcedReindexRoot root(request.local_root);
        for (const auto& stored : request.stored_paths)
        {
            const ForcedReindexFile file = prepare_forced_reindex_file(db, request.repo_label, request.local_root, root, stored);
            if (file.skipped)
            {
                ++result.skipped;
                result.warnings.push_back(*file.skipped);
                continue;
            }
            // The force: without the extraction row of this exact content, index_file re-parses and writes the symbol
            // ids of the path it is given (they hash it), instead of the cache hit that would keep the old ones.
            if (auto dropped = Storage::forget_extraction_cache(db, kaarne::sha256_hex(file.content)); !dropped)
            {
                return std::unexpected(dropped.error());
            }
            auto indexed = Storage::index_file(db, request.repo_label, request.repo_label, file.file_path_str, file.language, file.content, file.stat,
                                               file.depth);
            if (!indexed)
            {
                return std::unexpected(Error{.code = indexed.error().code, .message = file.file_path_str + ": " + indexed.error().message});
            }
            ++result.indexed;
        }
        return result;
    }

    Storage::RenameSymbolsForecaster rename_symbols_forecaster()
    {
        return [](Storage::Database& db, const std::string& repo, const std::string& local_root,
                  const std::string& stored_path) -> std::expected<Storage::ForcedReindexForecast, Error> {
            const std::filesystem::path root_path = kaarne::path_from_utf8(local_root);
            ForcedReindexFile file = prepare_forced_reindex_file(db, repo, root_path, ForcedReindexRoot(root_path), stored_path);
            return Storage::ForcedReindexForecast{
                .skipped = std::move(file.skipped), .language = std::move(file.language), .depth = file.depth, .content = std::move(file.content)};
        };
    }

    std::expected<std::optional<std::string>, Error> resolve_repo_chunk(
        Storage::Database& db, std::string_view repo_label, const std::string& cursor, std::size_t max_files)
    {
        if (cursor.empty())
        {
            if (auto resolved = Storage::resolve_entity_ids(db, repo_label); !resolved)
            {
                return std::unexpected(resolved.error());
            }
            return std::optional<std::string>("calls:0");
        }
        const auto colon = cursor.find(':');
        const std::string kind = colon == std::string::npos ? cursor : cursor.substr(0, colon);
        std::size_t begin = 0;
        try
        {
            begin = colon == std::string::npos ? 0 : static_cast<std::size_t>(std::stoull(cursor.substr(colon + 1)));
        }
        catch (const std::exception&)
        {
            return std::unexpected(Error{.code = 0, .message = "resolve_repo_chunk: unreadable cursor \"" + cursor + "\""});
        }
        std::function<std::expected<std::size_t, Error>(Storage::Database&, std::int64_t)> resolve_for_file;
        std::string next_kind;
        if (kind == "calls")
        {
            resolve_for_file = [repo_label](Storage::Database& conn, std::int64_t id) { return Storage::resolve_call_edges_for_file(conn, repo_label, id); };
            next_kind = "inherits";
        }
        else if (kind == "inherits")
        {
            resolve_for_file = [repo_label](Storage::Database& conn, std::int64_t id) { return Storage::resolve_inherits_edges_for_file(conn, repo_label, id); };
            next_kind = "imports";
        }
        else if (kind == "imports")
        {
            resolve_for_file = [repo_label](Storage::Database& conn, std::int64_t id) { return Storage::resolve_import_edges_for_file(conn, repo_label, id); };
        }
        else
        {
            return std::unexpected(Error{.code = 0, .message = "resolve_repo_chunk: unknown pass \"" + kind + "\""});
        }
        auto file_ids = Storage::list_symbol_file_ids(db, repo_label);
        if (!file_ids)
        {
            return std::unexpected(file_ids.error());
        }
        const std::size_t end = std::min(file_ids->size(), begin + std::max<std::size_t>(max_files, 1));
        for (std::size_t i = begin; i < end; ++i)
        {
            if (auto resolved = resolve_for_file(db, (*file_ids)[i]); !resolved)
            {
                return std::unexpected(resolved.error());
            }
        }
        if (end < file_ids->size())
        {
            return std::optional<std::string>(kind + ":" + std::to_string(end));
        }
        if (next_kind.empty())
        {
            return std::optional<std::string>{};
        }
        return std::optional<std::string>(next_kind + ":0");
    }

    Storage::RenamePathIndexer rename_path_indexer()
    {
        Storage::RenamePathIndexer indexer;
        indexer.reindex = [](Storage::Database& db, const std::string& repo, const std::string& local_root,
                             const std::vector<std::string>& paths) -> std::expected<void, Error> {
            auto done = force_reindex_files(db, ForcedReindex{.repo_label = repo, .local_root = kaarne::path_from_utf8(local_root), .stored_paths = paths});
            if (!done)
            {
                return std::unexpected(done.error());
            }
            return {};
        };
        indexer.resolve = [](Storage::Database& db, const std::string& repo, const std::string& cursor) {
            return resolve_repo_chunk(db, repo, cursor, static_cast<std::size_t>(Storage::kRenamePathResolveChunk));
        };
        return indexer;
    }
} // namespace kaarne::Indexing
