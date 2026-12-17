// SPDX-License-Identifier: AGPL-3.0-or-later
// See RenamePath.hpp.
#include "kaarne/Storage/RenamePath.hpp"
#include "kaarne/Storage/MoveRoot.hpp" // The move_root phase that re-roots the repos
#include "kaarne/Storage/PathNormalize.hpp" // c3-ready: normalize_path / repo_relative_path of the map check

#include "kaarne/Storage/RepoStore.hpp"
#include "kaarne/Storage/Statement.hpp"
#include "kaarne/Storage/WorkspaceStore.hpp"
#include "kaarne/Utf8Path.hpp"
#include "kaarne/Hash.hpp"              // the destinationHash of a pair
#include "kaarne/Storage/Staleness.hpp" // the other registered roots
#include "kaarne/Storage/Identity.hpp"      // record_kept's explicit file_id (reseed_identity)
#include "kaarne/Storage/PathNormalize.hpp" // kept_row_at's stored spelling
#include "kaarne/Storage/SymbolStore.hpp"   // find_repo_id of list_move_evidence

#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <system_error>
#include <unordered_set>
#include <utility>
#include <vector>

namespace kaarne::Storage
{
    namespace
    {
        [[nodiscard]] Error rename_error(std::string message)
        {
            return Error{.code = 0, .message = "rename_path: " + std::move(message)};
        }

        [[nodiscard]] std::string utc_now()
        {
            return std::format("{:%Y-%m-%d %H:%M:%S}", std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now()));
        }

        // '/'-separated, no "./" in front, no trailing '/'.
        [[nodiscard]] std::string clean_prefix(std::string text)
        {
            std::replace(text.begin(), text.end(), '\\', '/');
            while (text.starts_with("./"))
            {
                text.erase(0, 2);
            }
            while (!text.empty() && text.back() == '/')
            {
                text.pop_back();
            }
            return text;
        }

        [[nodiscard]] bool looks_absolute(std::string_view path)
        {
            const bool drive = path.size() >= 2 && ((path[0] >= 'A' && path[0] <= 'Z') || (path[0] >= 'a' && path[0] <= 'z')) && path[1] == ':';
            return drive || (!path.empty() && path.front() == '/');
        }

        [[nodiscard]] bool has_dot_dot(std::string_view path)
        {
            std::size_t start = 0;
            while (start <= path.size())
            {
                const auto end = path.find('/', start);
                const auto part = path.substr(start, end == std::string_view::npos ? std::string_view::npos : end - start);
                if (part == "..")
                {
                    return true;
                }
                if (end == std::string_view::npos)
                {
                    break;
                }
                start = end + 1;
            }
            return false;
        }

        // A LIKE pattern matching `text` literally ('!' escapes), lower-cased.
        [[nodiscard]] std::string like_literal(std::string_view text)
        {
            std::string out;
            for (char c : text)
            {
                if (c >= 'A' && c <= 'Z')
                {
                    c = static_cast<char>(c - 'A' + 'a');
                }
                if (c == '%' || c == '_' || c == '!')
                {
                    out += '!';
                }
                out += c;
            }
            return out;
        }

        // ---- the repo --------------------------------------------------------------------------------------

        struct RepoInfo
        {
            std::int64_t repo_id = 0;
            std::optional<std::int64_t> workspace_id;
            std::string local_root;
        };

        [[nodiscard]] std::expected<RepoInfo, Error> repo_info(Database& db, const std::string& repo)
        {
            auto stmt = Statement::create(db, "SELECT repo_id, workspace_id, local_root FROM repo WHERE root_path = ?1");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, std::string_view(repo)); !r)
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
                return std::unexpected(rename_error("no repo \"" + repo + "\" is indexed"));
            }
            RepoInfo info{.repo_id = stmt->column_int64(0)};
            if (!stmt->column_is_null(1))
            {
                info.workspace_id = stmt->column_int64(1);
            }
            info.local_root = stmt->column_is_null(2) ? std::string{} : stmt->column_text(2);
            if (info.local_root.empty())
            {
                return std::unexpected(rename_error("repo \"" + repo +
                                                    "\" has no recorded local root on this machine (its rows came from another machine's "
                                                    "ingest): the files cannot be checked on disk"));
            }
            return info;
        }

        // APPLY of a file job while the repo's root move is not done
        // checked every path under the OLD local_root (gone from disk once the folder was renamed): no row moved,
        // nothing was re-indexed, "symbols: paired 0" and the job ended done. One sentence when that is the case,
        // nullopt when nothing about the root stops APPLY:
        //   (a) a move_root job holding this repo (prepared, running, interrupted or failed) whose reroot_repos phase --
        //       the one phase that rewrites repo.local_root, one batch for every repo -- has not committed yet: its
        //       recorded phase (the one it runs next) is "", or a phase up to reroot_repos. From the first phase after it
        //       on (the dependent rewrites ... verify) the roots ARE rewritten and the file job may go first (the step
        //       10 fallback: file jobs, then resume move-root at verify).
        //   (b) the repo's stored local_root is not a directory on disk.
        [[nodiscard]] std::expected<std::optional<std::string>, Error> root_move_not_done(Database& db, const std::string& repo_key, const RepoInfo& repo)
        {
            static const std::vector<std::string> kMovePhases = [] {
                std::vector<std::string> names;
                for (const auto& phase : move_root_job_kind().phases)
                {
                    names.push_back(phase.name);
                }
                return names;
            }();
            const auto reroot = std::find(kMovePhases.begin(), kMovePhases.end(), "reroot_repos");
            auto stmt = Statement::create(db, "SELECT job_id, status, COALESCE(phase, ''), batches, repos_json FROM job WHERE source = 'runner' AND kind = ?1 "
                                              "AND status IN ('prepared', 'running', 'interrupted', 'failed') ORDER BY created_at, job_id");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, kMoveRootKind); !r)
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
                const auto repos = nlohmann::json::parse(stmt->column_is_null(4) ? std::string("[]") : stmt->column_text(4), nullptr, false);
                if (!repos.is_array() || std::find(repos.begin(), repos.end(), nlohmann::json(repo_key)) == repos.end())
                {
                    continue;
                }
                const std::string phase = stmt->column_text(2);
                const auto at = phase.empty() ? kMovePhases.begin() : std::find(kMovePhases.begin(), kMovePhases.end(), phase);
                if (reroot != kMovePhases.end() && at != kMovePhases.end() && at > reroot)
                {
                    continue; // reroot_repos committed: the stored roots are the new ones
                }
                const std::string job_id = stmt->column_text(0);
                const std::int64_t batches = stmt->column_int64(3);
                return std::optional<std::string>("the root move of repo \"" + repo_key + "\" is not done: move_root job " + job_id + " is " +
                                                  stmt->column_text(1) + " at phase \"" + phase + "\" (" + std::to_string(batches) +
                                                  " batch(es) committed) and has not re-rooted the repo; finish it (kaarne move-root --job " + job_id +
                                                  " --resume) or, while it has no committed batch, cancel it on the Jobs page; then resume this job");
            }
            std::error_code ec;
            if (!std::filesystem::is_directory(kaarne::path_from_utf8(repo.local_root), ec))
            {
                return std::optional<std::string>("the stored root \"" + repo.local_root + "\" of repo \"" + repo_key +
                                                  "\" does not exist on disk: its root move is not applied; run kaarne move-root for it first, then "
                                                  "resume this job");
            }
            return std::optional<std::string>{};
        }

        [[nodiscard]] bool exists_under(const std::string& local_root, std::string_view relative)
        {
            std::error_code ec;
            return std::filesystem::exists(kaarne::path_from_utf8(local_root) / kaarne::path_from_utf8(relative), ec) && !ec;
        }

        // ---- the rows ------------------------------------------------------------------------------------------

        struct FileRow
        {
            std::int64_t file_id = 0;
            std::string path;
        };

        // File rows of the repo under `prefix` (the prefix itself or below it), file_id > `after`, file_id order,
        // at most `limit` (0 = all). The LIKE is a cheap superset; rebase_path_prefix decides.
        [[nodiscard]] std::expected<std::vector<FileRow>, Error> rows_under(Database& db, std::int64_t repo_id, const std::string& prefix,
                                                                            std::int64_t after, int limit)
        {
            std::string sql = "SELECT file_id, path FROM file WHERE repo_id = ?1 AND file_id > ?2 AND "
                              "(lower(replace(path, '\\', '/')) = ?3 OR lower(replace(path, '\\', '/')) LIKE ?4 ESCAPE '!') ORDER BY file_id";
            if (limit > 0)
            {
                sql += " LIMIT " + std::to_string(limit);
            }
            auto stmt = Statement::create(db, sql);
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            const std::string exact = like_literal(prefix);
            std::string lowered = prefix;
            for (auto& c : lowered)
            {
                if (c >= 'A' && c <= 'Z')
                {
                    c = static_cast<char>(c - 'A' + 'a');
                }
            }
            const std::string pattern = exact + "/%";
            if (auto r = stmt->bind(1, repo_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = stmt->bind(2, after); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = stmt->bind(3, std::string_view(lowered)); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = stmt->bind(4, std::string_view(pattern)); !r)
            {
                return std::unexpected(r.error());
            }
            std::vector<FileRow> rows;
            while (true)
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
                FileRow read{.file_id = stmt->column_int64(0), .path = stmt->column_text(1)};
                if (rebase_path_prefix(read.path, prefix, prefix))
                {
                    rows.push_back(std::move(read));
                }
            }
        }

        [[nodiscard]] std::expected<std::optional<std::int64_t>, Error> file_id_at(Database& db, std::int64_t repo_id, const std::string& path)
        {
            auto stmt = Statement::create(db, "SELECT file_id FROM file WHERE repo_id = ?1 AND path = ?2");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, repo_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = stmt->bind(2, std::string_view(path)); !r)
            {
                return std::unexpected(r.error());
            }
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            return *row ? std::optional<std::int64_t>(stmt->column_int64(0)) : std::nullopt;
        }

        // What happens to one row: moved ("renamed on disk", or "rename pending on disk" before the folder is renamed),
        // or left with the reason.
        struct RowPlan
        {
            FileRow row;
            std::string new_path;
            bool move = false;
            bool pending = false; // old path on disk, new one not yet (PREPARE time)
            std::string reason;   // why it is left
        };

        [[nodiscard]] std::expected<RowPlan, Error> plan_row(Database& db, const RepoInfo& repo, const RenamePathParams& params, FileRow row)
        {
            RowPlan plan{.row = std::move(row)};
            plan.new_path = rebase_path_prefix(plan.row.path, params.from, params.to).value_or(plan.row.path);
            auto occupied = file_id_at(db, repo.repo_id, plan.new_path);
            if (!occupied)
            {
                return std::unexpected(occupied.error());
            }
            const bool old_on_disk = exists_under(repo.local_root, plan.row.path);
            const bool new_on_disk = exists_under(repo.local_root, plan.new_path);
            if (*occupied && **occupied != plan.row.file_id)
            {
                plan.reason = "a row already holds the new path (file_id " + std::to_string(**occupied) +
                              "): the two are not merged; forget one of them first";
            }
            else if (new_on_disk && old_on_disk)
            {
                plan.reason = "both the old and the new path exist on disk (a copy, not a rename): the row stays at the old path";
            }
            else if (new_on_disk)
            {
                plan.move = true;
            }
            else if (old_on_disk)
            {
                plan.move = true;
                plan.pending = true;
            }
            else
            {
                plan.reason = "neither the old nor the new path exists on disk";
            }
            return plan;
        }

        // ---- RECONCILE: the pairs of an explicit manifest --------------------------------------

        // The manifest's pairs in file_id order: the order every pairs phase walks, its cursor the last file_id done.
        [[nodiscard]] std::vector<const RenamePathPair*> pairs_by_file_id(const RenamePathParams& params)
        {
            std::vector<const RenamePathPair*> out;
            out.reserve(params.pairs.size());
            for (const auto& pair : params.pairs)
            {
                out.push_back(&pair);
            }
            std::sort(out.begin(), out.end(), [](const RenamePathPair* a, const RenamePathPair* b) { return a->file_id < b->file_id; });
            return out;
        }

        // One pair as the prefix of a one-file rename (the link listing and the link rewrite reuse the prefix code).
        [[nodiscard]] RenamePathParams single_pair_params(const RenamePathParams& params, const RenamePathPair& pair)
        {
            return RenamePathParams{.repo = params.repo,
                                    .from = pair.from,
                                    .to = pair.to,
                                    .qualified_name_map = params.qualified_name_map,
                                    .rewrite_links = params.rewrite_links};
        }

        [[nodiscard]] std::expected<std::optional<std::string>, Error> current_blob_of(Database& db, std::int64_t file_id)
        {
            auto stmt = Statement::create(db, "SELECT blob_id FROM file_state WHERE file_id = ?1");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, file_id); !r)
            {
                return std::unexpected(r.error());
            }
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            return *row && !stmt->column_is_null(0) ? std::optional<std::string>(stmt->column_text(0)) : std::nullopt;
        }

        // sha256 of a file under the root, nullopt when it cannot be read.
        [[nodiscard]] std::optional<std::string> disk_sha256(const std::string& local_root, std::string_view relative)
        {
            std::ifstream in(kaarne::path_from_utf8(local_root) / kaarne::path_from_utf8(relative), std::ios::binary);
            if (!in)
            {
                return std::nullopt;
            }
            std::ostringstream buffer;
            buffer << in.rdbuf();
            if (in.bad())
            {
                return std::nullopt;
            }
            return kaarne::sha256_hex(buffer.str());
        }

        // The repo-relative prefixes ("nested/") of the other registered repos whose root lies inside this one.
        [[nodiscard]] std::expected<std::vector<std::string>, Error> other_root_prefixes(Database& db, const std::string& repo_key, const RepoInfo& repo)
        {
            auto registered = list_registered_local_roots(db);
            if (!registered)
            {
                return std::unexpected(registered.error());
            }
            std::vector<std::string> out;
            for (const auto& other : *registered)
            {
                if (other.root_path == repo_key)
                {
                    continue;
                }
                auto relative = repo_relative_path(repo.local_root, other.local_root);
                if (relative && !relative->empty())
                {
                    out.push_back(*relative + "/");
                }
            }
            return out;
        }

        // Where one pair stands, read from the index and the disk NOW.
        enum class PairState
        {
            Unmoved, // applies: the row is still at `from`, every precondition holds
            Moved,   // the row with this pair's fileId is at `to`: this job's own earlier move (a resume)
            Refused, // `reason` says why; nothing of the pair may be written
        };
        struct PairCheck
        {
            PairState state = PairState::Refused;
            std::string reason;
        };

        [[nodiscard]] std::expected<PairCheck, Error> check_pair(Database& db, const RepoInfo& repo, const RenamePathPair& pair,
                                                                 const std::vector<std::string>& other_roots)
        {
            const auto refuse = [&pair](std::string why) { return PairCheck{.state = PairState::Refused, .reason = pair.from + " -> " + pair.to + ": " + std::move(why)}; };
            auto at_to = file_id_at(db, repo.repo_id, pair.to);
            if (!at_to)
            {
                return std::unexpected(at_to.error());
            }
            if (*at_to && **at_to == pair.file_id)
            {
                return PairCheck{.state = PairState::Moved}; // a foreign row at `to` would carry another file_id
            }
            if (*at_to)
            {
                return refuse("a row already holds the new path (file_id " + std::to_string(**at_to) + "): the two are not merged");
            }
            auto at_from = file_id_at(db, repo.repo_id, pair.from);
            if (!at_from)
            {
                return std::unexpected(at_from.error());
            }
            if (!*at_from || **at_from != pair.file_id)
            {
                return refuse(*at_from ? "the row at the old path is file_id " + std::to_string(**at_from) + ", not " + std::to_string(pair.file_id) +
                                             ": the manifest is stale"
                                       : "no row of file_id " + std::to_string(pair.file_id) + " is at the old path: the manifest is stale");
            }
            auto blob = current_blob_of(db, pair.file_id);
            if (!blob)
            {
                return std::unexpected(blob.error());
            }
            if (!*blob || **blob != pair.indexed_hash)
            {
                return refuse("indexed content changed since the manifest (the index holds " + (*blob ? blob->value().substr(0, 12) : std::string("none")) +
                              ", the manifest says " + pair.indexed_hash.substr(0, 12) + ")");
            }
            for (const auto& prefix : other_roots)
            {
                if (pair.to.starts_with(prefix))
                {
                    return refuse("the new path lies inside another registered repo's root (" + prefix +
                                  "): a move between repos is not a rename of this repo's row");
                }
            }
            const bool old_on_disk = exists_under(repo.local_root, pair.from);
            const bool new_on_disk = exists_under(repo.local_root, pair.to);
            if (old_on_disk && new_on_disk)
            {
                return refuse("both the old and the new path exist on disk (a copy, not a rename)");
            }
            if (old_on_disk)
            {
                return refuse("the old path is still on disk and the new one is not: the rename on disk is not done");
            }
            if (!new_on_disk)
            {
                return refuse("the new path does not exist on disk");
            }
            const auto on_disk = disk_sha256(repo.local_root, pair.to);
            if (!on_disk)
            {
                return refuse("the new path could not be read");
            }
            if (*on_disk != pair.destination_hash)
            {
                return refuse("destination changed since the manifest (on disk " + on_disk->substr(0, 12) + ", the manifest says " +
                              pair.destination_hash.substr(0, 12) + ")");
            }
            return PairCheck{.state = PairState::Unmoved};
        }

        struct PairsSummary
        {
            std::int64_t unmoved = 0;
            std::int64_t moved = 0;
            std::vector<std::string> refused;
            nlohmann::json listed = nlohmann::json::array();
        };

        [[nodiscard]] std::expected<PairsSummary, Error> check_all_pairs(Database& db, const RenamePathParams& params, const RepoInfo& repo,
                                                                          std::size_t list_cap)
        {
            auto other_roots = other_root_prefixes(db, params.repo, repo);
            if (!other_roots)
            {
                return std::unexpected(other_roots.error());
            }
            PairsSummary summary;
            for (const auto* pair : pairs_by_file_id(params))
            {
                auto check = check_pair(db, repo, *pair, *other_roots);
                if (!check)
                {
                    return std::unexpected(check.error());
                }
                const char* state = check->state == PairState::Unmoved ? "to move" : check->state == PairState::Moved ? "moved" : "refused";
                summary.unmoved += check->state == PairState::Unmoved ? 1 : 0;
                summary.moved += check->state == PairState::Moved ? 1 : 0;
                if (check->state == PairState::Refused)
                {
                    summary.refused.push_back(check->reason);
                }
                if (summary.listed.size() < list_cap)
                {
                    summary.listed.push_back(nlohmann::json{{"fileId", pair->file_id}, {"from", pair->from}, {"to", pair->to}, {"state", state},
                                                            {"reason", check->reason}});
                }
            }
            return summary;
        }

        [[nodiscard]] Error manifest_refused(const PairsSummary& summary, std::size_t total, const std::string& when)
        {
            std::string first;
            for (std::size_t i = 0; i < summary.refused.size() && i < 5; ++i)
            {
                first += (first.empty() ? "" : "; ") + summary.refused[i];
            }
            return rename_error("the manifest does not apply" + when + ": " + std::to_string(summary.refused.size()) + " of " + std::to_string(total) +
                                " pair(s) refused -- " + first + (summary.refused.size() > 5 ? "; ..." : ""));
        }

        [[nodiscard]] std::expected<std::int64_t, Error> count_where(Database& db, const std::string& sql, std::int64_t id, const std::string& text)
        {
            auto stmt = Statement::create(db, sql);
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = stmt->bind(2, std::string_view(text)); !r)
            {
                return std::unexpected(r.error());
            }
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            return *row ? stmt->column_int64(0) : 0;
        }

        // memory_link / work_link rows of kind file whose target lies under the old prefix (repo-relative, or
        // absolute under the repo's local root).
        [[nodiscard]] std::expected<nlohmann::json, Error> links_into(Database& db, const RepoInfo& repo, const RenamePathParams& params)
        {
            nlohmann::json links = nlohmann::json::array();
            const std::string absolute_from = clean_prefix(repo.local_root) + "/" + params.from;
            const auto read = [&](const std::string& table, const std::string& owner_sql) -> std::expected<void, Error> {
                auto stmt = Statement::create(db, "SELECT " + owner_sql + ", target_id, relation FROM " + table +
                                                      " WHERE target_kind = 'file' ORDER BY target_id");
                if (!stmt)
                {
                    return std::unexpected(stmt.error());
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
                        return {};
                    }
                    const std::string target = stmt->column_text(1);
                    if (rebase_path_prefix(target, params.from, params.to) || rebase_path_prefix(target, absolute_from, absolute_from))
                    {
                        links.push_back(nlohmann::json{{"table", table}, {"owner", stmt->column_text(0)}, {"targetId", target},
                                                       {"relation", stmt->column_text(2)}});
                    }
                }
            };
            if (auto r = read("memory_link", "memory_id"); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = read("work_link", "owner_kind || ':' || owner_id"); !r)
            {
                return std::unexpected(r.error());
            }
            return links;
        }

        [[nodiscard]] std::expected<RenamePathParams, Error> context_params(const JobContext& context)
        {
            return parse_rename_path_params(context.params_json);
        }


        // One link row whose text names the old prefix.
        struct LinkRewrite
        {
            std::string table;       // memory_link | work_link
            std::string owner_kind;  // work_link only ("" for memory_link)
            std::string owner_id;    // memory_id | work owner_id
            std::string target_kind; // file | path
            std::string relation;
            std::string old_target;
            std::string new_target;
        };

        [[nodiscard]] std::string owner_label(const LinkRewrite& link)
        {
            return link.owner_kind.empty() ? link.owner_id : link.owner_kind + ":" + link.owner_id;
        }

        // Every memory_link / work_link row of kind file or path whose target is under the old prefix (repo-relative,
        // or absolute under the repo's local root), with its rewritten text. Read-only; table, then key order.
        [[nodiscard]] std::expected<std::vector<LinkRewrite>, Error> link_rewrites(Database& db, const RepoInfo& repo, const RenamePathParams& params)
        {
            std::vector<LinkRewrite> out;
            const std::string root = clean_prefix(repo.local_root);
            const std::string absolute_from = root + "/" + params.from;
            const std::string absolute_to = root + "/" + params.to;
            const auto read = [&](const std::string& table, const std::string& owner_columns) -> std::expected<void, Error> {
                // A cheap superset by LIKE (case-insensitive for ASCII, both separators); rebase_path_prefix decides.
                auto stmt = Statement::create(db, "SELECT " + owner_columns + ", target_kind, relation, target_id FROM " + table +
                                                      " WHERE target_kind IN ('file', 'path') AND lower(replace(target_id, '\\', '/')) LIKE ?1 ESCAPE '!' "
                                                      "ORDER BY " + owner_columns + ", target_kind, relation, target_id");
                if (!stmt)
                {
                    return std::unexpected(stmt.error());
                }
                const std::string pattern = "%" + like_literal(params.from) + "%";
                if (auto r = stmt->bind(1, std::string_view(pattern)); !r)
                {
                    return std::unexpected(r.error());
                }
                const bool work = table == "work_link";
                while (true)
                {
                    auto row = stmt->step();
                    if (!row)
                    {
                        return std::unexpected(row.error());
                    }
                    if (!*row)
                    {
                        return {};
                    }
                    LinkRewrite link{.table = table};
                    int column = 0;
                    if (work)
                    {
                        link.owner_kind = stmt->column_text(column++);
                    }
                    link.owner_id = stmt->column_text(column++);
                    link.target_kind = stmt->column_text(column++);
                    link.relation = stmt->column_text(column++);
                    link.old_target = stmt->column_text(column);
                    auto rebased = rebase_path_prefix(link.old_target, params.from, params.to);
                    if (!rebased)
                    {
                        rebased = rebase_path_prefix(link.old_target, absolute_from, absolute_to);
                    }
                    if (rebased && *rebased != link.old_target)
                    {
                        link.new_target = std::move(*rebased);
                        out.push_back(std::move(link));
                    }
                }
            };
            if (auto r = read("memory_link", "memory_id"); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = read("work_link", "owner_kind, owner_id"); !r)
            {
                return std::unexpected(r.error());
            }
            return out;
        }

        [[nodiscard]] nlohmann::json link_rewrite_json(const LinkRewrite& link)
        {
            return nlohmann::json{{"table", link.table},       {"owner", owner_label(link)}, {"targetKind", link.target_kind},
                                  {"relation", link.relation}, {"from", link.old_target},    {"to", link.new_target}};
        }

        // The job row's report_json, changed by `change` (the whole report). Inside the caller's transaction.
        template <typename Change>
        [[nodiscard]] std::expected<void, Error> update_job_report(Database& db, const std::string& job_id, Change change)
        {
            auto read = Statement::create(db, "SELECT report_json FROM job WHERE job_id = ?1");
            if (!read)
            {
                return std::unexpected(read.error());
            }
            if (auto r = read->bind(1, std::string_view(job_id)); !r)
            {
                return std::unexpected(r.error());
            }
            auto row = read->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                return std::unexpected(rename_error("job " + job_id + " has no row: the report is not written"));
            }
            auto report = nlohmann::json::parse(read->column_is_null(0) ? std::string("{}") : read->column_text(0), nullptr, false);
            if (report.is_discarded() || !report.is_object())
            {
                report = nlohmann::json::object();
            }
            change(report);
            auto write = Statement::create(db, "UPDATE job SET report_json = ?2 WHERE job_id = ?1");
            if (!write)
            {
                return std::unexpected(write.error());
            }
            if (auto r = write->bind(1, std::string_view(job_id)); !r)
            {
                return std::unexpected(r.error());
            }
            const std::string dumped = report.dump();
            if (auto r = write->bind(2, std::string_view(dumped)); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = write->step(); !r)
            {
                return std::unexpected(r.error());
            }
            return {};
        }

        // Binds `values` to ?1.. and runs the statement; the first column of the first row (0 when none) is returned.
        [[nodiscard]] std::expected<std::int64_t, Error> run_texts(Database& db, const std::string& sql, const std::vector<std::string>& values)
        {
            auto stmt = Statement::create(db, sql);
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            for (std::size_t i = 0; i < values.size(); ++i)
            {
                if (auto r = stmt->bind(static_cast<int>(i + 1), std::string_view(values[i])); !r)
                {
                    return std::unexpected(r.error());
                }
            }
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            return *row ? stmt->column_int64(0) : 0;
        }

        // The key columns of one link row, as a WHERE ending in "target_id = ?<n>" with ?1..?<n-1> bound to the key.
        struct LinkKey
        {
            std::string where;
            std::vector<std::string> values;
        };

        [[nodiscard]] LinkKey link_key(const LinkRewrite& link, const std::string& target)
        {
            if (link.table == "work_link")
            {
                return LinkKey{"owner_kind = ?1 AND owner_id = ?2 AND target_kind = ?3 AND relation = ?4 AND target_id = ?5",
                               {link.owner_kind, link.owner_id, link.target_kind, link.relation, target}};
            }
            return LinkKey{"memory_id = ?1 AND target_kind = ?2 AND relation = ?3 AND target_id = ?4",
                           {link.owner_id, link.target_kind, link.relation, target}};
        }

        // How many link texts of the given kinds still name the old prefix (what rewrite_links would change).
        [[nodiscard]] std::expected<std::vector<LinkRewrite>, Error> remaining_links(Database& db, const JobContext& context)
        {
            auto params = context_params(context);
            if (!params)
            {
                return std::unexpected(params.error());
            }
            auto repo = repo_info(db, params->repo);
            if (!repo)
            {
                return std::unexpected(repo.error());
            }
            if (!params->pairs.empty())
            {
                // Each pair is a one-file prefix.
                std::vector<LinkRewrite> all;
                for (const auto* pair : pairs_by_file_id(*params))
                {
                    auto links = link_rewrites(db, *repo, single_pair_params(*params, *pair));
                    if (!links)
                    {
                        return std::unexpected(links.error());
                    }
                    all.insert(all.end(), std::make_move_iterator(links->begin()), std::make_move_iterator(links->end()));
                }
                return all;
            }
            return link_rewrites(db, *repo, *params);
        }

        // rewrite_links: one batch (the link texts of a prefix are hundreds, not millions). A row whose rewritten twin
        // exists is dropped instead (the twin says the same thing). Each change is one audit entry of the job report.
        [[nodiscard]] std::expected<std::optional<std::string>, Error> rewrite_links(Database& db, const JobContext& context, const std::string&)
        {
            auto params = context_params(context);
            if (!params)
            {
                return std::unexpected(params.error());
            }
            if (!params->rewrite_links)
            {
                return std::optional<std::string>{};
            }
            auto links = remaining_links(db, context);
            if (!links)
            {
                return std::unexpected(links.error());
            }
            nlohmann::json audit = nlohmann::json::array();
            std::int64_t rewritten = 0;
            std::int64_t merged = 0;
            for (const auto& link : *links)
            {
                const LinkKey twin_key = link_key(link, link.new_target);
                auto twin = run_texts(db, "SELECT COUNT(*) FROM " + link.table + " WHERE " + twin_key.where, twin_key.values);
                if (!twin)
                {
                    return std::unexpected(twin.error());
                }
                const bool drop = *twin > 0;
                LinkKey old_key = link_key(link, link.old_target);
                std::expected<std::int64_t, Error> changed = 0;
                if (drop)
                {
                    changed = run_texts(db, "DELETE FROM " + link.table + " WHERE " + old_key.where, old_key.values);
                }
                else
                {
                    old_key.values.push_back(link.new_target);
                    changed = run_texts(db, "UPDATE " + link.table + " SET target_id = ?" + std::to_string(old_key.values.size()) + " WHERE " + old_key.where,
                                        old_key.values);
                }
                if (!changed)
                {
                    return std::unexpected(changed.error());
                }
                ++(drop ? merged : rewritten);
                auto entry = link_rewrite_json(link);
                entry["outcome"] = drop ? "merged" : "rewritten";
                audit.push_back(std::move(entry));
            }
            auto written = update_job_report(db, context.job_id, [&](nlohmann::json& report) {
                report["links"] = nlohmann::json{
                    {"rewritten", rewritten},
                    {"merged", merged},
                    {"audit", std::move(audit)},
                    {"rule", "memory_link / work_link target_id of kind file|path under the old prefix: the prefix text is replaced, the rest kept; "
                             "a row whose rewritten twin exists is dropped (merged); one audit entry per changed row"}};
            });
            if (!written)
            {
                return std::unexpected(written.error());
            }
            return std::optional<std::string>{};
        }

        [[nodiscard]] std::int64_t parse_id(const std::string& cursor)
        {
            return cursor.empty() ? 0 : std::stoll(cursor);
        }

        [[nodiscard]] std::expected<void, Error> exec_bound(Database& db, const std::string& sql, std::int64_t id, const std::string& a,
                                                            const std::string& b)
        {
            auto stmt = Statement::create(db, sql);
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = stmt->bind(2, std::string_view(a)); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = stmt->bind(3, std::string_view(b)); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = stmt->step(); !r)
            {
                return std::unexpected(r.error());
            }
            return {};
        }

        // The symbols of one file the map rewrites: {symbols, those whose qualified name map_qualified_name changes}.
        [[nodiscard]] std::expected<std::pair<std::int64_t, std::int64_t>, Error>
        count_name_changes(Database& db, std::int64_t file_id, const std::string& path, const std::vector<std::pair<std::string, std::string>>& map)
        {
            auto stmt = Statement::create(db, "SELECT qualified_name FROM symbol_current WHERE file_id = ?1 AND path = ?2");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, file_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = stmt->bind(2, std::string_view(path)); !r)
            {
                return std::unexpected(r.error());
            }
            std::pair<std::int64_t, std::int64_t> counts{0, 0};
            for (;;)
            {
                auto row = stmt->step();
                if (!row)
                {
                    return std::unexpected(row.error());
                }
                if (!*row)
                {
                    return counts;
                }
                const std::string name = stmt->column_text(0);
                ++counts.first;
                counts.second += map_qualified_name(name, map) != name ? 1 : 0;
            }
        }

        // ---- The pairs and the report ----------------------------------------------------------

        [[nodiscard]] nlohmann::json name_map_json(const std::vector<std::pair<std::string, std::string>>& map)
        {
            nlohmann::json out = nlohmann::json::object();
            for (const auto& [from, to] : map)
            {
                out[from] = to;
            }
            return out;
        }

        constexpr std::string_view kSymbolRule =
            "during the forced re-index each moved file's symbols that disappear are paired with the ones that appear: same kind, "
            "same qualified name after qualifiedNameMap, the n-th with the n-th in file order -- only when both sides hold the same "
            "number of them; one rename_map row (kind symbol_id) per pair. Memory and work links are not rewritten: their readers "
            "follow the pairs. An unpaired old symbol's links are not carried";

        // The job row's report_json, "symbols" section changed by `change` (created when absent). Inside the caller's
        // transaction. The report is the dry run's, written once at confirm and never again by the runner.
        template <typename Change>
        [[nodiscard]] std::expected<void, Error> update_symbol_report(Database& db, const std::string& job_id, const RenamePathParams& params, Change change)
        {
            auto read = Statement::create(db, "SELECT report_json FROM job WHERE job_id = ?1");
            if (!read)
            {
                return std::unexpected(read.error());
            }
            if (auto r = read->bind(1, std::string_view(job_id)); !r)
            {
                return std::unexpected(r.error());
            }
            auto row = read->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                return std::unexpected(rename_error("job " + job_id + " has no row: the symbol report is not written"));
            }
            auto report = nlohmann::json::parse(read->column_is_null(0) ? std::string("{}") : read->column_text(0), nullptr, false);
            if (report.is_discarded() || !report.is_object())
            {
                report = nlohmann::json::object();
            }
            auto& section = report["symbols"];
            if (!section.is_object())
            {
                section = nlohmann::json{{"qualifiedNameMap", name_map_json(params.qualified_name_map)},
                                         {"paired", 0},
                                         {"unpairedOld", 0},
                                         {"unpairedNew", 0},
                                         {"unpaired", nlohmann::json::array()},
                                         {"unpairedListedCap", kSymbolCarryListed},
                                         {"rule", kSymbolRule}};
            }
            change(section);
            auto write = Statement::create(db, "UPDATE job SET report_json = ?2 WHERE job_id = ?1");
            if (!write)
            {
                return std::unexpected(write.error());
            }
            if (auto r = write->bind(1, std::string_view(job_id)); !r)
            {
                return std::unexpected(r.error());
            }
            const std::string dumped = report.dump();
            if (auto r = write->bind(2, std::string_view(dumped)); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = write->step(); !r)
            {
                return std::unexpected(r.error());
            }
            return {};
        }

        // The hook index_file calls for one re-indexed file of the job's repo (inside its transaction): the pairs as
        // rename_map rows, the unpaired symbols into the report. A batch run again after a crash re-indexes files whose
        // ids are already the new ones: nothing disappears, nothing is written twice.
        [[nodiscard]] SymbolCarryHook carry_hook(const JobContext& context, const RenamePathParams& params, const RepoInfo& repo)
        {
            return [job_id = context.job_id, params, workspace_id = repo.workspace_id](Database& db, const SymbolCarryFile& file) -> std::expected<void, Error> {
                const SymbolPairing pairing = pair_symbols(file.before, file.after, params.qualified_name_map);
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
                if (pairing.unpaired.empty())
                {
                    return {};
                }
                return update_symbol_report(db, job_id, params, [&](nlohmann::json& section) {
                    auto& listed = section["unpaired"];
                    for (const auto& unpaired : pairing.unpaired)
                    {
                        const char* counter = unpaired.old_side ? "unpairedOld" : "unpairedNew";
                        section[counter] = section.value(counter, std::int64_t{0}) + 1;
                        if (listed.size() < kSymbolCarryListed)
                        {
                            listed.push_back(nlohmann::json{{"path", file.path},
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

        // After the re-index: the paired count from this job's own rename_map rows (exact after any resume).
        [[nodiscard]] std::expected<std::optional<std::string>, Error> symbol_report(Database& db, const JobContext& context, const std::string&)
        {
            auto params = context_params(context);
            if (!params)
            {
                return std::unexpected(params.error());
            }
            auto stmt = Statement::create(db, "SELECT COUNT(*) FROM rename_map WHERE kind = 'symbol_id' AND job_id = ?1");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, std::string_view(context.job_id)); !r)
            {
                return std::unexpected(r.error());
            }
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            const std::int64_t paired = *row ? stmt->column_int64(0) : 0;
            if (auto r = update_symbol_report(db, context.job_id, *params, [paired](nlohmann::json& section) { section["paired"] = paired; }); !r)
            {
                return std::unexpected(r.error());
            }
            return std::optional<std::string>{};
        }

        [[nodiscard]] bool is_symbol_id_text(std::string_view text)
        {
            return text.size() == 64 && std::all_of(text.begin(), text.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
        }

        // rename_map symbol_id rows: `column_in` = `value`, `column_out` read, newest first. By old_value the
        // (kind, old_value) index answers. By new_value there is no index (adding one is a schema step): the row is
        // found by a plain scan, and `kind || ''` keeps the planner off the kind index -- through it every symbol_id
        // row costs a lookup into the table.
        [[nodiscard]] std::expected<std::vector<std::string>, Error> carried_ids(Database& db, std::string_view column_in, std::string_view column_out,
                                                                                std::string_view value)
        {
            const std::string kind_test = column_in == "old_value" ? "kind = 'symbol_id'" : "kind || '' = 'symbol_id'";
            auto stmt = Statement::create(db, "SELECT " + std::string(column_out) + " FROM rename_map WHERE " + kind_test + " AND " +
                                                  std::string(column_in) + " = ?1 ORDER BY rename_id DESC");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, value); !r)
            {
                return std::unexpected(r.error());
            }
            std::vector<std::string> out;
            while (true)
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
                out.push_back(stmt->column_text(0));
            }
        }

        // A rename chain is followed at most this far (a rename and its reverse make a cycle; the visited set stops it).
        constexpr std::size_t kCarryChainLimit = 64;

        thread_local const SymbolCarryScope* t_active_carry = nullptr;

        // ---- the phases ------------------------------------------------------------------------------------------

        // Read-only: the folder rename must be done before a row moves.
        [[nodiscard]] std::expected<std::optional<std::string>, Error> check_disk(Database& db, const JobContext& context, const std::string&)
        {
            auto params = context_params(context);
            if (!params)
            {
                return std::unexpected(params.error());
            }
            auto repo = repo_info(db, params->repo);
            if (!repo)
            {
                return std::unexpected(repo.error());
            }
            auto not_done = root_move_not_done(db, params->repo, *repo);
            if (!not_done)
            {
                return std::unexpected(not_done.error());
            }
            if (*not_done)
            {
                return std::unexpected(rename_error(**not_done + " (nothing was written)"));
            }
            if (!params->pairs.empty())
            {
                // The whole manifest, again, before the copy and the first write.
                auto summary = check_all_pairs(db, *params, *repo, 0);
                if (!summary)
                {
                    return std::unexpected(summary.error());
                }
                if (!summary->refused.empty())
                {
                    return std::unexpected(manifest_refused(*summary, params->pairs.size(), " (nothing was written)"));
                }
                return std::optional<std::string>{};
            }
            auto rows = rows_under(db, repo->repo_id, params->from, 0, 0);
            if (!rows)
            {
                return std::unexpected(rows.error());
            }
            std::int64_t pending = 0;
            std::string sample;
            for (auto& row : *rows)
            {
                auto plan = plan_row(db, *repo, *params, std::move(row));
                if (!plan)
                {
                    return std::unexpected(plan.error());
                }
                if (plan->pending)
                {
                    if (++pending <= 3)
                    {
                        sample += (sample.empty() ? "" : ", ") + plan->row.path;
                    }
                }
            }
            if (pending > 0)
            {
                return std::unexpected(rename_error("the rename on disk is not done: " + std::to_string(pending) +
                                                    " file(s) are still at the old path (" + sample + ") and not at \"" + params->to +
                                                    "\"; rename the folder, then resume this job (nothing was written)"));
            }
            return std::optional<std::string>{};
        }

        [[nodiscard]] std::expected<std::optional<std::string>, Error> move_rows(Database& db, const JobContext& context, const std::string& cursor)
        {
            auto params = context_params(context);
            if (!params)
            {
                return std::unexpected(params.error());
            }
            auto repo = repo_info(db, params->repo);
            if (!repo)
            {
                return std::unexpected(repo.error());
            }
            if (!params->pairs.empty())
            {
                // The mutation boundary -- every pair of this batch is checked again inside the batch's own
                // transaction (an index run or an edit since check_disk); one refusal rolls the whole batch back.
                auto other_roots = other_root_prefixes(db, params->repo, *repo);
                if (!other_roots)
                {
                    return std::unexpected(other_roots.error());
                }
                const std::int64_t after = parse_id(cursor);
                std::int64_t last = after;
                int taken = 0;
                bool more = false;
                for (const auto* pair : pairs_by_file_id(*params))
                {
                    if (pair->file_id <= after)
                    {
                        continue;
                    }
                    if (taken == kRenamePathBatchRows)
                    {
                        more = true;
                        break;
                    }
                    ++taken;
                    last = pair->file_id;
                    auto check = check_pair(db, *repo, *pair, *other_roots);
                    if (!check)
                    {
                        return std::unexpected(check.error());
                    }
                    if (check->state == PairState::Moved)
                    {
                        continue; // this job's own move before a restart
                    }
                    if (check->state == PairState::Refused)
                    {
                        return std::unexpected(rename_error("move_rows: " + check->reason + " (this batch is rolled back; resume after fixing it)"));
                    }
                    if (auto r = move_file_row(db, repo->repo_id, pair->file_id, pair->from, pair->to); !r)
                    {
                        return std::unexpected(r.error());
                    }
                }
                return more ? std::optional<std::string>(std::to_string(last)) : std::optional<std::string>{};
            }
            auto rows = rows_under(db, repo->repo_id, params->from, parse_id(cursor), kRenamePathBatchRows);
            if (!rows)
            {
                return std::unexpected(rows.error());
            }
            const std::size_t read = rows->size();
            std::int64_t last = parse_id(cursor);
            for (auto& row : *rows)
            {
                last = row.file_id;
                auto plan = plan_row(db, *repo, *params, std::move(row));
                if (!plan)
                {
                    return std::unexpected(plan.error());
                }
                if (!plan->move || plan->pending)
                {
                    continue; // left as it is (the report lists it)
                }
                if (auto r = move_file_row(db, repo->repo_id, plan->row.file_id, plan->row.path, plan->new_path); !r)
                {
                    return std::unexpected(r.error());
                }
            }
            if (static_cast<int>(read) < kRenamePathBatchRows)
            {
                return std::optional<std::string>{};
            }
            return std::optional<std::string>(std::to_string(last));
        }

        [[nodiscard]] std::expected<std::optional<std::string>, Error> record_rename(Database& db, const JobContext& context, const std::string&)
        {
            auto params = context_params(context);
            if (!params)
            {
                return std::unexpected(params.error());
            }
            auto repo = repo_info(db, params->repo);
            if (!repo)
            {
                return std::unexpected(repo.error());
            }
            if (!params->pairs.empty())
            {
                // One repo_path_prefix row per pair whose row this job moved (one batch, with its cursor).
                const std::string now = utc_now();
                for (const auto* pair : pairs_by_file_id(*params))
                {
                    auto at = file_id_at(db, repo->repo_id, pair->to);
                    if (!at)
                    {
                        return std::unexpected(at.error());
                    }
                    if (!*at || **at != pair->file_id)
                    {
                        continue; // not moved: verify says so
                    }
                    auto added = add_rename(db, RenameMapEntry{.kind = "repo_path_prefix",
                                                               .old_value = pair->from,
                                                               .new_value = pair->to,
                                                               .workspace_id = repo->workspace_id,
                                                               .repo_id = repo->repo_id,
                                                               .job_id = context.job_id,
                                                               .created_at = now});
                    if (!added)
                    {
                        return std::unexpected(added.error());
                    }
                }
                return std::optional<std::string>{};
            }
            auto moved = rows_under(db, repo->repo_id, params->to, 0, 1);
            if (!moved)
            {
                return std::unexpected(moved.error());
            }
            if (moved->empty())
            {
                return std::optional<std::string>{}; // nothing lies under the new prefix: no row
            }
            auto added = add_rename(db, RenameMapEntry{.kind = "repo_path_prefix",
                                                       .old_value = params->from,
                                                       .new_value = params->to,
                                                       .workspace_id = repo->workspace_id,
                                                       .repo_id = repo->repo_id,
                                                       .job_id = context.job_id,
                                                       .created_at = utc_now()});
            if (!added)
            {
                return std::unexpected(added.error());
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
                        return std::unexpected(rename_error("no indexer was given to this job kind: the moved files are not re-indexed"));
                    }
                    auto params = context_params(context);
                    if (!params)
                    {
                        return std::unexpected(params.error());
                    }
                    auto repo = repo_info(db, params->repo);
                    if (!repo)
                    {
                        return std::unexpected(repo.error());
                    }
                    if (!params->pairs.empty())
                    {
                        // The moved rows of the manifest, file_id order; safe to repeat whole like the prefix batch.
                        const std::int64_t after = parse_id(cursor);
                        std::int64_t last = after;
                        int taken = 0;
                        bool more = false;
                        std::vector<std::string> paths;
                        for (const auto* pair : pairs_by_file_id(*params))
                        {
                            if (pair->file_id <= after)
                            {
                                continue;
                            }
                            if (taken == kRenamePathReindexBatch)
                            {
                                more = true;
                                break;
                            }
                            ++taken;
                            last = pair->file_id;
                            auto at = file_id_at(db, repo->repo_id, pair->to);
                            if (!at)
                            {
                                return std::unexpected(at.error());
                            }
                            if (*at && **at == pair->file_id && exists_under(repo->local_root, pair->to))
                            {
                                paths.push_back(pair->to);
                            }
                        }
                        if (!paths.empty())
                        {
                            const SymbolCarryScope carry(repo->repo_id, carry_hook(context, *params, *repo));
                            if (auto r = indexer.reindex(db, params->repo, repo->local_root, paths); !r)
                            {
                                return std::unexpected(r.error());
                            }
                        }
                        return more ? std::optional<std::string>(std::to_string(last)) : std::optional<std::string>{};
                    }
                    auto rows = rows_under(db, repo->repo_id, params->to, parse_id(cursor), kRenamePathReindexBatch);
                    if (!rows)
                    {
                        return std::unexpected(rows.error());
                    }
                    std::vector<std::string> paths;
                    for (const auto& row : *rows)
                    {
                        if (exists_under(repo->local_root, row.path))
                        {
                            paths.push_back(row.path);
                        }
                    }
                    if (!paths.empty())
                    {
                        // Every index_file of this repo inside the call pairs its file's old and new symbols.
                        const SymbolCarryScope carry(repo->repo_id, carry_hook(context, *params, *repo));
                        if (auto r = indexer.reindex(db, params->repo, repo->local_root, paths); !r)
                        {
                            return std::unexpected(r.error());
                        }
                    }
                    if (static_cast<int>(rows->size()) < kRenamePathReindexBatch)
                    {
                        return std::optional<std::string>{};
                    }
                    return std::optional<std::string>(std::to_string(rows->back().file_id));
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
                        return std::unexpected(rename_error("no indexer was given to this job kind: the repo's edges are not resolved"));
                    }
                    auto params = context_params(context);
                    if (!params)
                    {
                        return std::unexpected(params.error());
                    }
                    // The runner's cursor "" means "the phase's start"; the resolver's own first cursor is "" too, and
                    // its later ones are never empty, so the two spellings line up.
                    return indexer.resolve(db, params->repo, cursor);
                },
                .own_transactions = true,
            };
        }

        [[nodiscard]] std::expected<std::optional<std::string>, Error> verify(Database& db, const JobContext& context, const std::string&)
        {
            auto params = context_params(context);
            if (!params)
            {
                return std::unexpected(params.error());
            }
            auto repo = repo_info(db, params->repo);
            if (!repo)
            {
                return std::unexpected(repo.error());
            }
            if (!params->pairs.empty())
            {
                // Every pair's row is at its new path (with its own file_id); then the same link check as below.
                std::int64_t unmoved = 0;
                std::string first;
                for (const auto* pair : pairs_by_file_id(*params))
                {
                    auto at = file_id_at(db, repo->repo_id, pair->to);
                    if (!at)
                    {
                        return std::unexpected(at.error());
                    }
                    if (!*at || **at != pair->file_id)
                    {
                        if (++unmoved == 1)
                        {
                            first = pair->from + " -> " + pair->to;
                        }
                    }
                }
                if (unmoved > 0)
                {
                    return std::unexpected(rename_error("verify: " + std::to_string(unmoved) + " pair(s) of the manifest are not moved (first: " + first +
                                                        "); resume the job"));
                }
                if (params->rewrite_links)
                {
                    auto left = remaining_links(db, context);
                    if (!left)
                    {
                        return std::unexpected(left.error());
                    }
                    if (!left->empty())
                    {
                        return std::unexpected(rename_error("verify: " + std::to_string(left->size()) + " link text(s) still name an old path (first: " +
                                                            left->front().old_target + "); resume the job"));
                    }
                }
                return std::optional<std::string>{};
            }
            auto rows = rows_under(db, repo->repo_id, params->from, 0, 0);
            if (!rows)
            {
                return std::unexpected(rows.error());
            }
            std::int64_t unmoved = 0;
            for (auto& row : *rows)
            {
                auto plan = plan_row(db, *repo, *params, std::move(row));
                if (!plan)
                {
                    return std::unexpected(plan.error());
                }
                unmoved += plan->move ? 1 : 0;
            }
            if (unmoved > 0)
            {
                return std::unexpected(rename_error("verify: " + std::to_string(unmoved) + " row(s) under \"" + params->from +
                                                    "\" whose new path exists were not moved; resume the job"));
            }
            if (params->rewrite_links)
            {
                auto left = remaining_links(db, context);
                if (!left)
                {
                    return std::unexpected(left.error());
                }
                if (!left->empty())
                {
                    return std::unexpected(rename_error("verify: " + std::to_string(left->size()) + " link text(s) still name \"" + params->from +
                                                        "\" (first: " + left->front().old_target + "); resume the job"));
                }
            }
            return std::optional<std::string>{};
        }

        // ---- The manifest's parse and dry run --------------------------------------------------------------

        [[nodiscard]] std::expected<std::vector<RenamePathPair>, Error> parse_pairs(const nlohmann::json& list)
        {
            if (!list.is_array() || list.empty())
            {
                return std::unexpected(rename_error("pairs must be a non-empty array of {from, to, fileId, indexedHash, destinationHash}"));
            }
            std::vector<RenamePathPair> pairs;
            std::map<std::string, std::size_t> from_at;
            std::map<std::string, std::size_t> to_at;
            std::map<std::int64_t, std::size_t> id_at;
            for (std::size_t i = 0; i < list.size(); ++i)
            {
                const auto& item = list[i];
                const std::string where = "pairs[" + std::to_string(i) + "]";
                if (!item.is_object())
                {
                    return std::unexpected(rename_error(where + " is not an object"));
                }
                const auto text = [&item](const char* key) {
                    return item.contains(key) && item[key].is_string() ? item[key].get<std::string>() : std::string{};
                };
                RenamePathPair pair{.from = clean_prefix(text("from")), .to = clean_prefix(text("to"))};
                for (const auto* path : {&pair.from, &pair.to})
                {
                    if (path->empty() || looks_absolute(*path) || has_dot_dot(*path))
                    {
                        return std::unexpected(rename_error(where + ": from and to must be repo-relative paths without \"..\" (got \"" + pair.from +
                                                            "\" -> \"" + pair.to + "\")"));
                    }
                }
                if (pair.from == pair.to)
                {
                    return std::unexpected(rename_error(where + ": from and to are the same path"));
                }
                if (!item.contains("fileId") || !item["fileId"].is_number_integer() || item["fileId"].get<std::int64_t>() <= 0)
                {
                    return std::unexpected(rename_error(where + ": fileId must be the row's file id (a positive integer)"));
                }
                pair.file_id = item["fileId"].get<std::int64_t>();
                pair.indexed_hash = text("indexedHash");
                pair.destination_hash = text("destinationHash");
                if (!is_symbol_id_text(pair.indexed_hash))
                {
                    return std::unexpected(rename_error(where + ": indexedHash must be the row's indexed blob id (64 lowercase hex characters)"));
                }
                if (!is_symbol_id_text(pair.destination_hash))
                {
                    return std::unexpected(rename_error(where + ": destinationHash must be the sha256 of the new path on disk (64 lowercase hex characters)"));
                }
                if (from_at.contains(pair.from))
                {
                    return std::unexpected(rename_error(where + ": \"" + pair.from + "\" is the source of two pairs (one-to-many): one file cannot become two"));
                }
                if (to_at.contains(pair.to))
                {
                    return std::unexpected(rename_error(where + ": \"" + pair.to + "\" is the destination of two pairs (many-to-one): two files cannot become one"));
                }
                if (id_at.contains(pair.file_id))
                {
                    return std::unexpected(rename_error(where + ": fileId " + std::to_string(pair.file_id) + " is in two pairs"));
                }
                from_at[pair.from] = i;
                to_at[pair.to] = i;
                id_at[pair.file_id] = i;
                pairs.push_back(std::move(pair));
            }
            for (const auto& pair : pairs)
            {
                if (from_at.contains(pair.to))
                {
                    return std::unexpected(rename_error("\"" + pair.to + "\" is both a destination and another pair's source (a chain, a swap or a cycle): "
                                                        "move the row that holds it first, in its own job (a swap or a cycle through a temporary path)"));
                }
            }
            return pairs;
        }

        [[nodiscard]] nlohmann::json pairs_json(const std::vector<RenamePathPair>& pairs)
        {
            nlohmann::json out = nlohmann::json::array();
            for (const auto& pair : pairs)
            {
                out.push_back(nlohmann::json{{"from", pair.from},
                                             {"to", pair.to},
                                             {"fileId", pair.file_id},
                                             {"indexedHash", pair.indexed_hash},
                                             {"destinationHash", pair.destination_hash}});
            }
            return out;
        }

        // The dry run of a manifest: every pair must apply now (else the whole manifest is refused, nothing stored).
        [[nodiscard]] std::expected<JobDryRun, Error> pairs_dry_run(Database& db, const RenamePathParams& params, const RepoInfo& repo)
        {
            constexpr std::size_t kListed = 500;
            constexpr std::size_t kLinkSample = 10;
            auto summary = check_all_pairs(db, params, repo, kListed);
            if (!summary)
            {
                return std::unexpected(summary.error());
            }
            if (!summary->refused.empty())
            {
                return std::unexpected(manifest_refused(*summary, params.pairs.size(), ""));
            }
            nlohmann::json links = nlohmann::json::array();
            for (const auto* pair : pairs_by_file_id(params))
            {
                auto into = links_into(db, repo, single_pair_params(params, *pair));
                if (!into)
                {
                    return std::unexpected(into.error());
                }
                for (auto& link : *into)
                {
                    links.push_back(std::move(link));
                }
            }
            std::int64_t link_texts = 0;
            nlohmann::json link_rewrite = nullptr;
            if (params.rewrite_links)
            {
                std::vector<LinkRewrite> rewrites;
                for (const auto* pair : pairs_by_file_id(params))
                {
                    auto one = link_rewrites(db, repo, single_pair_params(params, *pair));
                    if (!one)
                    {
                        return std::unexpected(one.error());
                    }
                    rewrites.insert(rewrites.end(), one->begin(), one->end());
                }
                link_texts = static_cast<std::int64_t>(rewrites.size());
                nlohmann::json sample = nlohmann::json::array();
                for (const auto& link : rewrites)
                {
                    if (sample.size() < kLinkSample)
                    {
                        sample.push_back(link_rewrite_json(link));
                    }
                }
                link_rewrite = nlohmann::json{{"count", link_texts}, {"sample", std::move(sample)}, {"sampleCap", kLinkSample}};
            }
            auto root_move = root_move_not_done(db, params.repo, repo);
            if (!root_move)
            {
                return std::unexpected(root_move.error());
            }
            const std::int64_t total = static_cast<std::int64_t>(params.pairs.size());
            nlohmann::json report{
                {"kind", kRenamePathKind},
                {"mode", "pairs"},
                {"repo", params.repo},
                {"localRoot", repo.local_root},
                {"pairs", total},
                {"rowsToMove", summary->unmoved},
                {"rowsAlreadyMoved", summary->moved},
                {"rowsLeft", 0},
                {"move", std::move(summary->listed)},
                {"listedCap", kListed},
                {"rule", "every pair moves its row only while the row at `from` is still fileId with indexedHash, `to` is on disk with "
                         "destinationHash, `from` is gone from disk, no other row holds `to` and `to` is not inside another registered repo's root; "
                         "the dry run, APPLY (check_disk, nothing written) and each move batch (rolled back) check it again. file_id is kept, so "
                         "file_state and the version trail stay; an edited destination becomes a new version of the same file"},
                {"linksIntoPrefix", std::move(links)},
                {"linkRewrite", link_rewrite},
                {"afterApply", "the moved files are re-indexed (their symbol ids hash the path) and the repo's edges resolved again"},
                {"qualifiedNameMap", name_map_json(params.qualified_name_map)},
                {"symbolRule", kSymbolRule},
                {"steps", nlohmann::json::array({"confirm with expectedCount (PREPARE): the repo is held and the job waits at prepared",
                                                 "the files are already moved on disk (the manifest's destinationHash binds what is there)",
                                                 "resume the job (APPLY)"})},
                {"reverse", nlohmann::json{{"how", "the same manifest with every from and to swapped, after moving the files back unchanged"}}},
                {"expectedCount", total + link_texts},
                {"rootMoveNotDone", *root_move ? nlohmann::json(**root_move) : nlohmann::json(nullptr)},
            };
            return JobDryRun{.report_json = report.dump(), .expected_count = total + link_texts, .repos = {params.repo}};
        }
    } // namespace

    std::string rename_path_params_json(const RenamePathParams& params)
    {
        nlohmann::json json{{"repo", params.repo}, {"from", params.from}, {"to", params.to}};
        if (!params.pairs.empty())
        {
            json = nlohmann::json{{"repo", params.repo}, {"pairs", pairs_json(params.pairs)}}; // no from / to
        }
        if (!params.qualified_name_map.empty())
        {
            json["qualifiedNameMap"] = name_map_json(params.qualified_name_map);
        }
        if (params.rewrite_links)
        {
            json["rewriteLinks"] = true;
        }
        return json.dump();
    }

    std::expected<RenamePathParams, Error> parse_rename_path_params(std::string_view params_json)
    {
        const auto json = nlohmann::json::parse(params_json, nullptr, false);
        if (json.is_discarded() || !json.is_object())
        {
            return std::unexpected(rename_error("params are not a JSON object"));
        }
        const auto text = [&json](const char* key) {
            return json.contains(key) && json[key].is_string() ? json[key].get<std::string>() : std::string{};
        };
        RenamePathParams params{.repo = text("repo"), .from = clean_prefix(text("from")), .to = clean_prefix(text("to"))};
        if (params.repo.empty())
        {
            return std::unexpected(rename_error("`repo` (workspace/repo) is required"));
        }
        // A manifest of pairs instead of one prefix.
        const bool pairs_mode = json.contains("pairs") && !json["pairs"].is_null();
        if (pairs_mode)
        {
            if (!params.from.empty() || !params.to.empty())
            {
                return std::unexpected(rename_error("give either from/to (one prefix) or pairs (a manifest), not both"));
            }
            auto pairs = parse_pairs(json["pairs"]);
            if (!pairs)
            {
                return std::unexpected(pairs.error());
            }
            params.pairs = std::move(*pairs);
        }
        for (const auto* prefix : {&params.from, &params.to})
        {
            if (!pairs_mode && (prefix->empty() || looks_absolute(*prefix) || has_dot_dot(*prefix)))
            {
                return std::unexpected(rename_error("from and to must be repo-relative paths without \"..\" (got \"" + params.from + "\" -> \"" +
                                                    params.to + "\")"));
            }
        }
        if (!pairs_mode && (rebase_path_prefix(params.to, params.from, params.from) || rebase_path_prefix(params.from, params.to, params.to)))
        {
            return std::unexpected(rename_error("\"" + params.from + "\" -> \"" + params.to +
                                                "\": one lies inside the other (or they are the same path); a rename needs two separate places"));
        }
        if (json.contains("qualifiedNameMap") && !json["qualifiedNameMap"].is_null())
        {
            const auto& map = json["qualifiedNameMap"];
            if (!map.is_object())
            {
                return std::unexpected(rename_error("qualifiedNameMap must be an object of qualified-name prefixes, e.g. {\"Oldname::\": \"kaarne::\"}"));
            }
            for (const auto& [key, value] : map.items())
            {
                if (key.empty() || !value.is_string() || value.get<std::string>().empty() || value.get<std::string>() == key)
                {
                    return std::unexpected(rename_error("qualifiedNameMap: \"" + key +
                                                        "\" must map to a different, non-empty prefix (both sides are text, e.g. \"Oldname::\": \"kaarne::\")"));
                }
                params.qualified_name_map.emplace_back(key, value.get<std::string>());
            }
        }
        if (json.contains("rewriteLinks") && !json["rewriteLinks"].is_null())
        {
            if (!json["rewriteLinks"].is_boolean())
            {
                return std::unexpected(rename_error("rewriteLinks must be true or false"));
            }
            params.rewrite_links = json["rewriteLinks"].get<bool>();
        }
        return params;
    }

    RenamePathParams reversed_rename_path_params(const RenamePathParams& params)
    {
        RenamePathParams reverse{.repo = params.repo, .from = params.to, .to = params.from, .rewrite_links = params.rewrite_links};
        for (const auto& [from, to] : params.qualified_name_map)
        {
            reverse.qualified_name_map.emplace_back(to, from);
        }
        for (const auto& pair : params.pairs) // moved back unchanged, so both hashes are the destination's
        {
            reverse.pairs.push_back(RenamePathPair{.from = pair.to,
                                                   .to = pair.from,
                                                   .file_id = pair.file_id,
                                                   .indexed_hash = pair.destination_hash,
                                                   .destination_hash = pair.destination_hash});
        }
        return reverse;
    }

    std::expected<JobDryRun, Error> rename_path_dry_run(Database& db, const RenamePathParams& params)
    {
        auto repo = repo_info(db, params.repo);
        if (!repo)
        {
            return std::unexpected(repo.error());
        }
        if (!params.pairs.empty())
        {
            return pairs_dry_run(db, params, *repo);
        }
        auto rows = rows_under(db, repo->repo_id, params.from, 0, 0);
        if (!rows)
        {
            return std::unexpected(rows.error());
        }
        constexpr std::size_t kListed = 500;
        constexpr std::size_t kLinkSample = 10;
        nlohmann::json to_move = nlohmann::json::array();
        nlohmann::json left = nlohmann::json::array();
        std::int64_t move_count = 0;
        std::int64_t pending_count = 0;
        std::int64_t left_count = 0;
        std::int64_t symbol_rows = 0;
        std::int64_t current_rows = 0;
        std::int64_t dirty_rows = 0;
        std::int64_t name_changed_rows = 0; // current symbols of the moved files whose qualified name the map rewrites
        for (auto& row : *rows)
        {
            auto plan = plan_row(db, *repo, params, std::move(row));
            if (!plan)
            {
                return std::unexpected(plan.error());
            }
            if (!plan->move)
            {
                ++left_count;
                if (left.size() < kListed)
                {
                    left.push_back(nlohmann::json{{"fileId", plan->row.file_id}, {"path", plan->row.path}, {"newPath", plan->new_path},
                                                  {"reason", plan->reason}});
                }
                continue;
            }
            ++move_count;
            pending_count += plan->pending ? 1 : 0;
            if (to_move.size() < kListed)
            {
                to_move.push_back(nlohmann::json{{"fileId", plan->row.file_id}, {"from", plan->row.path}, {"to", plan->new_path},
                                                 {"onDisk", plan->pending ? "rename pending" : "renamed"}});
            }
            auto symbols = count_where(db, "SELECT COUNT(*) FROM symbol WHERE repo_id = ?1 AND path = ?2", repo->repo_id, plan->row.path);
            auto current = count_where(db, "SELECT COUNT(*) FROM symbol_current WHERE file_id = ?1 AND path = ?2", plan->row.file_id, plan->row.path);
            auto dirty = count_where(db, "SELECT COUNT(*) FROM dirty_path WHERE repo_id = ?1 AND path = ?2", repo->repo_id, plan->row.path);
            if (!symbols || !current || !dirty)
            {
                return std::unexpected(!symbols ? symbols.error() : !current ? current.error() : dirty.error());
            }
            symbol_rows += *symbols;
            current_rows += *current;
            dirty_rows += *dirty;
            if (!params.qualified_name_map.empty())
            {
                auto changes = count_name_changes(db, plan->row.file_id, plan->row.path, params.qualified_name_map);
                if (!changes)
                {
                    return std::unexpected(changes.error());
                }
                name_changed_rows += changes->second;
            }
        }
        auto links = links_into(db, *repo, params);
        if (!links)
        {
            return std::unexpected(links.error());
        }
        const RenamePathParams reverse = reversed_rename_path_params(params);
        // The link texts the rewrite_links step would change (counted in expectedCount, a sample listed).
        // A warning only -- it changes no count and refuses nothing here; APPLY's check_disk refuses.
        auto root_move = root_move_not_done(db, params.repo, *repo);
        if (!root_move)
        {
            return std::unexpected(root_move.error());
        }
        std::int64_t link_texts = 0;
        nlohmann::json link_rewrite = nullptr;
        if (params.rewrite_links)
        {
            auto rewrites = link_rewrites(db, *repo, params);
            if (!rewrites)
            {
                return std::unexpected(rewrites.error());
            }
            link_texts = static_cast<std::int64_t>(rewrites->size());
            std::int64_t work_texts = 0;
            nlohmann::json sample = nlohmann::json::array();
            for (const auto& link : *rewrites)
            {
                work_texts += link.table == "work_link" ? 1 : 0;
                if (sample.size() < kLinkSample)
                {
                    sample.push_back(link_rewrite_json(link));
                }
            }
            link_rewrite = nlohmann::json{
                {"count", link_texts},
                {"workLink", work_texts},
                {"memoryLink", link_texts - work_texts},
                {"sample", std::move(sample)},
                {"sampleCap", kLinkSample},
                {"rule", "memory_link / work_link target_id of kind file|path under \"" + params.from + "\" (repo-relative, or absolute under the repo's local "
                         "root) get the prefix replaced by \"" + params.to + "\", the rest kept; a row whose rewritten twin exists is dropped; one "
                         "audit entry per changed row in the job report (\"links\"); a second run changes nothing"}};
        }
        nlohmann::json report{
            {"kind", kRenamePathKind},
            {"repo", params.repo},
            {"from", params.from},
            {"to", params.to},
            {"localRoot", repo->local_root},
            {"rowsToMove", move_count},
            {"rowsToMoveAfterYourRename", pending_count},
            {"rowsLeft", left_count},
            {"move", std::move(to_move)},
            {"left", std::move(left)},
            {"listedCap", kListed},
            {"dependentRows", nlohmann::json{{"file.path", move_count}, {"symbol.path", symbol_rows}, {"symbol_current.path", current_rows},
                                             {"dirty_path.path", dirty_rows}}},
            {"rule", "a row moves only when its new path exists on disk, its old one does not and no other row holds the new path; "
                     "file_id is kept, so file_state and the version trail stay; every other row is listed under left and not touched"},
            {"linksIntoPrefix", *links},
            {"linksRule", params.rewrite_links ? "memory and work links of kind file are listed; their texts (kind file and path) are rewritten by the "
                                                 "rewrite_links step (see linkRewrite)"
                                               : "memory and work links of kind file are listed, not rewritten by rename_path (pass rewriteLinks / "
                                                 "--rewrite-links to rewrite their texts)"},
            {"linkRewrite", link_rewrite},
            {"afterApply", "the moved files are re-indexed (their symbol ids hash the path) and the repo's edges resolved again; "
                           "the new symbols wait for the embedding backfill"},
            {"qualifiedNameMap", name_map_json(params.qualified_name_map)},
            {"symbolRule", kSymbolRule},
            {"symbolsAfterApply", "the job report's \"symbols\" section counts the paired and the unpaired symbols and lists the unpaired ones"},
            {"symbolPairing",
             nlohmann::json{
                 {"symbolsInMovedFiles", current_rows},
                 {"nameChangedByMap", name_changed_rows},
                 {"pairWithMap", current_rows},
                 {"pairWithoutMap", current_rows - name_changed_rows},
                 {"note", "an estimate from the old symbols, before the new files are indexed: it assumes the move changes a qualified name only where "
                          "the map rewrites it (and adds or removes no symbol). With the map the namespace-renamed symbols pair; without it they "
                          "stay unpaired. Pass --name-map Old::=New:: when the names change; the real count is the job report's symbols section"}}},
            {"steps", nlohmann::json::array({"confirm with expectedCount (PREPARE): the repo is held and the job waits at prepared",
                                             "rename \"" + params.from + "\" to \"" + params.to + "\" on disk yourself",
                                             "resume the job (APPLY)"})},
            {"reverse", nlohmann::json{{"from", reverse.from}, {"to", reverse.to},
                                       {"how", "the same job with from and to swapped, after renaming the folder back"}}},
            {"expectedCount", move_count + link_texts},
            {"rootMoveNotDone", *root_move ? nlohmann::json(**root_move) : nlohmann::json(nullptr)},
        };
        return JobDryRun{.report_json = report.dump(), .expected_count = move_count + link_texts, .repos = {params.repo}};
    }

    JobKind rename_path_job_kind(RenamePathIndexer indexer)
    {
        JobKind kind;
        kind.kind = std::string(kRenamePathKind);
        kind.dry_run = [](Database& db, const JobContext& context) -> std::expected<JobDryRun, Error> {
            auto params = context_params(context);
            if (!params)
            {
                return std::unexpected(params.error());
            }
            return rename_path_dry_run(db, *params);
        };
        kind.pause_after_prepare = true; // PREPARE holds the repo; the folder is renamed; resume is APPLY
        kind.phases.push_back(JobPhase{.name = "check_disk", .writes = false, .run_batch = check_disk});
        kind.phases.push_back(JobPhase{.name = "move_rows", .writes = true, .run_batch = move_rows});
        kind.phases.push_back(JobPhase{.name = "record_rename", .writes = true, .run_batch = record_rename});
        kind.phases.push_back(JobPhase{.name = "rewrite_links", .writes = true, .run_batch = rewrite_links});
        kind.phases.push_back(reindex_phase(indexer));
        kind.phases.push_back(resolve_phase(std::move(indexer)));
        kind.phases.push_back(JobPhase{.name = "symbol_report", .writes = true, .run_batch = symbol_report});
        kind.phases.push_back(JobPhase{.name = "verify", .writes = false, .run_batch = verify});
        return kind;
    }

    std::expected<void, Error> move_file_row(Database& db, std::int64_t repo_id, std::int64_t file_id, const std::string& from, const std::string& to)
    {
        if (auto r = exec_bound(db, "UPDATE file SET path = ?3 WHERE file_id = ?1 AND path = ?2", file_id, from, to); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = exec_bound(db, "UPDATE symbol_current SET path = ?3 WHERE file_id = ?1 AND path = ?2", file_id, from, to); !r)
        {
            return std::unexpected(r.error());
        }
        // symbol (the append-only history) carries no file_id: the repo and the exact old path name its rows.
        if (auto r = exec_bound(db, "UPDATE symbol SET path = ?3 WHERE repo_id = ?1 AND path = ?2", repo_id, from, to); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = exec_bound(db, "INSERT INTO dirty_path (repo_id, path, marked_at) SELECT repo_id, ?3, marked_at FROM dirty_path "
                                    "WHERE repo_id = ?1 AND path = ?2 ON CONFLICT(repo_id, path) DO NOTHING",
                                repo_id, from, to);
            !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = exec_bound(db, "DELETE FROM dirty_path WHERE repo_id = ?1 AND path = ?2 AND ?3 <> ''", repo_id, from, to); !r)
        {
            return std::unexpected(r.error());
        }
        // A row moved to its new place is live there -- its kept-as-missing record goes, in the
        // same transaction as the move (only when the row really is at `to` now).
        auto clear_kept = Statement::create(db, "DELETE FROM file_kept WHERE file_id = ?1 AND EXISTS (SELECT 1 FROM file WHERE file_id = ?1 AND path = ?2)");
        if (!clear_kept)
        {
            return std::unexpected(clear_kept.error());
        }
        if (auto r = clear_kept->bind(1, file_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = clear_kept->bind(2, std::string_view(to)); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = clear_kept->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return {};
    }

    std::expected<void, Error> forget_extraction_cache(Database& db, std::string_view blob_id)
    {
        auto stmt = Statement::create(db, "DELETE FROM extraction WHERE blob_id = ?1");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, blob_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return {};
    }

    std::expected<std::optional<std::string>, Error> file_row_path(Database& db, std::int64_t file_id)
    {
        auto stmt = Statement::create(db, "SELECT path FROM file WHERE file_id = ?1");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, file_id); !r)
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
            return std::nullopt;
        }
        return stmt->column_text(0);
    }

    std::expected<std::optional<FileRowNow>, Error> file_row_now(Database& db, std::int64_t file_id)
    {
        auto stmt = Statement::create(db, "SELECT f.path, COALESCE(s.blob_id, '') FROM file f LEFT JOIN file_state s ON s.file_id = f.file_id WHERE f.file_id = ?1");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, file_id); !r)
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
            return std::optional<FileRowNow>();
        }
        return std::optional<FileRowNow>(FileRowNow{.path = stmt->column_text(0), .blob_id = stmt->column_text(1)});
    }


    std::string map_qualified_name(std::string_view qualified_name, const std::vector<std::pair<std::string, std::string>>& map)
    {
        const auto trim_separator = [](std::string_view text) {
            while (!text.empty() && (text.back() == ':' || text.back() == '.' || text.back() == '/'))
            {
                text.remove_suffix(1);
            }
            return text;
        };
        const std::pair<std::string, std::string>* best = nullptr;
        bool bare = false;
        for (const auto& entry : map)
        {
            const std::string_view from = entry.first;
            const bool prefix = qualified_name.starts_with(from);
            const std::string_view stem = trim_separator(from);
            const bool whole = stem.size() < from.size() && !stem.empty() && qualified_name == stem;
            if ((prefix || whole) && (best == nullptr || from.size() > best->first.size()))
            {
                best = &entry;
                bare = !prefix;
            }
        }
        if (best == nullptr)
        {
            return std::string(qualified_name);
        }
        if (bare)
        {
            return std::string(trim_separator(best->second));
        }
        return best->second + std::string(qualified_name.substr(best->first.size()));
    }

    SymbolPairing pair_symbols(std::vector<CarriedSymbol> before, std::vector<CarriedSymbol> after,
                               const std::vector<std::pair<std::string, std::string>>& map)
    {
        const auto by_position = [](const CarriedSymbol& a, const CarriedSymbol& b) {
            return a.start_byte != b.start_byte ? a.start_byte < b.start_byte : a.symbol_id < b.symbol_id;
        };
        std::sort(before.begin(), before.end(), by_position);
        std::sort(after.begin(), after.end(), by_position);
        std::unordered_set<std::string> before_ids;
        std::unordered_set<std::string> after_ids;
        for (const auto& symbol : before)
        {
            before_ids.insert(symbol.symbol_id);
        }
        for (const auto& symbol : after)
        {
            after_ids.insert(symbol.symbol_id);
        }
        // key = kind + '\n' + qualified name (mapped on the old side); std::map keeps the output order stable.
        std::map<std::string, std::vector<const CarriedSymbol*>> gone;
        std::map<std::string, std::vector<const CarriedSymbol*>> came;
        for (const auto& symbol : before)
        {
            if (!after_ids.contains(symbol.symbol_id))
            {
                gone[symbol.kind + '\n' + map_qualified_name(symbol.qualified_name, map)].push_back(&symbol);
            }
        }
        for (const auto& symbol : after)
        {
            if (!before_ids.contains(symbol.symbol_id))
            {
                came[symbol.kind + '\n' + symbol.qualified_name].push_back(&symbol);
            }
        }
        SymbolPairing out;
        for (const auto& [key, old_side] : gone)
        {
            const auto match = came.find(key);
            const std::size_t appeared = match == came.end() ? 0 : match->second.size();
            if (appeared == old_side.size())
            {
                for (std::size_t i = 0; i < old_side.size(); ++i)
                {
                    out.pairs.emplace_back(old_side[i]->symbol_id, match->second[i]->symbol_id);
                }
                continue;
            }
            const std::string reason = appeared == 0
                                           ? std::string("no symbol of the same kind and qualified name (after the map) appeared in the file")
                                           : std::to_string(old_side.size()) + " disappeared and " + std::to_string(appeared) +
                                                 " appeared with this kind and name: not paired by a guess";
            for (const auto* symbol : old_side)
            {
                out.unpaired.push_back(UnpairedSymbol{.symbol = *symbol, .old_side = true, .reason = reason});
            }
            if (match != came.end())
            {
                for (const auto* symbol : match->second)
                {
                    out.unpaired.push_back(UnpairedSymbol{.symbol = *symbol, .old_side = false, .reason = reason});
                }
            }
        }
        for (const auto& [key, new_side] : came)
        {
            if (gone.contains(key))
            {
                continue; // paired or listed above
            }
            for (const auto* symbol : new_side)
            {
                out.unpaired.push_back(
                    UnpairedSymbol{.symbol = *symbol, .old_side = false, .reason = "new: no symbol of this kind and qualified name disappeared"});
            }
        }
        return out;
    }

    SymbolCarryScope::SymbolCarryScope(std::int64_t repo_id, SymbolCarryHook hook)
        : repo_id_(repo_id), hook_(std::move(hook)), previous_(t_active_carry)
    {
        t_active_carry = this;
    }

    SymbolCarryScope::~SymbolCarryScope()
    {
        t_active_carry = previous_;
    }

    const SymbolCarryHook* active_symbol_carry(std::int64_t repo_id)
    {
        const SymbolCarryScope* scope = t_active_carry;
        return scope != nullptr && scope->repo_id_ == repo_id && scope->hook_ ? &scope->hook_ : nullptr;
    }

    std::expected<std::vector<std::string>, Error> symbol_id_predecessors(Database& db, std::string_view symbol_id)
    {
        std::vector<std::string> out;
        if (!is_symbol_id_text(symbol_id))
        {
            return out;
        }
        std::unordered_set<std::string> seen{std::string(symbol_id)};
        std::vector<std::string> frontier{std::string(symbol_id)};
        while (!frontier.empty() && out.size() < kCarryChainLimit)
        {
            std::vector<std::string> next;
            for (const auto& id : frontier)
            {
                auto older = carried_ids(db, "new_value", "old_value", id);
                if (!older)
                {
                    return std::unexpected(older.error());
                }
                for (auto& old_id : *older)
                {
                    if (out.size() < kCarryChainLimit && seen.insert(old_id).second)
                    {
                        out.push_back(old_id);
                        next.push_back(std::move(old_id));
                    }
                }
            }
            frontier = std::move(next);
        }
        return out;
    }

    std::expected<std::optional<std::string>, Error> current_symbol_successor(Database& db, std::string_view symbol_id)
    {
        if (!is_symbol_id_text(symbol_id))
        {
            return std::optional<std::string>{};
        }
        auto is_current = Statement::create(db, "SELECT 1 FROM symbol_current WHERE symbol_id = ?1");
        if (!is_current)
        {
            return std::unexpected(is_current.error());
        }
        std::unordered_set<std::string> seen{std::string(symbol_id)};
        std::string at(symbol_id);
        for (std::size_t hop = 0; hop < kCarryChainLimit; ++hop)
        {
            auto newer = carried_ids(db, "old_value", "new_value", at);
            if (!newer)
            {
                return std::unexpected(newer.error());
            }
            // Newest first: the latest rename job's pair wins.
            const auto next = std::find_if(newer->begin(), newer->end(), [&seen](const std::string& id) { return !seen.contains(id); });
            if (next == newer->end())
            {
                return std::optional<std::string>{};
            }
            at = *next;
            seen.insert(at);
            if (auto r = is_current->reset(); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = is_current->bind(1, std::string_view(at)); !r)
            {
                return std::unexpected(r.error());
            }
            auto row = is_current->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (*row)
            {
                return std::optional<std::string>(at);
            }
        }
        return std::optional<std::string>{};
    }

    // c3-ready: the read-only preflight of a rename map -- see RenamePath.hpp.
    std::expected<RenameMapCheck, Error> rename_map_check(Database& db, std::string_view map_json, std::string_view checkout_root)
    {
        const auto map = nlohmann::json::parse(map_json, nullptr, false);
        if (map.is_discarded() || !map.is_object())
        {
            return std::unexpected(rename_error("map check: the map is not a JSON object"));
        }
        for (const char* key : {"fileJobs", "paths", "folders"})
        {
            if (!map.contains(key) || (std::string_view(key) == "fileJobs" ? !map.at(key).is_array() : !map.at(key).is_object()))
            {
                return std::unexpected(rename_error(std::string("map check: the map has no ") + key +
                                                    (std::string_view(key) == "fileJobs" ? " array" : " object")));
            }
        }
        std::string root = normalize_path(checkout_root);
        while (!root.empty() && root.back() == '/')
        {
            root.pop_back();
        }
        if (root.empty())
        {
            return std::unexpected(rename_error("map check: an empty checkout root"));
        }

        struct Repo
        {
            std::int64_t repo_id = 0;
            std::string key;
            std::string local_root;
        };
        std::vector<Repo> repos;
        {
            auto stmt = Statement::create(db, "SELECT repo_id, root_path, COALESCE(local_root, '') FROM repo ORDER BY repo_id");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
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
                repos.push_back(Repo{.repo_id = stmt->column_int64(0), .key = stmt->column_text(1), .local_root = stmt->column_text(2)});
            }
        }
        const auto repo_by_key = [&repos](const std::string& key) -> const Repo* {
            const auto found = std::ranges::find_if(repos, [&key](const Repo& repo) { return repo.key == key; });
            return found == repos.end() ? nullptr : &*found;
        };
        // The repo whose local root is the LONGEST one holding `relative` (a nested root wins over its parent).
        const auto owner_of = [&repos, &root](const std::string& relative) -> std::pair<const Repo*, std::string> {
            const Repo* best = nullptr;
            std::string best_relative;
            for (const auto& repo : repos)
            {
                auto inside = repo_relative_path(repo.local_root, root + "/" + relative);
                if (inside && (best == nullptr || repo.local_root.size() > best->local_root.size()))
                {
                    best = &repo;
                    best_relative = std::move(*inside);
                }
            }
            return {best, best_relative};
        };
        auto lookup = Statement::create(db, "SELECT 1 FROM file WHERE repo_id = ?1 AND path = ?2");
        if (!lookup)
        {
            return std::unexpected(lookup.error());
        }
        const auto indexed = [&lookup](std::int64_t repo_id, const std::string& path) -> std::expected<bool, Error> {
            if (auto reset = lookup->reset(); !reset)
            {
                return std::unexpected(reset.error());
            }
            if (auto bound = lookup->bind(1, repo_id); !bound)
            {
                return std::unexpected(bound.error());
            }
            if (auto bound = lookup->bind(2, std::string_view(path)); !bound)
            {
                return std::unexpected(bound.error());
            }
            return lookup->step();
        };

        nlohmann::json offenders = nlohmann::json::array();
        const auto offend = [&offenders](std::string where, std::string item, std::string reason) {
            offenders.push_back(nlohmann::json{{"where", std::move(where)}, {"item", std::move(item)}, {"reason", std::move(reason)}});
        };
        const auto text_of = [](const nlohmann::json& object, const char* key) -> std::string {
            return object.is_object() && object.contains(key) && object.at(key).is_string() ? object.at(key).get<std::string>() : std::string{};
        };

        // fileJobs: one rename-path job each.
        std::int64_t jobs_ok = 0;
        const auto& jobs = map.at("fileJobs");
        for (std::size_t i = 0; i < jobs.size(); ++i)
        {
            const auto& job = jobs[i];
            const std::string where = "fileJobs[" + std::to_string(i) + "]";
            const std::string key = text_of(job, "repo");
            const std::string from = clean_prefix(text_of(job, "from"));
            const std::string to = clean_prefix(text_of(job, "to"));
            const std::string checkout_from = clean_prefix(text_of(job, "checkoutFrom"));
            if (key.empty() || from.empty() || to.empty() || checkout_from.empty())
            {
                offend(where, job.dump(), "a file job needs the strings repo, from, to and checkoutFrom");
                continue;
            }
            const Repo* repo = repo_by_key(key);
            if (repo == nullptr)
            {
                offend(where, key, "no repo \"" + key + "\" in this database (the map names a repo key the instance does not have)");
                continue;
            }
            if (repo->local_root.empty())
            {
                offend(where, key, "repo \"" + key + "\" has no local root on this machine");
                continue;
            }
            const auto [owner, owner_relative] = owner_of(checkout_from);
            if (owner == nullptr)
            {
                offend(where, checkout_from, "no registered repo holds " + root + "/" + checkout_from);
                continue;
            }
            if (owner->repo_id != repo->repo_id)
            {
                offend(where, checkout_from, "the file lies in repo \"" + owner->key + "\" (as \"" + owner_relative + "\"), the job names \"" + key + "\"");
                continue;
            }
            if (owner_relative != from)
            {
                offend(where, from, "from \"" + from + "\" is not the repo-relative path of " + checkout_from + " in \"" + key + "\" (\"" +
                                        owner_relative + "\")");
                continue;
            }
            auto has_from = indexed(repo->repo_id, from);
            if (!has_from)
            {
                return std::unexpected(has_from.error());
            }
            if (!*has_from)
            {
                offend(where, key + ":" + from, "not indexed in \"" + key + "\": its rename-path job would move 0 rows");
                continue;
            }
            auto has_to = indexed(repo->repo_id, to);
            if (!has_to)
            {
                return std::unexpected(has_to.error());
            }
            if (*has_to)
            {
                offend(where, key + ":" + to, "the target is indexed in \"" + key + "\" already");
                continue;
            }
            ++jobs_ok;
        }

        // paths: every old path of the map, by the repo that holds it.
        std::int64_t indexed_count = 0;
        nlohmann::json unindexed = nlohmann::json::array();
        std::map<std::string, std::int64_t> per_repo;
        for (const auto& entry : map.at("paths").items())
        {
            const std::string path = clean_prefix(entry.key());
            const auto [owner, owner_relative] = owner_of(path);
            if (owner == nullptr)
            {
                offend("paths", path, "no registered repo holds " + root + "/" + path);
                continue;
            }
            auto has = indexed(owner->repo_id, owner_relative);
            if (!has)
            {
                return std::unexpected(has.error());
            }
            if (*has)
            {
                ++indexed_count;
                ++per_repo[owner->key];
            }
            else
            {
                unindexed.push_back(nlohmann::json{{"path", path}, {"repo", owner->key}, {"repoPath", owner_relative}});
            }
        }

        // folders: the move-root pairs; each must re-root at least one registered repo.
        nlohmann::json folders = nlohmann::json::array();
        for (const auto& entry : map.at("folders").items())
        {
            const std::string folder = clean_prefix(entry.key());
            const auto& new_folder = entry.value();
            const std::string absolute = root + "/" + folder;
            nlohmann::json rerooted = nlohmann::json::array();
            for (const auto& repo : repos)
            {
                if (!repo.local_root.empty() && (normalize_path(repo.local_root) == normalize_path(absolute) || repo_relative_path(absolute, repo.local_root)))
                {
                    rerooted.push_back(repo.key);
                }
            }
            if (rerooted.empty())
            {
                offend("folders", folder, "no registered repo lies at or under " + absolute);
            }
            folders.push_back(nlohmann::json{{"from", folder}, {"to", new_folder.is_string() ? new_folder.get<std::string>() : new_folder.dump()},
                                             {"repos", std::move(rerooted)}});
        }

        RenameMapCheck out;
        out.offenders = static_cast<std::int64_t>(offenders.size());
        out.unindexed = static_cast<std::int64_t>(unindexed.size());
        nlohmann::json report{
            {"checkoutRoot", root},
            {"fileJobs", nlohmann::json{{"count", jobs.size()}, {"ok", jobs_ok}}},
            {"paths", nlohmann::json{{"count", map.at("paths").size()}, {"indexed", indexed_count}, {"perRepo", per_repo}, {"unindexed", std::move(unindexed)}}},
            {"folders", std::move(folders)},
            {"offenders", std::move(offenders)},
            {"ready", out.offenders == 0},
        };
        out.report_json = report.dump();
        return out;
    }

    std::expected<std::vector<MoveEvidenceRow>, Error> list_move_evidence(Database& db, std::string_view repo_root)
    {
        std::vector<MoveEvidenceRow> rows;
        auto repo_id = find_repo_id(db, repo_root);
        if (!repo_id)
        {
            return std::unexpected(repo_id.error());
        }
        if (!*repo_id)
        {
            return rows; // never indexed: nothing tracked
        }
        // One pass: the version trail is keyed (file_id, blob_id), so the GROUP BY reads each row's own entries only.
        auto stmt = Statement::create(
            db,
            "SELECT f.file_id, f.path, COALESCE(fs.blob_id, ''), b.byte_len, COALESCE(MIN(h.observed_at), ''), "
            "COALESCE(MAX(h.observed_at), ''), COALESCE(fs.indexed_at, '') "
            "FROM file f "
            "LEFT JOIN file_state fs ON fs.file_id = f.file_id "
            "LEFT JOIN blob b ON b.blob_id = fs.blob_id "
            "LEFT JOIN file_blob_history h ON h.file_id = f.file_id "
            "WHERE f.repo_id = ?1 "
            "GROUP BY f.file_id, f.path, fs.blob_id, b.byte_len, fs.indexed_at "
            "ORDER BY f.file_id");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, **repo_id); !r)
        {
            return std::unexpected(r.error());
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
            MoveEvidenceRow evidence{.file_id = stmt->column_int64(0),
                                     .path = stmt->column_text(1),
                                     .blob_id = stmt->column_text(2),
                                     .byte_len = stmt->column_is_null(3) ? std::nullopt : std::optional<std::int64_t>(stmt->column_int64(3)),
                                     .first_seen = stmt->column_text(4),
                                     .last_seen = std::max(stmt->column_text(5), stmt->column_text(6))};
            rows.push_back(std::move(evidence));
        }
        return rows;
    }


    // ---- The kept-row record (file_kept, schema 148) -- see RenamePath.hpp -------------------------
    namespace
    {
        [[nodiscard]] KeptRow kept_row_of(Statement& stmt)
        {
            return KeptRow{.file_id = stmt.column_int64(0), .path = stmt.column_text(1), .blob_id = stmt.column_text(2), .kept_at = stmt.column_text(3)};
        }
    } // namespace

    std::expected<std::vector<KeptRow>, Error> list_kept(Database& db, std::string_view repo_root)
    {
        std::vector<KeptRow> rows;
        auto repo_id = find_repo_id(db, repo_root);
        if (!repo_id)
        {
            return std::unexpected(repo_id.error());
        }
        if (!*repo_id)
        {
            return rows;
        }
        auto stmt = Statement::create(db, "SELECT k.file_id, f.path, COALESCE(s.blob_id, ''), k.kept_at FROM file_kept k "
                                          "JOIN file f ON f.file_id = k.file_id LEFT JOIN file_state s ON s.file_id = k.file_id "
                                          "WHERE f.repo_id = ?1 ORDER BY f.path");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, **repo_id); !r)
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
            rows.push_back(kept_row_of(*stmt));
        }
        return rows;
    }

    std::expected<bool, Error> record_kept(Database& db, std::int64_t file_id, std::string_view path, std::string_view blob_id)
    {
        // The matched insert (design-v2 3.1): the row must still be this file_id AT this path WITH this content -- a
        // re-used id, a moved row or a re-indexed row never matches. LEFT JOIN: a row with no file_state matches "".
        // A row already recorded keeps its first kept_at. kept_at is this file's utc_now(), bound (the same UTC text
        // shape every other stamp of this store has).
        auto stmt = Statement::create(db, "INSERT INTO file_kept (file_id, kept_at) SELECT f.file_id, ?4 FROM file f "
                                          "LEFT JOIN file_state s ON s.file_id = f.file_id "
                                          "WHERE f.file_id = ?1 AND f.path = ?2 AND COALESCE(s.blob_id, '') = ?3 "
                                          "ON CONFLICT(file_id) DO NOTHING");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, file_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(2, path); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(3, blob_id); !r)
        {
            return std::unexpected(r.error());
        }
        const std::string kept_at = utc_now();
        if (auto r = stmt->bind(4, std::string_view(kept_at)); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->step(); !r)
        {
            return std::unexpected(r.error());
        }
        const bool written = db.changes() > 0;
        // file_kept.file_id is the table's key, which Postgres renders as an identity column; this explicit id (the
        // file row's own) leaves its sequence behind. Nothing inserts into file_kept with a default id, but the rule
        // of Storage/Identity.hpp holds anyway (a no-op on SQLite).
        if (written)
        {
            if (auto r = reseed_identity(db, "file_kept", "file_id"); !r)
            {
                return std::unexpected(r.error());
            }
        }
        return written;
    }

    std::expected<void, Error> clear_kept(Database& db, std::int64_t file_id)
    {
        auto stmt = Statement::create(db, "DELETE FROM file_kept WHERE file_id = ?1");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, file_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return {};
    }

    std::expected<std::optional<KeptRow>, Error> kept_row_at(Database& db, std::int64_t repo_id, std::string_view path)
    {
        // A point read by (repo, stored path) through file's (repo_id, path) key and file_kept's primary key: it runs on
        // every index_file call.
        auto stmt = Statement::create(db, "SELECT k.file_id, f.path, COALESCE(s.blob_id, ''), k.kept_at FROM file f "
                                          "JOIN file_kept k ON k.file_id = f.file_id LEFT JOIN file_state s ON s.file_id = f.file_id "
                                          "WHERE f.repo_id = ?1 AND f.path = ?2");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, repo_id); !r)
        {
            return std::unexpected(r.error());
        }
        const std::string stored = normalize_path(path);
        if (auto r = stmt->bind(2, std::string_view(stored)); !r)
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
            return std::optional<KeptRow>();
        }
        return std::optional<KeptRow>(kept_row_of(*stmt));
    }

    std::expected<std::optional<KeptRow>, Error> kept_row_at(Database& db, std::string_view repo_root, std::string_view path)
    {
        auto repo_id = find_repo_id(db, repo_root);
        if (!repo_id)
        {
            return std::unexpected(repo_id.error());
        }
        if (!*repo_id)
        {
            return std::optional<KeptRow>();
        }
        return kept_row_at(db, **repo_id, path);
    }

} // namespace Oldname::Storage
