// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/RepoStore.hpp"

#include "kaarne/Discovery/GitDiscovery.hpp"
#include "kaarne/Platform/PlatformName.hpp" // rebase_path_prefix: NTFS names compare without case
#include "kaarne/Storage/PathNormalize.hpp"
#include "kaarne/Storage/Statement.hpp"
#include "kaarne/Utf8Path.hpp"

#include <filesystem>
#include <string>
#include <vector>

namespace kaarne::Storage
{
    namespace
    {
        // The stat columns, as correlated subqueries against one repo row —
        // shared by list_repos and find_repo_summary so the two can never
        // drift apart on what "files" or "embedded" means.
        constexpr std::string_view kSummarySelect =
            "SELECT r.repo_id, r.root_path, COALESCE(r.label, ''), "
            "(SELECT COUNT(*) FROM file f WHERE f.repo_id = r.repo_id), "
            "(SELECT COUNT(*) FROM symbol_current sc JOIN file f ON f.file_id = sc.file_id WHERE f.repo_id = r.repo_id), "
            "(SELECT COUNT(DISTINCT fs.blob_id) FROM file_state fs JOIN file f ON f.file_id = fs.file_id WHERE f.repo_id = r.repo_id), "
            "(SELECT COUNT(DISTINCT e.owner_id) FROM embedding e WHERE e.owner_kind = 'symbol' AND e.owner_id IN "
            " (SELECT sc.symbol_id FROM symbol_current sc JOIN file f ON f.file_id = sc.file_id WHERE f.repo_id = r.repo_id)), "
            "(SELECT COALESCE(MAX(fs.indexed_at), '') FROM file_state fs JOIN file f ON f.file_id = fs.file_id WHERE f.repo_id = r.repo_id), "
            "(SELECT SUM(fs.line_count) FROM file_state fs JOIN file f ON f.file_id = fs.file_id WHERE f.repo_id = r.repo_id), "
            "COALESCE(r.content_profile_json, ''), COALESCE(r.content_profile_override, '') "
            "FROM repo r ";

        [[nodiscard]] RepoSummary read_summary_row(Statement& stmt)
        {
            return RepoSummary{
                .repo_id = stmt.column_int64(0),
                .root_path = stmt.column_text(1),
                .label = stmt.column_text(2),
                .file_count = stmt.column_int64(3),
                .symbol_count = stmt.column_int64(4),
                .distinct_blob_count = stmt.column_int64(5),
                .embedded_symbol_count = stmt.column_int64(6),
                .last_indexed_at = stmt.column_text(7),
                .lines = stmt.column_is_null(8) ? std::nullopt : std::optional<std::int64_t>{stmt.column_int64(8)},
                .content_profile_json = stmt.column_text(9),
                .content_profile_override = stmt.column_text(10),
            };
        }

        [[nodiscard]] std::expected<bool, Error> report_changes(Database& db)
        {
            return db.changes() > 0;
        }
    } // namespace

    std::expected<CodeStats, Error> code_stats(Database& db, std::int64_t workspace_id)
    {
        auto stmt = Statement::create(
            db,
            "SELECT COALESCE(fs.language, ''), COUNT(*), "
            "SUM(CASE WHEN fs.parse_had_error = 0 OR fs.parse_had_error IS NULL THEN 1 ELSE 0 END) "
            "FROM file f JOIN repo r ON r.repo_id = f.repo_id LEFT JOIN file_state fs ON fs.file_id = f.file_id "
            "WHERE r.workspace_id = ? GROUP BY COALESCE(fs.language, '') ORDER BY COUNT(*) DESC");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, workspace_id); !r)
        {
            return std::unexpected(r.error());
        }
        CodeStats stats;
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
            const auto files = stmt->column_int64(1);
            stats.by_language.push_back(LanguageCount{.language = stmt->column_text(0), .files = files});
            stats.total_files += files;
            stats.healthy_files += stmt->column_int64(2);
        }
        return stats;
    }

    std::expected<std::vector<RepoSummary>, Error> list_repos(Database& db, std::optional<std::int64_t> workspace_id)
    {
        const std::string sql = std::string(kSummarySelect) +
            (workspace_id ? "WHERE r.workspace_id = ? ORDER BY r.root_path" : "WHERE r.workspace_id IS NULL ORDER BY r.root_path");
        auto select = Statement::create(db, sql);
        if (!select)
        {
            return std::unexpected(select.error());
        }
        if (workspace_id)
        {
            if (auto r = select->bind(1, *workspace_id); !r)
            {
                return std::unexpected(r.error());
            }
        }

        std::vector<RepoSummary> repos;
        for (;;)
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
            repos.push_back(read_summary_row(*select));
        }
        return repos;
    }

    std::expected<std::optional<RepoSummary>, Error> find_repo_summary(Database& db, std::int64_t repo_id)
    {
        auto select = Statement::create(db, std::string(kSummarySelect) + "WHERE r.repo_id = ?");
        if (!select)
        {
            return std::unexpected(select.error());
        }
        if (auto r = select->bind(1, repo_id); !r)
        {
            return std::unexpected(r.error());
        }
        auto row = select->step();
        if (!row)
        {
            return std::unexpected(row.error());
        }
        if (!*row)
        {
            return std::optional<RepoSummary>{};
        }
        return std::optional<RepoSummary>{read_summary_row(*select)};
    }

    std::expected<std::optional<std::int64_t>, Error> find_repo_id_for_file_id(Database& db, std::int64_t file_id)
    {
        auto select = Statement::create(db, "SELECT repo_id FROM file WHERE file_id = ?");
        if (!select)
        {
            return std::unexpected(select.error());
        }
        if (auto r = select->bind(1, file_id); !r)
        {
            return std::unexpected(r.error());
        }
        auto row = select->step();
        if (!row)
        {
            return std::unexpected(row.error());
        }
        if (!*row)
        {
            return std::optional<std::int64_t>{};
        }
        return std::optional<std::int64_t>{select->column_int64(0)};
    }

    std::expected<std::optional<std::int64_t>, Error> find_repo_id_by_root_path(Database& db, std::string_view root_path)
    {
        auto select = Statement::create(db, "SELECT repo_id FROM repo WHERE root_path = ?");
        if (!select)
        {
            return std::unexpected(select.error());
        }
        if (auto r = select->bind(1, root_path); !r)
        {
            return std::unexpected(r.error());
        }
        auto row = select->step();
        if (!row)
        {
            return std::unexpected(row.error());
        }
        if (!*row)
        {
            return std::optional<std::int64_t>{};
        }
        return std::optional<std::int64_t>{select->column_int64(0)};
    }

    std::expected<bool, Error> set_repo_label(Database& db, std::int64_t repo_id, std::string_view label)
    {
        auto update = Statement::create(db, "UPDATE repo SET label = ? WHERE repo_id = ?");
        if (!update)
        {
            return std::unexpected(update.error());
        }
        if (auto r = update->bind(1, label); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = update->bind(2, repo_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = update->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return report_changes(db);
    }

    std::expected<bool, Error> detach_repo(Database& db, std::int64_t repo_id)
    {
        auto update = Statement::create(db, "UPDATE repo SET workspace_id = NULL WHERE repo_id = ?");
        if (!update)
        {
            return std::unexpected(update.error());
        }
        if (auto r = update->bind(1, repo_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = update->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return report_changes(db);
    }

    std::expected<RepoFilePage, Error> list_repo_files(
        Database& db, std::int64_t repo_id, std::string_view filter, int page, int page_size)
    {
        // Substring match via LIKE, with the three LIKE metacharacters
        // escaped so a literal % or _ in the filter matches itself.
        std::string pattern = "%";
        for (const char c : filter)
        {
            if (c == '%' || c == '_' || c == '\\')
            {
                pattern.push_back('\\');
            }
            pattern.push_back(c);
        }
        pattern.push_back('%');
        const bool filtered = !filter.empty();

        RepoFilePage result;

        {
            const std::string count_sql = filtered
                ? "SELECT COUNT(*) FROM file WHERE repo_id = ? AND path {ILIKE} ? ESCAPE '\\'"
                : "SELECT COUNT(*) FROM file WHERE repo_id = ?";
            auto count = Statement::create(db, count_sql);
            if (!count)
            {
                return std::unexpected(count.error());
            }
            if (auto r = count->bind(1, repo_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (filtered)
            {
                if (auto r = count->bind(2, pattern); !r)
                {
                    return std::unexpected(r.error());
                }
            }
            auto row = count->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            result.total = count->column_int64(0);
        }

        const int safe_page = page < 1 ? 1 : page;
        const int safe_page_size = page_size < 1 ? 50 : page_size;
        const std::string select_sql = filtered
            ? "SELECT path FROM file WHERE repo_id = ? AND path {ILIKE} ? ESCAPE '\\' ORDER BY path LIMIT ? OFFSET ?"
            : "SELECT path FROM file WHERE repo_id = ? ORDER BY path LIMIT ? OFFSET ?";
        auto select = Statement::create(db, select_sql);
        if (!select)
        {
            return std::unexpected(select.error());
        }
        int parameter = 1;
        if (auto r = select->bind(parameter++, repo_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (filtered)
        {
            if (auto r = select->bind(parameter++, pattern); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (auto r = select->bind(parameter++, static_cast<std::int64_t>(safe_page_size)); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = select->bind(parameter, static_cast<std::int64_t>(safe_page - 1) * safe_page_size); !r)
        {
            return std::unexpected(r.error());
        }

        for (;;)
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
            result.paths.push_back(select->column_text(0));
        }
        return result;
    }

    std::expected<std::optional<std::string>, Error> repo_local_root(Database& db, std::int64_t repo_id)
    {
        auto stmt = Statement::create(db, "SELECT local_root FROM repo WHERE repo_id = ?");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, repo_id); !r)
        {
            return std::unexpected(r.error());
        }
        auto row = stmt->step();
        if (!row)
        {
            return std::unexpected(row.error());
        }
        if (!*row || stmt->column_is_null(0))
        {
            return std::optional<std::string>{};
        }
        return std::optional<std::string>{stmt->column_text(0)};
    }

    std::expected<std::optional<RepoIdAndRoot>, Error> first_repo_with_local_root(Database& db, std::int64_t workspace_id)
    {
        // ORDER BY length: prefer the "umbrella" repo — the one whose
        // local_root is the SHORTEST path (lowest-repo_id
        // could pick a subdirectory repo of the workspace, when the
        // workspace also has a repo rooted at the project root itself).
        // A workspace's shortest local_root is the checkout most likely
        // to CONTAIN the others — and, concretely, the one whose root
        // holds .mcp.json/.claude, so an agent spawned there actually
        // gets its MCP config instead of starting amnesiac in a subdir.
        auto stmt = Statement::create(
            db,
            "SELECT repo_id, local_root FROM repo "
            "WHERE workspace_id = ? AND local_root IS NOT NULL AND local_root != '' "
            "ORDER BY length(local_root), root_path LIMIT 1");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, workspace_id); !r)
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
            return std::optional<RepoIdAndRoot>{};
        }
        return std::optional<RepoIdAndRoot>{RepoIdAndRoot{.repo_id = stmt->column_int64(0), .local_root = stmt->column_text(1)}};
    }

    std::expected<void, Error> set_repo_local_root(Database& db, std::int64_t repo_id, std::string_view local_root)
    {
        auto stmt = Statement::create(db, "UPDATE repo SET local_root = ? WHERE repo_id = ?");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, local_root); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(2, repo_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return {};
    }

    std::optional<std::string> rebase_path_prefix(std::string_view path, std::string_view old_prefix, std::string_view new_prefix)
    {
        const auto is_separator = [](char c) { return c == '/' || c == '\\'; };
        const auto trim = [&is_separator](std::string_view text) {
            while (text.size() > 1 && is_separator(text.back()))
            {
                text.remove_suffix(1);
            }
            return text;
        };
        old_prefix = trim(old_prefix);
        new_prefix = trim(new_prefix);
        if (old_prefix.empty() || new_prefix.empty() || path.size() < old_prefix.size())
        {
            return std::nullopt;
        }
        constexpr bool case_insensitive = std::string_view(kaarne::Platform::platform_name()) == "windows";
        for (std::size_t i = 0; i < old_prefix.size(); ++i)
        {
            const char a = path[i];
            const char b = old_prefix[i];
            if (is_separator(a) && is_separator(b))
            {
                continue;
            }
            // NTFS compares names without case; the other targets do not.
            const auto lower = [](char c) { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c; };
            if (case_insensitive ? lower(a) != lower(b) : a != b)
            {
                return std::nullopt;
            }
        }
        const std::string_view rest = path.substr(old_prefix.size());
        if (!rest.empty() && !is_separator(rest.front()) && !is_separator(old_prefix.back()))
        {
            return std::nullopt; // "D:/a" is not a prefix of "D:/ab"
        }
        // The separator `path` writes: the first one it uses, '/' when it has none.
        const auto first = path.find_first_of("/\\");
        const char separator = first == std::string_view::npos ? '/' : path[first];
        std::string rebased(new_prefix);
        for (auto& c : rebased)
        {
            if (is_separator(c))
            {
                c = separator;
            }
        }
        rebased += rest;
        return rebased;
    }

    std::expected<std::vector<LocalRootRebase>, Error> list_local_root_rebases(Database& db, std::string_view old_prefix, std::string_view new_prefix)
    {
        auto stmt = Statement::create(db, "SELECT repo_id, root_path, local_root FROM repo WHERE local_root IS NOT NULL ORDER BY repo_id");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        std::vector<LocalRootRebase> out;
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
            std::string local_root = stmt->column_text(2);
            if (auto rebased = rebase_path_prefix(local_root, old_prefix, new_prefix))
            {
                out.push_back(LocalRootRebase{
                    .repo_id = stmt->column_int64(0), .root_path = stmt->column_text(1), .old_local_root = std::move(local_root), .new_local_root = *rebased});
            }
        }
        return out;
    }

    std::expected<bool, Error> rebase_repo_local_root(Database& db, std::int64_t repo_id, std::string_view old_local_root, std::string_view new_local_root)
    {
        auto stmt = Statement::create(db, "UPDATE repo SET local_root = ?1 WHERE repo_id = ?2 AND local_root = ?3");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, new_local_root); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(2, repo_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(3, old_local_root); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return db.changes() == 1;
    }

    std::expected<std::optional<std::string>, Error> repo_build_profile_json(Database& db, std::int64_t repo_id)
    {
        auto stmt = Statement::create(db, "SELECT build_profile_json FROM repo WHERE repo_id = ?");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, repo_id); !r)
        {
            return std::unexpected(r.error());
        }
        auto row = stmt->step();
        if (!row)
        {
            return std::unexpected(row.error());
        }
        if (!*row || stmt->column_is_null(0))
        {
            return std::optional<std::string>{};
        }
        return std::optional<std::string>{stmt->column_text(0)};
    }

    std::expected<void, Error> set_repo_build_profile_json(Database& db, std::int64_t repo_id, std::string_view json_text)
    {
        auto stmt = Statement::create(db, "UPDATE repo SET build_profile_json = ? WHERE repo_id = ?");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, json_text); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(2, repo_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return {};
    }

    std::expected<void, Error> set_repo_content_profile_json(Database& db, std::int64_t repo_id, std::string_view json_text)
    {
        auto stmt = Statement::create(db, "UPDATE repo SET content_profile_json = ? WHERE repo_id = ?");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, json_text); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(2, repo_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return {};
    }

    std::expected<bool, Error> set_repo_content_profile_override(Database& db, std::int64_t repo_id, std::optional<std::string_view> profile)
    {
        if (profile && *profile != "code" && *profile != "documents")
        {
            return std::unexpected(Error{.code = 0, .message = "content profile override must be \"code\" or \"documents\""});
        }
        auto stmt = Statement::create(db, "UPDATE repo SET content_profile_override = ? WHERE repo_id = ?");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (profile)
        {
            if (auto r = stmt->bind(1, *profile); !r)
            {
                return std::unexpected(r.error());
            }
        }
        else if (auto r = stmt->bind_null(1); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(2, repo_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return db.changes() == 1;
    }

    std::expected<std::vector<RepoWithoutContentProfile>, Error> list_repos_without_content_profile(Database& db)
    {
        auto stmt = Statement::create(
            db, "SELECT repo_id, COALESCE(local_root, '') FROM repo WHERE content_profile_json IS NULL ORDER BY repo_id");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        std::vector<RepoWithoutContentProfile> rows;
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
            rows.push_back(RepoWithoutContentProfile{.repo_id = stmt->column_int64(0), .local_root = stmt->column_text(1)});
        }
        return rows;
    }

    std::expected<std::vector<std::string>, Error> list_repo_file_paths(Database& db, std::int64_t repo_id)
    {
        auto select = Statement::create(db, "SELECT path FROM file WHERE repo_id = ? ORDER BY path");
        if (!select)
        {
            return std::unexpected(select.error());
        }
        if (auto r = select->bind(1, repo_id); !r)
        {
            return std::unexpected(r.error());
        }
        std::vector<std::string> paths;
        for (;;)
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
            paths.push_back(select->column_text(0));
        }
        return paths;
    }

    std::expected<std::vector<std::pair<std::string, std::int64_t>>, Error> repo_file_line_counts(Database& db, std::int64_t repo_id)
    {
        auto select = Statement::create(
            db,
            "SELECT f.path, fs.line_count FROM file f JOIN file_state fs ON fs.file_id = f.file_id "
            "WHERE f.repo_id = ? AND fs.line_count IS NOT NULL ORDER BY f.path");
        if (!select)
        {
            return std::unexpected(select.error());
        }
        if (auto r = select->bind(1, repo_id); !r)
        {
            return std::unexpected(r.error());
        }
        std::vector<std::pair<std::string, std::int64_t>> counts;
        for (;;)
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
            counts.emplace_back(select->column_text(0), select->column_int64(1));
        }
        return counts;
    }

    std::expected<std::optional<std::int64_t>, Error> find_repo_id_for_path(Database& db, std::string_view path)
    {
        const std::string normalized = normalize_path(path);

        auto repos = Statement::create(db, "SELECT repo_id, local_root FROM repo WHERE local_root IS NOT NULL ORDER BY repo_id");
        if (!repos)
        {
            return std::unexpected(repos.error());
        }

        // Tier 1: exact match or containment (longest root wins), no git call. Collected up
        // front (rather than returning on first hit inside this same
        // loop) so tier 2 below can reuse the same row set without a
        // second query.
        struct Candidate
        {
            std::int64_t repo_id;
            std::string local_root;
        };
        std::vector<Candidate> candidates;
        std::optional<std::int64_t> best;
        std::size_t best_root_length = 0;
        for (;;)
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
            const std::int64_t repo_id = repos->column_int64(0);
            const std::string local_root = repos->column_text(1);
            const std::string normalized_root = normalize_path(local_root);
            if (normalized_root == normalized || repo_relative_path(local_root, normalized).has_value())
            {
                // Nested roots (a library registered inside a parent
                // repo's tree) both contain the path: the LONGEST
                // containing root is the most specific owner. Strict `>`
                // keeps the lowest repo_id on an exact tie (two repos
                // registered at the same root).
                if (!best || normalized_root.size() > best_root_length)
                {
                    best = repo_id;
                    best_root_length = normalized_root.size();
                }
            }
            candidates.push_back(Candidate{.repo_id = repo_id, .local_root = local_root});
        }
        if (best)
        {
            return std::optional<std::int64_t>{*best};
        }

        // Tier 2: the same place in another checkout -- the worktree case.
        // Only attempted once tier 1 has fully failed.
        // Sharing a git repository is NOT
        // enough (that made C:/Projects/Vault and every sibling folder answer
        // the repo registered at a subfolder of it, and every Kaarne
        // worktree answer the lowest-id per-folder repo). The path must
        // lie at or under the candidate root's OWN position inside its
        // checkout (R = root relative to its git top level), in the
        // path's checkout; the longest R wins, strict `>` keeps the
        // lowest repo_id on a tie. One `git rev-parse` for the path plus
        // one per candidate -- the same cost shape as before.
        auto path_position = checkout_position_of_path(normalized);
        if (!path_position)
        {
            return std::optional<std::int64_t>{}; // not inside a git working tree at all (or git unavailable) -- honestly not found
        }
        std::optional<std::int64_t> best_by_position;
        std::size_t best_position_length = 0;
        for (const auto& candidate : candidates)
        {
            auto candidate_position = Discovery::git_checkout_position(kaarne::path_from_utf8(candidate.local_root));
            if (!candidate_position || candidate_position->common_dir != path_position->common_dir)
            {
                continue;
            }
            if (!checkout_position_remainder(path_position->prefix, candidate_position->prefix))
            {
                continue;
            }
            if (!best_by_position || candidate_position->prefix.size() > best_position_length)
            {
                best_by_position = candidate.repo_id;
                best_position_length = candidate_position->prefix.size();
            }
        }
        return best_by_position;
    }

    std::optional<std::string> checkout_position_remainder(std::string_view position, std::string_view root_position)
    {
        if (root_position.empty())
        {
            return std::string(position);
        }
        if (position.size() < root_position.size())
        {
            return std::nullopt;
        }
        // Case-sensitive, the same spelling discipline tier 1's
        // repo_relative_path already relies on (the v9 lesson).
        if (position.substr(0, root_position.size()) != root_position)
        {
            return std::nullopt;
        }
        if (position.size() == root_position.size())
        {
            return std::string{};
        }
        if (position[root_position.size()] != '/')
        {
            return std::nullopt; // the sibling-prefix lesson: "web2" is not under "web"
        }
        return std::string(position.substr(root_position.size() + 1));
    }

    std::optional<Discovery::CheckoutPosition> checkout_position_of_path(std::string_view path)
    {
        // git needs an existing directory as its cwd: walk up to the
        // nearest one and carry the rest (a file, or a path that does not
        // exist yet) as a caller-spelled tail below git's prefix.
        std::filesystem::path directory = kaarne::path_from_utf8(normalize_path(path));
        std::vector<std::string> tail;
        for (;;)
        {
            std::error_code ec;
            if (std::filesystem::is_directory(directory, ec))
            {
                break;
            }
            const std::filesystem::path parent = directory.parent_path();
            if (parent == directory || parent.empty())
            {
                return std::nullopt;
            }
            tail.push_back(kaarne::utf8_string(directory.filename()));
            directory = parent;
        }
        auto position = Discovery::git_checkout_position(directory);
        if (!position)
        {
            return std::nullopt;
        }
        for (auto it = tail.rbegin(); it != tail.rend(); ++it)
        {
            if (it->empty())
            {
                continue;
            }
            position->prefix = position->prefix.empty() ? *it : position->prefix + "/" + *it;
        }
        return position;
    }

    std::expected<Statement, Error> prepare_repo_root_path_query(Database& db, std::int64_t repo_id)
    {
        auto key_stmt = Statement::create(db, "SELECT root_path FROM repo WHERE repo_id = ?");
        if (!key_stmt)
        {
            return std::unexpected(key_stmt.error());
        }
        if (auto bound = key_stmt->bind(1, repo_id); !bound)
        {
            return std::unexpected(bound.error());
        }
        return std::move(*key_stmt);
    }

    std::expected<std::string, Error> repo_registration_fingerprint(Database& db)
    {
        auto stmt = Statement::create(
            db,
            "SELECT COUNT(*), COALESCE(group_concat(repo_id || ':' || root_path || ':' || COALESCE(CAST(workspace_id AS TEXT), '') || ':' || "
            "COALESCE(local_root, '') || ':' || COALESCE(repo_key, '') || ':' || COALESCE(slug, ''), '|'), '') FROM (SELECT r.repo_id, "
            "r.root_path, r.workspace_id, r.local_root, r.repo_key, w.slug FROM repo r LEFT JOIN workspace w ON w.workspace_id = r.workspace_id "
            "ORDER BY r.repo_id)");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        auto row = stmt->step();
        if (!row)
        {
            return std::unexpected(row.error());
        }
        if (!*row)
        {
            return std::string{};
        }
        return std::to_string(stmt->column_int64(0)) + "#" + stmt->column_text(1);
    }

    std::optional<FileRepoPath> find_file_repo_path_by_either_path(Database& db, std::string_view path, std::string_view alternate)
    {
        auto stmt = Statement::create(db, "SELECT repo_id, path FROM file WHERE path = ?1 OR path = ?2 LIMIT 1");
        if (!stmt || !stmt->bind(1, path) || !stmt->bind(2, alternate))
        {
            return std::nullopt;
        }
        auto row = stmt->step();
        if (!row || !*row)
        {
            return std::nullopt;
        }
        return FileRepoPath{.repo_id = stmt->column_int64(0), .path = stmt->column_text(1)};
    }

    std::optional<FileRepoPath> find_file_by_either_path(Database& db, std::string_view path, std::string_view alternate)
    {
        auto stmt = Statement::create(db, "SELECT file_id, repo_id, path FROM file WHERE path = ?1 OR path = ?2 LIMIT 1");
        if (!stmt)
        {
            return std::nullopt;
        }
        if (!stmt->bind(1, path) || !stmt->bind(2, alternate))
        {
            return std::nullopt;
        }
        auto row = stmt->step();
        if (!row || !*row)
        {
            return std::nullopt;
        }
        return FileRepoPath{.file_id = stmt->column_int64(0), .repo_id = stmt->column_int64(1), .path = stmt->column_text(2)};
    }
} // namespace kaarne::Storage
