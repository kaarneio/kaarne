// SPDX-License-Identifier: AGPL-3.0-or-later
// See RenameSymbols.hpp.
#include "kaarne/Storage/RenameSymbols.hpp"

#include "kaarne/Hash.hpp"
#include "kaarne/Storage/Statement.hpp"
#include "kaarne/Storage/WorkspaceStore.hpp"
#include "kaarne/Utf8Path.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <system_error>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace kaarne::Storage
{
    namespace
    {
        [[nodiscard]] Error symbols_error(std::string message)
        {
            return Error{.code = 0, .message = "rename_symbols: " + std::move(message)};
        }

        [[nodiscard]] std::string utc_now()
        {
            return std::format("{:%Y-%m-%d %H:%M:%S}", std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now()));
        }

        [[nodiscard]] bool is_identifier_char(char c)
        {
            return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
        }

        [[nodiscard]] std::string_view trim_separator(std::string_view text)
        {
            while (!text.empty() && (text.back() == ':' || text.back() == '.' || text.back() == '/'))
            {
                text.remove_suffix(1);
            }
            return text;
        }

        // Every way a map entry can be wrong; "" = fine.
        [[nodiscard]] std::string map_entry_problem(const std::string& key, const std::string& value)
        {
            if (key.empty() || value.empty())
            {
                return "\"" + key + "\" -> \"" + value + "\": both sides must be non-empty";
            }
            if (key == value)
            {
                return "\"" + key + "\" maps to itself";
            }
            return {};
        }

        [[nodiscard]] nlohmann::json name_map_json(const QualifiedNameMap& map)
        {
            nlohmann::json out = nlohmann::json::object();
            for (const auto& [from, to] : map)
            {
                out[from] = to;
            }
            return out;
        }

        // ---- the rows ----------------------------------------------------------------------------------------

        struct RepoInfo
        {
            std::string label; // root_path: the id seed, and what the holds and index_file are keyed by
            std::int64_t repo_id = 0;
            std::optional<std::int64_t> workspace_id;
            std::string local_root;
        };

        [[nodiscard]] std::expected<RepoInfo, Error> repo_info(Database& db, const std::string& name)
        {
            auto found = find_repo_by_seed_or_name(db, name);
            if (!found)
            {
                return std::unexpected(found.error());
            }
            if (!*found)
            {
                return std::unexpected(symbols_error("no repo \"" + name + "\" is indexed"));
            }
            RepoInfo info{.label = (*found)->root_path, .repo_id = (*found)->repo_id, .workspace_id = (*found)->workspace_id};
            auto stmt = Statement::create(db, "SELECT local_root FROM repo WHERE repo_id = ?1");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, info.repo_id); !r)
            {
                return std::unexpected(r.error());
            }
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            info.local_root = (*row && !stmt->column_is_null(0)) ? stmt->column_text(0) : std::string{};
            return info;
        }

        [[nodiscard]] std::expected<RepoInfo, Error> repo_with_root(Database& db, const std::string& name)
        {
            auto info = repo_info(db, name);
            if (info && info->local_root.empty())
            {
                return std::unexpected(symbols_error("repo \"" + name +
                                                     "\" has no recorded local root on this machine (its rows came from another machine's ingest): "
                                                     "its files cannot be read"));
            }
            return info;
        }

        struct FileRow
        {
            std::int64_t file_id = 0;
            std::string path;
            std::string blob_id; // file_state.blob_id; "" = none stored
        };

        [[nodiscard]] std::expected<std::vector<FileRow>, Error> file_rows(Database& db, std::int64_t repo_id, std::int64_t after, int limit)
        {
            std::string sql = "SELECT f.file_id, f.path, COALESCE(s.blob_id, '') FROM file f LEFT JOIN file_state s ON s.file_id = f.file_id "
                              "WHERE f.repo_id = ?1 AND f.file_id > ?2 ORDER BY f.file_id";
            if (limit > 0)
            {
                sql += " LIMIT " + std::to_string(limit);
            }
            auto stmt = Statement::create(db, sql);
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, repo_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = stmt->bind(2, after); !r)
            {
                return std::unexpected(r.error());
            }
            std::vector<FileRow> rows;
            for (;;)
            {
                auto row = stmt->step();
                if (!row)
                {
                    return std::unexpected(row.error());
                }
                if (!*row)
                {
                    return rows;
                }
                rows.push_back(FileRow{.file_id = stmt->column_int64(0), .path = stmt->column_text(1), .blob_id = stmt->column_text(2)});
            }
        }

        enum class DiskState
        {
            missing,
            unchanged,
            changed,
        };

        [[nodiscard]] std::filesystem::path disk_path(const std::string& local_root, const std::string& stored)
        {
            const std::filesystem::path relative = kaarne::path_from_utf8(stored);
            return relative.is_absolute() ? relative : kaarne::path_from_utf8(local_root) / relative;
        }

        // The file on disk against its stored blob (the sha256 of the content index_file stored).
        [[nodiscard]] DiskState disk_state(const std::string& local_root, const FileRow& row)
        {
            const auto path = disk_path(local_root, row.path);
            std::error_code ec;
            if (!std::filesystem::is_regular_file(path, ec) || ec)
            {
                return DiskState::missing;
            }
            std::ifstream in(path, std::ios::binary);
            if (!in)
            {
                return DiskState::missing;
            }
            std::ostringstream buffer;
            buffer << in.rdbuf();
            return kaarne::sha256_hex(buffer.str()) == row.blob_id ? DiskState::unchanged : DiskState::changed;
        }

        // APPLY's check_root refusal (and --measure's reading of it): the repo has file rows and none of them is under
        // its local root (C3 step 4's re-root has not run yet).
        [[nodiscard]] bool no_file_under_root(const std::string& local_root, const std::vector<FileRow>& rows)
        {
            std::error_code ec;
            return !rows.empty() &&
                   std::none_of(rows.begin(), rows.end(), [&](const FileRow& row) { return std::filesystem::exists(disk_path(local_root, row.path), ec); });
        }

        struct CurrentSymbol
        {
            std::string symbol_id;
            std::int64_t file_id = 0;
            std::string path;
            std::string kind;
            std::string qualified_name;
            std::int64_t start_byte = 0;
        };

        [[nodiscard]] std::expected<std::vector<CurrentSymbol>, Error> current_symbols(Database& db, std::int64_t repo_id)
        {
            auto stmt = Statement::create(db, "SELECT sc.symbol_id, sc.file_id, sc.path, sc.kind, COALESCE(sc.qualified_name, ''), sc.start_byte "
                                              "FROM symbol_current sc JOIN file f ON f.file_id = sc.file_id WHERE f.repo_id = ?1 "
                                              "ORDER BY sc.file_id, sc.start_byte, sc.symbol_id");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, repo_id); !r)
            {
                return std::unexpected(r.error());
            }
            std::vector<CurrentSymbol> out;
            for (;;)
            {
                auto row = stmt->step();
                if (!row)
                {
                    return std::unexpected(row.error());
                }
                if (!*row)
                {
                    return out;
                }
                out.push_back(CurrentSymbol{.symbol_id = stmt->column_text(0),
                                            .file_id = stmt->column_int64(1),
                                            .path = stmt->column_text(2),
                                            .kind = stmt->column_text(3),
                                            .qualified_name = stmt->column_text(4),
                                            .start_byte = stmt->column_int64(5)});
            }
        }

        // Every id a rename job carried something to (rename_map symbol_id new_value): one read for a whole check.
        [[nodiscard]] std::expected<std::unordered_set<std::string>, Error> carried_to_ids(Database& db)
        {
            auto stmt = Statement::create(db, "SELECT new_value FROM rename_map WHERE kind = 'symbol_id'");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            std::unordered_set<std::string> out;
            for (;;)
            {
                auto row = stmt->step();
                if (!row)
                {
                    return std::unexpected(row.error());
                }
                if (!*row)
                {
                    return out;
                }
                out.insert(stmt->column_text(0));
            }
        }

        struct AlreadyNew
        {
            CurrentSymbol symbol;
            std::string old_name;
        };

        [[nodiscard]] std::string history_key(const std::string& path, const std::string& kind, const std::string& name)
        {
            return path + '\n' + kind + '\n' + name;
        }

        // See RenameSymbols.hpp ("alreadyNew"): the trace an ordinary index of a renamed file leaves.
        [[nodiscard]] std::expected<std::vector<AlreadyNew>, Error> already_new(Database& db, const RepoInfo& repo, const std::vector<CurrentSymbol>& symbols,
                                                                                const QualifiedNameMap& map, const std::unordered_set<std::string>& carried)
        {
            const QualifiedNameMap reverse = reversed_name_map(map);
            // A file that still holds the old spelling as a current symbol has not been renamed under it (Brand.hpp spells
            // both namespaces today; a reopened namespace's position-disambiguated ids leave non-current history rows of the
            // old name behind on every edit): no candidate there.
            std::unordered_set<std::string> current_keys;
            for (const auto& symbol : symbols)
            {
                current_keys.insert(history_key(symbol.path, symbol.kind, symbol.qualified_name));
            }
            std::unordered_map<std::string, std::vector<std::size_t>> candidates; // history key (old spelling) -> symbols
            for (std::size_t i = 0; i < symbols.size(); ++i)
            {
                const auto& symbol = symbols[i];
                const std::string old_name = map_symbol_name(symbol.qualified_name, reverse);
                if (old_name != symbol.qualified_name && !carried.contains(symbol.symbol_id) &&
                    !current_keys.contains(history_key(symbol.path, symbol.kind, old_name)))
                {
                    candidates[history_key(symbol.path, symbol.kind, old_name)].push_back(i);
                }
            }
            std::vector<AlreadyNew> out;
            if (candidates.empty())
            {
                return out;
            }
            auto stmt = Statement::create(db, "SELECT h.path, h.kind, COALESCE(h.qualified_name, '') FROM symbol h WHERE h.repo_id = ?1 AND "
                                              "NOT EXISTS (SELECT 1 FROM symbol_current c WHERE c.symbol_id = h.symbol_id)");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, repo.repo_id); !r)
            {
                return std::unexpected(r.error());
            }
            std::set<std::size_t> hit;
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
                const auto found = candidates.find(history_key(stmt->column_text(0), stmt->column_text(1), stmt->column_text(2)));
                if (found != candidates.end())
                {
                    hit.insert(found->second.begin(), found->second.end());
                }
            }
            for (const std::size_t i : hit)
            {
                out.push_back(AlreadyNew{.symbol = symbols[i], .old_name = map_symbol_name(symbols[i].qualified_name, reverse)});
            }
            return out;
        }

        [[nodiscard]] nlohmann::json already_new_json(const std::vector<AlreadyNew>& rows, std::size_t room)
        {
            nlohmann::json out = nlohmann::json::array();
            for (const auto& row : rows)
            {
                if (out.size() >= room)
                {
                    break;
                }
                out.push_back(nlohmann::json{{"path", row.symbol.path},
                                             {"kind", row.symbol.kind},
                                             {"qualifiedName", row.symbol.qualified_name},
                                             {"oldName", row.old_name},
                                             {"symbolId", row.symbol.symbol_id}});
            }
            return out;
        }

        struct LinkRow
        {
            std::string table;
            std::string owner;
            std::string target_id;
            std::string relation;
        };

        [[nodiscard]] std::expected<std::vector<LinkRow>, Error> symbol_links(Database& db)
        {
            auto stmt = Statement::create(db, "SELECT 'work_link', owner_kind || ':' || owner_id, target_id, relation FROM work_link WHERE target_kind = 'symbol' "
                                              "UNION ALL SELECT 'memory_link', memory_id, target_id, relation FROM memory_link WHERE target_kind = 'symbol' "
                                              "ORDER BY 1, 2, 3");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            std::vector<LinkRow> out;
            for (;;)
            {
                auto row = stmt->step();
                if (!row)
                {
                    return std::unexpected(row.error());
                }
                if (!*row)
                {
                    return out;
                }
                out.push_back(LinkRow{.table = stmt->column_text(0), .owner = stmt->column_text(1), .target_id = stmt->column_text(2),
                                      .relation = stmt->column_text(3)});
            }
        }

        // Repos NOT in the job that hold current symbols the map renames (a repo the C3 list missed keeps them unpaired).
        [[nodiscard]] std::expected<nlohmann::json, Error> repos_outside_job(Database& db, const std::set<std::int64_t>& in_job, const QualifiedNameMap& map)
        {
            if (map.empty())
            {
                return nlohmann::json::array();
            }
            std::string sql = "SELECT r.repo_id, r.root_path, COALESCE(sc.qualified_name, '') FROM symbol_current sc JOIN file f ON f.file_id = sc.file_id "
                              "JOIN repo r ON r.repo_id = f.repo_id WHERE ";
            for (std::size_t i = 0; i < map.size(); ++i)
            {
                sql += (i == 0 ? "" : " OR ") + std::string("instr(sc.qualified_name, ?") + std::to_string(i + 1) + ") > 0";
            }
            auto stmt = Statement::create(db, sql);
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            std::vector<std::string> keys;
            for (const auto& entry : map)
            {
                keys.push_back(std::string(trim_separator(entry.first)).empty() ? entry.first : std::string(trim_separator(entry.first)));
            }
            for (std::size_t i = 0; i < keys.size(); ++i)
            {
                if (auto r = stmt->bind(static_cast<int>(i + 1), std::string_view(keys[i])); !r)
                {
                    return std::unexpected(r.error());
                }
            }
            std::map<std::string, std::int64_t> counts;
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
                if (in_job.contains(stmt->column_int64(0)))
                {
                    continue;
                }
                const std::string name = stmt->column_text(2);
                if (map_symbol_name(name, map) != name)
                {
                    ++counts[stmt->column_text(1)];
                }
            }
            nlohmann::json out = nlohmann::json::array();
            for (const auto& [repo, count] : counts)
            {
                out.push_back(nlohmann::json{{"repo", repo}, {"mappedSymbols", count}});
            }
            return out;
        }

        [[nodiscard]] std::expected<RenameSymbolsParams, Error> context_params(const JobContext& context)
        {
            return parse_rename_symbols_params(context.params_json);
        }

        // "<repo index>:<after file_id>" (reindex) or "<repo index>|<resolver cursor>" (resolve); "" = 0 and "".
        [[nodiscard]] std::expected<std::pair<std::size_t, std::string>, Error> split_cursor(const std::string& cursor, char separator)
        {
            if (cursor.empty())
            {
                return std::pair<std::size_t, std::string>{0, std::string{}};
            }
            const auto at = cursor.find(separator);
            try
            {
                const std::size_t index = static_cast<std::size_t>(std::stoull(cursor.substr(0, at)));
                return std::pair<std::size_t, std::string>{index, at == std::string::npos ? std::string{} : cursor.substr(at + 1)};
            }
            catch (const std::exception&)
            {
                return std::unexpected(symbols_error("unreadable cursor \"" + cursor + "\""));
            }
        }

        // ---- the report ------------------------------------------------------------------------------------------

        constexpr std::string_view kSymbolRule =
            "each re-indexed file's symbols that disappear are paired with the ones that appear: same kind, same qualified name after "
            "qualifiedNameMap (every key at an identifier boundary; a key ending in a separator also maps the bare name), the n-th with "
            "the n-th in file order -- only when both sides hold the same number of them; one rename_map row (kind symbol_id) per pair, "
            "in the file's own re-index transaction. Memory and work links are not rewritten: their readers follow the pairs. An "
            "unpaired old symbol's links are not carried; nothing is paired by a guess";

        // The job's report, its "symbols" section changed by `change` (created when absent), inside the caller's transaction.
        template <typename Change>
        [[nodiscard]] std::expected<void, Error> update_symbols_section(Database& db, const std::string& job_id, const QualifiedNameMap& map, Change change)
        {
            auto job = get_job(db, job_id);
            if (!job)
            {
                return std::unexpected(job.error());
            }
            if (!*job)
            {
                return std::unexpected(symbols_error("job " + job_id + " has no row: the symbol report is not written"));
            }
            auto report = nlohmann::json::parse((*job)->report_json.empty() ? std::string("{}") : (*job)->report_json, nullptr, false);
            nlohmann::json section = report.is_object() && report.contains("symbols") && report["symbols"].is_object() ? report["symbols"] : nlohmann::json{};
            if (section.is_null())
            {
                section = nlohmann::json{{"qualifiedNameMap", name_map_json(map)},
                                         {"filesReindexed", 0},
                                         {"paired", 0},
                                         {"unpairedOld", 0},
                                         {"unpairedNew", 0},
                                         {"unpaired", nlohmann::json::array()},
                                         {"unpairedListedCap", kRenameSymbolsListed},
                                         {"perRepo", nlohmann::json::object()},
                                         {"rule", kSymbolRule}};
            }
            change(section);
            auto written = set_job_report_section(db, job_id, "symbols", section.dump());
            if (!written)
            {
                return std::unexpected(written.error());
            }
            if (!*written)
            {
                return std::unexpected(symbols_error("job " + job_id + " is not running: its symbol report is not written"));
            }
            return {};
        }

        void bump(nlohmann::json& object, const char* key, std::int64_t by)
        {
            object[key] = object.value(key, std::int64_t{0}) + by;
        }

        // The hook index_file calls for one re-indexed file of `repo` (inside its transaction): the pairs as rename_map
        // rows, the counts and the unpaired symbols into the report. A batch run again after a crash re-indexes files
        // whose ids are already the new ones (their blob equals the disk): nothing is re-indexed, nothing written twice.
        [[nodiscard]] SymbolCarryHook carry_hook(const std::string& job_id, const QualifiedNameMap& map, const RepoInfo& repo)
        {
            return [job_id, map, label = repo.label, workspace_id = repo.workspace_id](Database& db, const SymbolCarryFile& file) -> std::expected<void, Error> {
                const SymbolPairing pairing = pair_symbols_in_place(file.before, file.after, map);
                const std::string now = utc_now();
                for (const auto& [old_id, new_id] : pairing.pairs)
                {
                    auto added = add_rename(db, RenameMapEntry{.kind = "symbol_id",
                                                               .old_value = old_id,
                                                               .new_value = new_id,
                                                               .workspace_id = workspace_id,
                                                               .repo_id = file.repo_id,
                                                               .job_id = job_id,
                                                               .created_at = now});
                    if (!added)
                    {
                        return std::unexpected(added.error());
                    }
                }
                return update_symbols_section(db, job_id, map, [&](nlohmann::json& section) {
                    bump(section, "filesReindexed", 1);
                    auto& per_repo = section["perRepo"][label];
                    if (!per_repo.is_object())
                    {
                        per_repo = nlohmann::json{{"filesReindexed", 0}, {"unpairedOld", 0}, {"unpairedNew", 0}};
                    }
                    bump(per_repo, "filesReindexed", 1);
                    auto& listed = section["unpaired"];
                    for (const auto& unpaired : pairing.unpaired)
                    {
                        const char* counter = unpaired.old_side ? "unpairedOld" : "unpairedNew";
                        bump(section, counter, 1);
                        bump(per_repo, counter, 1);
                        if (listed.size() < kRenameSymbolsListed)
                        {
                            listed.push_back(nlohmann::json{{"repo", label},
                                                            {"path", file.path},
                                                            {"side", unpaired.old_side ? "old" : "new"},
                                                            {"kind", unpaired.symbol.kind},
                                                            {"qualifiedName", unpaired.symbol.qualified_name},
                                                            {"symbolId", unpaired.symbol.symbol_id},
                                                            {"reason", unpaired.reason}});
                        }
                    }
                });
            };
        }

        // ---- the phases ------------------------------------------------------------------------------------------

        // Read-only: each repo resolves, has a local root, and a repo with rows has at least one of its files there (the
        // re-root of C3 step 4 must come first: this job reads the files from repo.local_root).
        [[nodiscard]] std::expected<std::optional<std::string>, Error> check_root(Database& db, const JobContext& context, const std::string&)
        {
            auto params = context_params(context);
            if (!params)
            {
                return std::unexpected(params.error());
            }
            for (const auto& name : params->repos)
            {
                auto repo = repo_with_root(db, name);
                if (!repo)
                {
                    return std::unexpected(repo.error());
                }
                auto rows = file_rows(db, repo->repo_id, 0, 0);
                if (!rows)
                {
                    return std::unexpected(rows.error());
                }
                if (no_file_under_root(repo->local_root, *rows))
                {
                    return std::unexpected(symbols_error("check_root: none of the " + std::to_string(rows->size()) + " file(s) of repo \"" + repo->label +
                                                         "\" is under its local root \"" + repo->local_root +
                                                         "\": re-root the repo first (move-root), then resume this job (nothing was written)"));
                }
            }
            return std::optional<std::string>{};
        }

        // Read-only: refuses when an ordinary index already renamed symbols of these repos without pairs.
        [[nodiscard]] std::expected<std::optional<std::string>, Error> check_window(Database& db, const JobContext& context, const std::string&)
        {
            auto params = context_params(context);
            if (!params)
            {
                return std::unexpected(params.error());
            }
            auto carried = carried_to_ids(db);
            if (!carried)
            {
                return std::unexpected(carried.error());
            }
            std::size_t total = 0;
            std::string sample;
            for (const auto& name : params->repos)
            {
                auto repo = repo_info(db, name);
                if (!repo)
                {
                    return std::unexpected(repo.error());
                }
                auto symbols = current_symbols(db, repo->repo_id);
                if (!symbols)
                {
                    return std::unexpected(symbols.error());
                }
                auto found = already_new(db, *repo, *symbols, params->qualified_name_map, *carried);
                if (!found)
                {
                    return std::unexpected(found.error());
                }
                for (const auto& row : *found)
                {
                    if (++total <= 3)
                    {
                        sample += (sample.empty() ? "" : ", ") + repo->label + ":" + row.symbol.path + " " + row.symbol.qualified_name;
                    }
                }
            }
            if (total > 0)
            {
                return std::unexpected(symbols_error(
                    "check_window: " + std::to_string(total) + " current symbol(s) already carry the new name with no pair, their old ids gone (" + sample +
                    "): an index run reached these repos after the rename. Nothing was written. Restore the database from this job's copy, "
                    "then repeat PREPARE before the commit"));
            }
            return std::optional<std::string>{};
        }

        [[nodiscard]] JobPhase reindex_phase(RenamePathIndexer indexer)
        {
            return JobPhase{
                .name = "reindex",
                .writes = true,
                .run_batch = [indexer](Database& db, const JobContext& context, const std::string& cursor) -> std::expected<std::optional<std::string>, Error> {
                    if (!indexer.reindex)
                    {
                        return std::unexpected(symbols_error("no indexer was given to this job kind: the renamed files are not re-indexed"));
                    }
                    auto params = context_params(context);
                    if (!params)
                    {
                        return std::unexpected(params.error());
                    }
                    auto at = split_cursor(cursor, ':');
                    if (!at)
                    {
                        return std::unexpected(at.error());
                    }
                    const auto [repo_index, after_text] = *at;
                    if (repo_index >= params->repos.size())
                    {
                        return std::optional<std::string>{};
                    }
                    auto repo = repo_with_root(db, params->repos[repo_index]);
                    if (!repo)
                    {
                        return std::unexpected(repo.error());
                    }
                    const std::int64_t after = after_text.empty() ? 0 : std::stoll(after_text);
                    auto rows = file_rows(db, repo->repo_id, after, kRenameSymbolsReindexBatch);
                    if (!rows)
                    {
                        return std::unexpected(rows.error());
                    }
                    std::vector<std::string> paths;
                    for (const auto& row : *rows)
                    {
                        if (disk_state(repo->local_root, row) == DiskState::changed)
                        {
                            paths.push_back(row.path);
                        }
                    }
                    if (!paths.empty())
                    {
                        // Every index_file of this repo inside the call pairs its file's old and new symbols.
                        const SymbolCarryScope carry(repo->repo_id, carry_hook(context.job_id, params->qualified_name_map, *repo));
                        if (auto r = indexer.reindex(db, repo->label, repo->local_root, paths); !r)
                        {
                            return std::unexpected(r.error());
                        }
                    }
                    if (static_cast<int>(rows->size()) == kRenameSymbolsReindexBatch)
                    {
                        return std::optional<std::string>(std::to_string(repo_index) + ":" + std::to_string(rows->back().file_id));
                    }
                    if (repo_index + 1 < params->repos.size())
                    {
                        return std::optional<std::string>(std::to_string(repo_index + 1) + ":0");
                    }
                    return std::optional<std::string>{};
                },
                .own_transactions = true,
            };
        }

        [[nodiscard]] JobPhase resolve_phase(RenamePathIndexer indexer)
        {
            return JobPhase{
                .name = "resolve",
                .writes = true,
                .run_batch = [indexer](Database& db, const JobContext& context, const std::string& cursor) -> std::expected<std::optional<std::string>, Error> {
                    if (!indexer.resolve)
                    {
                        return std::unexpected(symbols_error("no indexer was given to this job kind: the repos' edges are not resolved"));
                    }
                    auto params = context_params(context);
                    if (!params)
                    {
                        return std::unexpected(params.error());
                    }
                    auto at = split_cursor(cursor, '|');
                    if (!at)
                    {
                        return std::unexpected(at.error());
                    }
                    const auto& [repo_index, inner] = *at;
                    if (repo_index >= params->repos.size())
                    {
                        return std::optional<std::string>{};
                    }
                    auto repo = repo_info(db, params->repos[repo_index]);
                    if (!repo)
                    {
                        return std::unexpected(repo.error());
                    }
                    auto next = indexer.resolve(db, repo->label, inner);
                    if (!next)
                    {
                        return std::unexpected(next.error());
                    }
                    if (next->has_value())
                    {
                        return std::optional<std::string>(std::to_string(repo_index) + "|" + **next);
                    }
                    if (repo_index + 1 < params->repos.size())
                    {
                        return std::optional<std::string>(std::to_string(repo_index + 1) + "|");
                    }
                    return std::optional<std::string>{};
                },
                .own_transactions = true,
            };
        }

        // After the re-index: the paired counts from this job's own rename_map rows (exact after any resume).
        [[nodiscard]] std::expected<std::optional<std::string>, Error> symbol_report(Database& db, const JobContext& context, const std::string&)
        {
            auto params = context_params(context);
            if (!params)
            {
                return std::unexpected(params.error());
            }
            auto stmt = Statement::create(db, "SELECT COALESCE(r.root_path, ''), COUNT(*) FROM rename_map m LEFT JOIN repo r ON r.repo_id = m.repo_id "
                                              "WHERE m.kind = 'symbol_id' AND m.job_id = ?1 GROUP BY m.repo_id");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, std::string_view(context.job_id)); !r)
            {
                return std::unexpected(r.error());
            }
            std::int64_t paired = 0;
            std::map<std::string, std::int64_t> per_repo;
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
                per_repo[stmt->column_text(0)] = stmt->column_int64(1);
                paired += stmt->column_int64(1);
            }
            if (auto r = update_symbols_section(db, context.job_id, params->qualified_name_map,
                                                [&](nlohmann::json& section) {
                                                    section["paired"] = paired;
                                                    for (const auto& [label, count] : per_repo)
                                                    {
                                                        auto& entry = section["perRepo"][label];
                                                        if (!entry.is_object())
                                                        {
                                                            entry = nlohmann::json{{"filesReindexed", 0}, {"unpairedOld", 0}, {"unpairedNew", 0}};
                                                        }
                                                        entry["paired"] = count;
                                                    }
                                                });
                !r)
            {
                return std::unexpected(r.error());
            }
            return std::optional<std::string>{};
        }

        constexpr std::string_view kMeasureSentinel = "rename_symbols measure: rolled back on purpose";
    } // namespace

    // ---- params and the map ------------------------------------------------------------------------------------

    std::string rename_symbols_params_json(const RenameSymbolsParams& params)
    {
        return nlohmann::json{{"repos", params.repos}, {"qualifiedNameMap", name_map_json(params.qualified_name_map)}}.dump();
    }

    std::expected<RenameSymbolsParams, Error> parse_rename_symbols_params(std::string_view params_json)
    {
        const auto json = nlohmann::json::parse(params_json, nullptr, false);
        if (json.is_discarded() || !json.is_object())
        {
            return std::unexpected(symbols_error("params are not a JSON object"));
        }
        RenameSymbolsParams params;
        if (!json.contains("repos") || !json["repos"].is_array() || json["repos"].empty())
        {
            return std::unexpected(symbols_error("`repos` (a list of workspace/repo) is required"));
        }
        std::set<std::string> seen;
        for (const auto& repo : json["repos"])
        {
            if (!repo.is_string() || repo.get<std::string>().empty())
            {
                return std::unexpected(symbols_error("`repos` must hold non-empty workspace/repo names"));
            }
            if (!seen.insert(repo.get<std::string>()).second)
            {
                return std::unexpected(symbols_error("repo \"" + repo.get<std::string>() + "\" is given twice"));
            }
            params.repos.push_back(repo.get<std::string>());
        }
        if (!json.contains("qualifiedNameMap") || !json["qualifiedNameMap"].is_object() || json["qualifiedNameMap"].empty())
        {
            return std::unexpected(symbols_error("`qualifiedNameMap` (an object of old -> new name text, e.g. {\"Oldname::\": \"kaarne::\"}) is required: "
                                                 "without it nothing is renamed and nothing pairs"));
        }
        for (const auto& [key, value] : json["qualifiedNameMap"].items())
        {
            const std::string text = value.is_string() ? value.get<std::string>() : std::string{};
            if (const std::string problem = map_entry_problem(key, text); !problem.empty())
            {
                return std::unexpected(symbols_error("qualifiedNameMap: " + problem));
            }
            params.qualified_name_map.emplace_back(key, text);
        }
        return params;
    }

    std::expected<QualifiedNameMap, Error> parse_name_map_json(std::string_view text)
    {
        // nlohmann keeps the last of two equal keys silently: a callback sees every key as it is read.
        std::vector<std::set<std::string>> keys_at_depth;
        std::string repeated;
        const auto json = nlohmann::json::parse(
            text,
            [&](int depth, nlohmann::json::parse_event_t event, nlohmann::json& parsed) {
                if (event == nlohmann::json::parse_event_t::object_start)
                {
                    keys_at_depth.resize(static_cast<std::size_t>(depth) + 1);
                    keys_at_depth[static_cast<std::size_t>(depth)].clear();
                }
                else if (event == nlohmann::json::parse_event_t::key && depth > 0)
                {
                    auto& keys = keys_at_depth[static_cast<std::size_t>(depth) - 1];
                    if (!keys.insert(parsed.get<std::string>()).second && repeated.empty())
                    {
                        repeated = parsed.get<std::string>();
                    }
                }
                return true;
            },
            false);
        if (json.is_discarded() || !json.is_object())
        {
            return std::unexpected(symbols_error("the name map is not a JSON object of \"old\": \"new\" text"));
        }
        if (!repeated.empty())
        {
            return std::unexpected(symbols_error("the name map gives \"" + repeated + "\" twice"));
        }
        const nlohmann::json& map = json.contains("qualifiedNameMap") ? json["qualifiedNameMap"] : json;
        if (!map.is_object() || map.empty())
        {
            return std::unexpected(symbols_error("the name map is empty or not an object"));
        }
        QualifiedNameMap out;
        for (const auto& [key, value] : map.items())
        {
            if (!value.is_string())
            {
                return std::unexpected(symbols_error("the name map's \"" + key + "\" is not text"));
            }
            if (const std::string problem = map_entry_problem(key, value.get<std::string>()); !problem.empty())
            {
                return std::unexpected(symbols_error("the name map: " + problem));
            }
            out.emplace_back(key, value.get<std::string>());
        }
        return out;
    }

    std::string map_symbol_name(std::string_view qualified_name, const QualifiedNameMap& map)
    {
        // The namespace symbol itself: a key ending in a separator maps the bare stem ("Oldname" with "Oldname::").
        for (const auto& [from, to] : map)
        {
            const std::string_view stem = trim_separator(from);
            if (stem.size() < from.size() && !stem.empty() && qualified_name == stem)
            {
                return std::string(trim_separator(to));
            }
        }
        std::string out;
        out.reserve(qualified_name.size() + 8);
        std::size_t i = 0;
        while (i < qualified_name.size())
        {
            const bool boundary = i == 0 || !is_identifier_char(qualified_name[i - 1]);
            const std::pair<std::string, std::string>* best = nullptr;
            if (boundary)
            {
                for (const auto& entry : map)
                {
                    if (qualified_name.substr(i).starts_with(entry.first) && (best == nullptr || entry.first.size() > best->first.size()))
                    {
                        best = &entry;
                    }
                }
            }
            if (best != nullptr)
            {
                out += best->second;
                i += best->first.size();
                continue;
            }
            out += qualified_name[i];
            ++i;
        }
        return out;
    }

    QualifiedNameMap reversed_name_map(const QualifiedNameMap& map)
    {
        QualifiedNameMap out;
        for (const auto& [from, to] : map)
        {
            if (std::none_of(out.begin(), out.end(), [&to](const auto& entry) { return entry.first == to; }))
            {
                out.emplace_back(to, from);
            }
        }
        return out;
    }

    SymbolPairing pair_symbols_in_place(std::vector<CarriedSymbol> before, std::vector<CarriedSymbol> after, const QualifiedNameMap& map)
    {
        std::unordered_map<std::string, std::string> original; // id -> the old side's own name, for the listing
        for (auto& symbol : before)
        {
            std::string mapped = map_symbol_name(symbol.qualified_name, map);
            original.emplace(symbol.symbol_id, std::move(symbol.qualified_name));
            symbol.qualified_name = std::move(mapped);
        }
        SymbolPairing pairing = pair_symbols(std::move(before), std::move(after), {});
        for (auto& unpaired : pairing.unpaired)
        {
            if (unpaired.old_side)
            {
                if (const auto found = original.find(unpaired.symbol.symbol_id); found != original.end())
                {
                    unpaired.symbol.qualified_name = found->second;
                }
            }
        }
        return pairing;
    }

    // ---- the dry run -------------------------------------------------------------------------------------------

    std::expected<JobDryRun, Error> rename_symbols_dry_run(Database& db, const RenameSymbolsParams& params)
    {
        auto carried = carried_to_ids(db);
        if (!carried)
        {
            return std::unexpected(carried.error());
        }
        auto links = symbol_links(db);
        if (!links)
        {
            return std::unexpected(links.error());
        }
        std::unordered_map<std::string, std::vector<const LinkRow*>> links_by_target;
        for (const auto& link : *links)
        {
            links_by_target[link.target_id].push_back(&link);
        }

        nlohmann::json repos = nlohmann::json::array();
        nlohmann::json blocking = nlohmann::json::array();
        nlohmann::json already_new_listed = nlohmann::json::array();
        nlohmann::json links_listed = nlohmann::json::array();
        std::vector<std::string> held;
        std::set<std::int64_t> in_job;
        std::int64_t total_mapped = 0;
        std::int64_t total_symbols = 0;
        std::int64_t total_already_new = 0;
        std::int64_t total_links = 0;
        std::int64_t total_changed = 0;
        for (const auto& name : params.repos)
        {
            auto repo = repo_info(db, name);
            if (!repo)
            {
                return std::unexpected(repo.error());
            }
            if (std::find(held.begin(), held.end(), repo->label) != held.end())
            {
                return std::unexpected(symbols_error("repo \"" + name + "\" names \"" + repo->label + "\" a second time"));
            }
            held.push_back(repo->label);
            in_job.insert(repo->repo_id);
            nlohmann::json entry{{"repo", repo->label}, {"given", name}, {"localRoot", repo->local_root}};

            auto rows = file_rows(db, repo->repo_id, 0, 0);
            if (!rows)
            {
                return std::unexpected(rows.error());
            }
            std::int64_t missing = 0;
            std::int64_t changed = 0;
            if (!repo->local_root.empty())
            {
                for (const auto& row : *rows)
                {
                    const DiskState state = disk_state(repo->local_root, row);
                    missing += state == DiskState::missing ? 1 : 0;
                    changed += state == DiskState::changed ? 1 : 0;
                }
            }
            entry["files"] = rows->size();
            entry["filesMissingOnDisk"] = repo->local_root.empty() ? static_cast<std::int64_t>(rows->size()) : missing;
            entry["filesChangedOnDisk"] = changed;
            total_changed += changed;
            if (repo->local_root.empty())
            {
                blocking.push_back("repo " + repo->label + " has no recorded local root on this machine: its files cannot be read");
            }
            else if (!rows->empty() && missing == static_cast<std::int64_t>(rows->size()))
            {
                blocking.push_back("repo " + repo->label + ": none of its " + std::to_string(rows->size()) + " file(s) is under its local root \"" +
                                   repo->local_root + "\" (re-root it first)");
            }

            auto symbols = current_symbols(db, repo->repo_id);
            if (!symbols)
            {
                return std::unexpected(symbols.error());
            }
            std::int64_t mapped = 0;
            std::int64_t infix = 0;
            // (file, kind, mapped name) -> {members, how many the map renames}
            std::map<std::tuple<std::int64_t, std::string, std::string>, std::pair<std::int64_t, std::int64_t>> groups;
            for (const auto& symbol : *symbols)
            {
                const std::string after = map_symbol_name(symbol.qualified_name, params.qualified_name_map);
                const bool renamed = after != symbol.qualified_name;
                mapped += renamed ? 1 : 0;
                infix += renamed && map_qualified_name(symbol.qualified_name, params.qualified_name_map) != after ? 1 : 0;
                auto& group = groups[{symbol.file_id, symbol.kind, after}];
                ++group.first;
                group.second += renamed ? 1 : 0;
                if (renamed)
                {
                    if (const auto found = links_by_target.find(symbol.symbol_id); found != links_by_target.end())
                    {
                        for (const LinkRow* link : found->second)
                        {
                            ++total_links;
                            if (links_listed.size() < kRenameSymbolsListed)
                            {
                                links_listed.push_back(nlohmann::json{{"table", link->table},
                                                                      {"owner", link->owner},
                                                                      {"relation", link->relation},
                                                                      {"symbolId", symbol.symbol_id},
                                                                      {"repo", repo->label},
                                                                      {"path", symbol.path},
                                                                      {"qualifiedName", symbol.qualified_name},
                                                                      {"newName", after}});
                            }
                        }
                    }
                }
            }
            std::int64_t overload_groups = 0;
            std::int64_t colliding = 0;
            for (const auto& [key, group] : groups)
            {
                if (group.second == 0)
                {
                    continue;
                }
                overload_groups += group.first > 1 ? 1 : 0;
                // A renamed symbol whose new name another symbol of the file already holds unchanged (or several old names into one).
                colliding += group.first > 1 && group.first != group.second ? 1 : 0;
            }
            auto found_new = already_new(db, *repo, *symbols, params.qualified_name_map, *carried);
            if (!found_new)
            {
                return std::unexpected(found_new.error());
            }
            if (!found_new->empty())
            {
                blocking.push_back("repo " + repo->label + ": " + std::to_string(found_new->size()) +
                                   " current symbol(s) already carry the new name with no pair (an index run came first; see alreadyNew)");
                const auto more = already_new_json(*found_new, kRenameSymbolsListed - std::min(kRenameSymbolsListed, already_new_listed.size()));
                for (const auto& row : more)
                {
                    already_new_listed.push_back(row);
                }
            }
            entry["symbolsCurrent"] = symbols->size();
            entry["mapped"] = mapped;
            entry["unmapped"] = static_cast<std::int64_t>(symbols->size()) - mapped;
            entry["infix"] = infix;
            entry["overloadGroups"] = overload_groups;
            entry["colliding"] = colliding;
            entry["alreadyNew"] = found_new->size();
            total_mapped += mapped;
            total_symbols += static_cast<std::int64_t>(symbols->size());
            total_already_new += static_cast<std::int64_t>(found_new->size());
            repos.push_back(std::move(entry));
        }
        auto outside = repos_outside_job(db, in_job, params.qualified_name_map);
        if (!outside)
        {
            return std::unexpected(outside.error());
        }
        nlohmann::json report{
            {"kind", kRenameSymbolsKind},
            {"qualifiedNameMap", name_map_json(params.qualified_name_map)},
            {"repos", std::move(repos)},
            {"totals", nlohmann::json{{"repos", held.size()},
                                      {"symbolsCurrent", total_symbols},
                                      {"mapped", total_mapped},
                                      {"filesChangedOnDisk", total_changed},
                                      {"alreadyNew", total_already_new},
                                      {"linksAffected", total_links}}},
            {"blocking", std::move(blocking)},
            {"alreadyNew", std::move(already_new_listed)},
            {"linksAffected", std::move(links_listed)},
            {"reposNotInJobWithMappedSymbols", std::move(*outside)},
            {"listedCap", kRenameSymbolsListed},
            {"symbolRule", kSymbolRule},
            {"counts", "mapped = current symbols whose qualified name the map changes (expectedCount; each pairs once its file is re-indexed); "
                       "unmapped = the rest (a head that spells a renamed token changes the id anyway and pairs by its unchanged name); "
                       "infix = mapped only through an identifier-boundary match inside the name; overloadGroups = groups of more than one "
                       "symbol with the same file, kind and new name (paired by position, only with equal counts); colliding = such groups "
                       "where a symbol already holds the new name; filesChangedOnDisk = 0 before the commit, the files APPLY re-indexes after it; "
                       "--measure gives the exact pairs after the commit"},
            {"steps", nlohmann::json::array({"confirm with expectedCount (PREPARE) BEFORE the commit: the repos are held and the job waits at prepared",
                                             "land the commit (the namespace change); re-root the repos if their folder moved (move-root)",
                                             "optionally --measure: the exact pairs, nothing written",
                                             "resume the job (APPLY), then run the first ordinary index"})},
            {"afterApply", "the re-indexed symbols wait for the embedding backfill (their vectors are not carried)"},
            {"dryRunAt", utc_now()},
            {"expectedCount", total_mapped},
        };
        return JobDryRun{.report_json = report.dump(), .expected_count = total_mapped, .repos = held};
    }

    // ---- --measure ---------------------------------------------------------------------------------------------

    std::expected<std::string, Error> rename_symbols_measure(Database& db, const RenameSymbolsParams& params, const RenamePathIndexer& indexer,
                                                            const RenameSymbolsForecaster& forecaster)
    {
        if (!indexer.reindex || !forecaster)
        {
            return std::unexpected(symbols_error("measure needs the indexer and its forecaster"));
        }
        auto links = symbol_links(db);
        if (!links)
        {
            return std::unexpected(links.error());
        }
        std::unordered_map<std::string, std::int64_t> links_by_target;
        for (const auto& link : *links)
        {
            ++links_by_target[link.target_id];
        }
        // APPLY's check_window reads the same set (alreadyNew > 0 refuses).
        auto carried = carried_to_ids(db);
        if (!carried)
        {
            return std::unexpected(carried.error());
        }
        nlohmann::json repos = nlohmann::json::array();
        nlohmann::json blocking = nlohmann::json::array();
        nlohmann::json already_new_listed = nlohmann::json::array();
        nlohmann::json pairs_listed = nlohmann::json::array();
        nlohmann::json unpaired_listed = nlohmann::json::array();
        nlohmann::json errors = nlohmann::json::array();
        std::int64_t total_pairs = 0;
        std::int64_t total_old = 0;
        std::int64_t total_new = 0;
        std::int64_t total_already_new = 0;
        std::int64_t total_links_carried = 0;
        std::int64_t total_links_lost = 0;
        for (const auto& name : params.repos)
        {
            auto repo = repo_with_root(db, name);
            if (!repo)
            {
                return std::unexpected(repo.error());
            }
            auto rows = file_rows(db, repo->repo_id, 0, 0);
            if (!rows)
            {
                return std::unexpected(rows.error());
            }
            std::unordered_map<std::int64_t, std::int64_t> symbols_of_file;
            std::int64_t repo_already_new = 0;
            {
                auto symbols = current_symbols(db, repo->repo_id);
                if (!symbols)
                {
                    return std::unexpected(symbols.error());
                }
                for (const auto& symbol : *symbols)
                {
                    ++symbols_of_file[symbol.file_id];
                }
                auto found_new = already_new(db, *repo, *symbols, params.qualified_name_map, *carried);
                if (!found_new)
                {
                    return std::unexpected(found_new.error());
                }
                if (!found_new->empty())
                {
                    blocking.push_back("repo " + repo->label + ": " + std::to_string(found_new->size()) +
                                       " current symbol(s) already carry the new name with no pair (an index run came first; APPLY refuses in "
                                       "check_window; see alreadyNew)");
                    for (auto& row : already_new_json(*found_new, kRenameSymbolsListed - std::min(kRenameSymbolsListed, already_new_listed.size())))
                    {
                        row["repo"] = repo->label;
                        already_new_listed.push_back(std::move(row));
                    }
                }
                repo_already_new = static_cast<std::int64_t>(found_new->size());
                total_already_new += repo_already_new;
            }
            // APPLY's check_root: a repo with rows and none of its files under its local root refuses.
            {
                if (no_file_under_root(repo->local_root, *rows))
                {
                    blocking.push_back("repo " + repo->label + ": none of its " + std::to_string(rows->size()) + " file(s) is under its local root \"" +
                                       repo->local_root + "\" (APPLY refuses in check_root: re-root the repo first)");
                }
            }
            std::int64_t unchanged = 0;
            std::int64_t missing = 0;
            std::int64_t measured = 0;
            std::int64_t changed_without_symbols = 0;
            std::int64_t pairs = 0;
            std::int64_t old_side = 0;
            std::int64_t new_side = 0;
            for (const auto& row : *rows)
            {
                const DiskState state = disk_state(repo->local_root, row);
                if (state != DiskState::changed)
                {
                    (state == DiskState::missing ? missing : unchanged) += 1;
                    continue;
                }
                // Measured only where index_file is sure to call the carry hook (which rolls it back); anywhere else its
                // re-index would COMMIT. Decided as APPLY decides it -- the language and depth come from
                // force_reindex_files' own per-file rules (the forecaster), the branch and the hook from index_file's
                // own rule (index_file_branch / index_file_calls_carry_hook). No copy of either.
                auto forecast = forecaster(db, repo->label, repo->local_root, row.path);
                if (!forecast)
                {
                    return std::unexpected(forecast.error());
                }
                if (forecast->skipped)
                {
                    // APPLY skips it too (index_file is never called): nothing to measure, nothing it would write.
                    if (errors.size() < kRenameSymbolsListed)
                    {
                        errors.push_back(nlohmann::json{{"repo", repo->label}, {"path", row.path}, {"error", "not re-indexed by APPLY: " + *forecast->skipped}});
                    }
                    continue;
                }
                const auto found_symbols = symbols_of_file.find(row.file_id);
                const std::int64_t had = found_symbols == symbols_of_file.end() ? 0 : found_symbols->second;
                const IndexFileBranch branch = index_file_branch(forecast->language, forecast->content, forecast->depth);
                if (!index_file_calls_carry_hook(branch, had > 0))
                {
                    if (had == 0)
                    {
                        // No symbol now and none APPLY could give it (text, or binary): nothing to pair, nothing to list.
                        ++changed_without_symbols;
                    }
                    else if (errors.size() < kRenameSymbolsListed)
                    {
                        errors.push_back(nlohmann::json{
                            {"repo", repo->label},
                            {"path", row.path},
                            {"error", "not measured: no grammar for its language, so its re-index runs as text and calls no carry hook; APPLY "
                                      "re-indexes it the same way and its " + std::to_string(had) +
                                          " symbol(s) go without a pair and without a line in the report"}});
                    }
                    continue;
                }
                std::optional<SymbolPairing> seen;
                std::string seen_path;
                const SymbolCarryScope scope(repo->repo_id, [&](Database&, const SymbolCarryFile& file) -> std::expected<void, Error> {
                    seen = pair_symbols_in_place(file.before, file.after, params.qualified_name_map);
                    seen_path = file.path;
                    return std::unexpected(Error{.code = 0, .message = std::string(kMeasureSentinel)});
                });
                auto ran = indexer.reindex(db, repo->label, repo->local_root, {row.path});
                if (ran || ran.error().message.find(kMeasureSentinel) == std::string::npos || !seen)
                {
                    // `ran` without an error: the hook the forecast promised never fired -- index_file kept that re-index,
                    // or the file changed between the forecast and the run. Never silent.
                    if (errors.size() < kRenameSymbolsListed)
                    {
                        errors.push_back(nlohmann::json{
                            {"repo", repo->label},
                            {"path", row.path},
                            {"error", ran ? std::string("measure and the re-index disagree: the carry hook did not fire, so this file's re-index may "
                                                        "have been KEPT (or it was skipped after the forecast)")
                                          : ran.error().message}});
                    }
                    continue;
                }
                ++measured;
                pairs += static_cast<std::int64_t>(seen->pairs.size());
                for (const auto& [old_id, new_id] : seen->pairs)
                {
                    if (const auto found = links_by_target.find(old_id); found != links_by_target.end())
                    {
                        total_links_carried += found->second;
                    }
                    if (pairs_listed.size() < kRenameSymbolsListed)
                    {
                        pairs_listed.push_back(nlohmann::json{{"repo", repo->label}, {"path", seen_path}, {"oldId", old_id}, {"newId", new_id}});
                    }
                }
                for (const auto& unpaired : seen->unpaired)
                {
                    (unpaired.old_side ? old_side : new_side) += 1;
                    if (unpaired.old_side)
                    {
                        if (const auto found = links_by_target.find(unpaired.symbol.symbol_id); found != links_by_target.end())
                        {
                            total_links_lost += found->second;
                        }
                    }
                    if (unpaired_listed.size() < kRenameSymbolsListed)
                    {
                        unpaired_listed.push_back(nlohmann::json{{"repo", repo->label},
                                                                 {"path", seen_path},
                                                                 {"side", unpaired.old_side ? "old" : "new"},
                                                                 {"kind", unpaired.symbol.kind},
                                                                 {"qualifiedName", unpaired.symbol.qualified_name},
                                                                 {"reason", unpaired.reason}});
                    }
                }
            }
            total_pairs += pairs;
            total_old += old_side;
            total_new += new_side;
            repos.push_back(nlohmann::json{{"repo", repo->label},
                                           {"filesMeasured", measured},
                                           {"filesUnchanged", unchanged},
                                           {"filesMissingOnDisk", missing},
                                           {"filesChangedWithoutSymbols", changed_without_symbols},
                                           {"wouldPair", pairs},
                                           {"unpairedOld", old_side},
                                           {"unpairedNew", new_side},
                                           {"alreadyNew", repo_already_new}});
        }
        // The pairs past the cap are counted, never dropped silently (pairs listed + pairsOmitted == wouldPair).
        const std::int64_t pairs_omitted = total_pairs - static_cast<std::int64_t>(pairs_listed.size());
        return nlohmann::json{
            {"kind", kRenameSymbolsKind},
            {"measure", true},
            {"qualifiedNameMap", name_map_json(params.qualified_name_map)},
            {"repos", std::move(repos)},
            {"totals", nlohmann::json{{"wouldPair", total_pairs},
                                      {"pairsOmitted", pairs_omitted},
                                      {"unpairedOld", total_old},
                                      {"unpairedNew", total_new},
                                      {"alreadyNew", total_already_new},
                                      {"linksCarried", total_links_carried},
                                      {"linksLost", total_links_lost}}},
            {"blocking", std::move(blocking)},
            {"alreadyNew", std::move(already_new_listed)},
            {"pairs", std::move(pairs_listed)},
            {"unpaired", std::move(unpaired_listed)},
            {"errors", std::move(errors)},
            {"listedCap", kRenameSymbolsListed},
            {"note", "each changed file APPLY would hand to the carry hook (a file with a grammar, also one with no symbol yet or under a partial "
                     "boundary; a binary file with symbols) was re-indexed for real and rolled back: `pairs` (old id -> new id; at most "
                     "listedCap, the rest counted in totals.pairsOmitted) and the unpaired are what APPLY writes "
                     "for the content on disk now; nothing was kept. filesChangedWithoutSymbols = changed text or binary files with no "
                     "symbol: APPLY gives them none either. A non-empty `blocking` means APPLY refuses (check_root / check_window) and pairs "
                     "nothing. Expect APPLY's `paired` to equal wouldPair, not the dry run's expectedCount: an unmapped symbol whose head "
                     "spells a renamed token changes id and pairs by its unchanged name"},
        }
            .dump();
    }

    // ---- the kind ------------------------------------------------------------------------------------------------

    JobKind rename_symbols_job_kind(RenamePathIndexer indexer)
    {
        JobKind kind;
        kind.kind = std::string(kRenameSymbolsKind);
        kind.dry_run = [](Database& db, const JobContext& context) -> std::expected<JobDryRun, Error> {
            auto params = context_params(context);
            if (!params)
            {
                return std::unexpected(params.error());
            }
            return rename_symbols_dry_run(db, *params);
        };
        kind.pause_after_prepare = true; // PREPARE holds the repos before the commit; resume is APPLY
        kind.phases.push_back(JobPhase{.name = "check_root", .writes = false, .run_batch = check_root});
        kind.phases.push_back(JobPhase{.name = "check_window", .writes = false, .run_batch = check_window});
        kind.phases.push_back(reindex_phase(indexer));
        kind.phases.push_back(resolve_phase(std::move(indexer)));
        kind.phases.push_back(JobPhase{.name = "symbol_report", .writes = true, .run_batch = symbol_report});
        return kind;
    }
} // namespace Oldname::Storage
