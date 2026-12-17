// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/Staleness.hpp"

#include "kaarne/Storage/PathNormalize.hpp"
#include "kaarne/Storage/Statement.hpp"
#include "kaarne/Storage/WorkspaceStore.hpp"
#include "kaarne/Utf8Path.hpp"

#include <algorithm>
#include <filesystem>
#include <system_error>
#include <utility>

namespace
{
    // Stored paths are repo-relative from v20 on; anything a
    // stat check touches joins them back onto the repo's local_root.
    // Legacy absolute rows (pre-wipe databases) pass through unchanged —
    // they're already statable as written. Empty return = honestly
    // un-statable (relative path, no local root recorded: a repo
    // ingested from another machine).
    [[nodiscard]] std::filesystem::path statable_path(std::string_view stored_path, std::string_view local_root)
    {
        auto as_path = kaarne::path_from_utf8(stored_path);
        if (as_path.is_absolute())
        {
            return as_path;
        }
        if (local_root.empty())
        {
            return {};
        }
        return kaarne::path_from_utf8(local_root) / as_path;
    }
} // namespace

namespace kaarne::Storage
{
    bool tree_not_here(const RepoStaleness& report)
    {
        return report.root_missing || (!report.missing.empty() && report.missing.size() == report.tracked) ||
            (report.missing_relative > 0 && report.missing_relative == report.tracked_relative);
    }

    std::optional<MassMissing> mass_missing(const RepoStaleness& report)
    {
        const auto over = [](std::size_t missing, std::size_t tracked) -> std::optional<MassMissing> {
            const std::size_t limit = std::max(
                std::min(tracked * kAutoRepairForgetMaxPercent / 100, kAutoRepairForgetMaxFiles),
                std::min(tracked / 2, kAutoRepairForgetSmallRepo));
            if (missing <= limit)
            {
                return std::nullopt;
            }
            return MassMissing{.missing = missing, .tracked = tracked, .limit = limit};
        };
        if (auto relative = over(report.missing_relative, report.tracked_relative))
        {
            return relative;
        }
        return over(report.missing.size(), report.tracked);
    }

    DiskState disk_state(std::string_view stored_path, std::string_view local_root)
    {
        const auto fs_path = statable_path(stored_path, local_root);
        if (fs_path.empty())
        {
            return DiskState::Unknown;
        }
        std::error_code ec;
        const auto type = std::filesystem::status(fs_path, ec).type();
        if (type == std::filesystem::file_type::none || type == std::filesystem::file_type::unknown)
        {
            return DiskState::Unknown;
        }
        if (type != std::filesystem::file_type::not_found && type != std::filesystem::file_type::directory)
        {
            return DiskState::Present;
        }
        const bool absolute_row = kaarne::path_from_utf8(stored_path).is_absolute();
        const auto holder = absolute_row ? fs_path.root_path() : kaarne::path_from_utf8(local_root);
        return std::filesystem::is_directory(holder, ec) ? DiskState::Gone : DiskState::Unknown;
    }

    std::expected<std::vector<RepoStaleness>, Error> stale_paths(
        Database& db, std::string_view repo_root_path, std::string_view workspace_slug)
    {
        // LEFT JOIN: a file row with no file_state at all (interrupted
        // index) classifies as unknown-or-missing below rather than
        // silently dropping out of `tracked`.
        std::string sql =
            "SELECT r.repo_id, r.root_path, f.path, fs.mtime, fs.size, COALESCE(r.local_root, '') "
            "FROM file f "
            "JOIN repo r ON r.repo_id = f.repo_id "
            "LEFT JOIN file_state fs ON fs.file_id = f.file_id ";
        if (!repo_root_path.empty())
        {
            sql += "WHERE r.root_path = ? ";
        }
        else if (!workspace_slug.empty())
        {
            sql += "WHERE r.workspace_id = (SELECT workspace_id FROM workspace WHERE slug = ?) ";
        }
        sql += "ORDER BY r.repo_id";

        auto stmt = Statement::create(db, sql);
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (!repo_root_path.empty())
        {
            if (auto r = stmt->bind(1, repo_root_path); !r)
            {
                return std::unexpected(r.error());
            }
        }
        else if (!workspace_slug.empty())
        {
            if (auto r = stmt->bind(1, workspace_slug); !r)
            {
                return std::unexpected(r.error());
            }
        }

        std::vector<RepoStaleness> reports;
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

            const auto repo_id = stmt->column_int64(0);
            if (reports.empty() || reports.back().repo_id != repo_id)
            {
                reports.push_back(RepoStaleness{.repo_id = repo_id, .repo = stmt->column_text(1), .local_root = stmt->column_text(5)});
            }
            RepoStaleness& report = reports.back();
            ++report.tracked;

            std::string path = stmt->column_text(2);
            const bool relative_row = !kaarne::path_from_utf8(path).is_absolute();
            if (relative_row)
            {
                ++report.tracked_relative;
            }
            const bool stat_unknown = stmt->column_is_null(3) || stmt->column_is_null(4);

            // A relative row with no local_root recorded can't be
            // statted from this machine at all — honestly unknown, not
            // "missing" (which would read as a mass deletion for every
            // remotely-ingested repo).
            const auto fs_path = statable_path(path, stmt->column_text(5));
            if (fs_path.empty())
            {
                ++report.unknown;
                continue;
            }

            // Stat the tracked path. An error_code (not-found, permission,
            // anything) reads as missing — the honest cheap answer is
            // "this path no longer answers the way the index expects."
            std::error_code mtime_ec;
            std::error_code size_ec;
            const auto disk_mtime = std::filesystem::last_write_time(fs_path, mtime_ec);
            const auto disk_size = std::filesystem::file_size(fs_path, size_ec);
            if (mtime_ec || size_ec)
            {
                report.missing.push_back(std::move(path));
                if (relative_row)
                {
                    ++report.missing_relative;
                }
                continue;
            }
            if (stat_unknown)
            {
                ++report.unknown;
                continue;
            }
            if (static_cast<std::int64_t>(disk_mtime.time_since_epoch().count()) != stmt->column_int64(3) ||
                static_cast<std::int64_t>(disk_size) != stmt->column_int64(4))
            {
                report.changed.push_back(std::move(path));
            }
        }
        for (auto& report : reports)
        {
            auto live = live_repo_name(db, report.repo_id);
            if (!live)
            {
                return std::unexpected(live.error());
            }
            report.live_name = live->has_value() ? std::move(**live) : report.repo;
            std::error_code ec;
            report.root_missing = !report.local_root.empty() && !std::filesystem::is_directory(kaarne::path_from_utf8(report.local_root), ec);
        }
        return reports;
    }

    std::expected<std::optional<bool>, Error> path_is_stale(Database& db, std::string_view path, std::string_view repo_root)
    {
        std::string sql = "SELECT fs.mtime, fs.size, COALESCE(r.local_root, '') FROM file f "
                          "JOIN repo r ON r.repo_id = f.repo_id JOIN file_state fs ON fs.file_id = f.file_id ";
        if (!repo_root.empty())
        {
            sql += "WHERE f.path = ? AND r.root_path = ?";
        }
        else
        {
            sql += "WHERE f.path = ?";
        }
        auto stmt = Statement::create(db, sql);
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, path); !r)
        {
            return std::unexpected(r.error());
        }
        if (!repo_root.empty())
        {
            if (auto r = stmt->bind(2, repo_root); !r)
            {
                return std::unexpected(r.error());
            }
        }
        auto row = stmt->step();
        if (!row)
        {
            return std::unexpected(row.error());
        }
        if (!*row)
        {
            return std::optional<bool>{}; // untracked — unknown, not a verdict
        }
        if (stmt->column_is_null(0) || stmt->column_is_null(1))
        {
            return std::optional<bool>{}; // no stat recorded — unknown
        }
        const auto stored_mtime = stmt->column_int64(0);
        const auto stored_size = stmt->column_int64(1);

        // relative row + no local root = honestly unknown.
        const auto fs_path = statable_path(path, stmt->column_text(2));
        if (fs_path.empty())
        {
            return std::optional<bool>{};
        }

        std::error_code mtime_ec;
        std::error_code size_ec;
        const auto disk_mtime = std::filesystem::last_write_time(fs_path, mtime_ec);
        const auto disk_size = std::filesystem::file_size(fs_path, size_ec);
        if (mtime_ec || size_ec)
        {
            return std::optional<bool>{true}; // gone (or unreadable) — the indexed rows no longer describe the disk
        }
        return std::optional<bool>{
            static_cast<std::int64_t>(disk_mtime.time_since_epoch().count()) != stored_mtime ||
            static_cast<std::int64_t>(disk_size) != stored_size};
    }

    std::expected<std::optional<TrackedPathRepo>, Error> find_repo_for_tracked_path(Database& db, std::string_view path)
    {
        const auto lookup = [&db](std::string_view stored_spelling) -> std::expected<std::optional<TrackedPathRepo>, Error> {
            auto stmt = Statement::create(
                db,
                "SELECT r.repo_id, r.root_path FROM file f JOIN repo r ON r.repo_id = f.repo_id WHERE f.path = ? ORDER BY r.repo_id LIMIT 1");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, stored_spelling); !r)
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
                return std::optional<TrackedPathRepo>{};
            }
            return std::optional<TrackedPathRepo>{TrackedPathRepo{
                .repo_id = stmt->column_int64(0),
                .root_path = stmt->column_text(1),
                .tracked_path = std::string(stored_spelling),
            }};
        };

        // Exact spelling first — legacy absolute rows, or a caller
        // already speaking the stored convention.
        auto exact = lookup(path);
        if (!exact || exact->has_value())
        {
            return exact;
        }

        // Relativize against every repo that has a local root and
        // check the stored spelling. Bounded by the repo count (small),
        // and repo_relative_path answers nullopt for roots that don't
        // prefix `path` — most repos short-circuit on the string check.
        auto repos = Statement::create(db, "SELECT local_root FROM repo WHERE local_root IS NOT NULL ORDER BY repo_id");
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
            const auto relative = repo_relative_path(repos->column_text(0), path);
            if (!relative)
            {
                continue;
            }
            auto found = lookup(*relative);
            if (!found || found->has_value())
            {
                return found;
            }
        }
        return std::optional<TrackedPathRepo>{};
    }

    std::expected<void, Error> mark_dirty_path(Database& db, std::int64_t repo_id, std::string_view path)
    {
        auto stmt = Statement::create(
            db,
            "INSERT INTO dirty_path (repo_id, path, marked_at) VALUES (?, ?, {NOW}) "
            "ON CONFLICT(repo_id, path) DO UPDATE SET marked_at = excluded.marked_at");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, repo_id); !r)
        {
            return r;
        }
        if (auto r = stmt->bind(2, path); !r)
        {
            return r;
        }
        if (auto r = stmt->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return {};
    }

    std::expected<std::vector<std::string>, Error> dirty_paths(Database& db, std::string_view repo_root_path)
    {
        auto stmt = Statement::create(
            db,
            "SELECT d.path FROM dirty_path d JOIN repo r ON r.repo_id = d.repo_id WHERE r.root_path = ? ORDER BY d.marked_at, d.path");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, repo_root_path); !r)
        {
            return std::unexpected(r.error());
        }
        std::vector<std::string> paths;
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
            paths.push_back(stmt->column_text(0));
        }
        return paths;
    }

    std::expected<std::int64_t, Error> count_dirty_paths(Database& db, std::string_view repo_root_path, std::string_view workspace_slug)
    {
        std::string sql = "SELECT COUNT(*) FROM dirty_path d JOIN repo r ON r.repo_id = d.repo_id ";
        if (!repo_root_path.empty())
        {
            sql += "WHERE r.root_path = ?";
        }
        else if (!workspace_slug.empty())
        {
            sql += "WHERE r.workspace_id = (SELECT workspace_id FROM workspace WHERE slug = ?)";
        }
        auto stmt = Statement::create(db, sql);
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (!repo_root_path.empty())
        {
            if (auto r = stmt->bind(1, repo_root_path); !r)
            {
                return std::unexpected(r.error());
            }
        }
        else if (!workspace_slug.empty())
        {
            if (auto r = stmt->bind(1, workspace_slug); !r)
            {
                return std::unexpected(r.error());
            }
        }
        auto row = stmt->step();
        if (!row)
        {
            return std::unexpected(row.error());
        }
        return stmt->column_int64(0);
    }

    std::expected<void, Error> clear_dirty_paths(Database& db, std::string_view repo_root_path)
    {
        auto stmt = Statement::create(db, "DELETE FROM dirty_path WHERE repo_id IN (SELECT repo_id FROM repo WHERE root_path = ?)");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, repo_root_path); !r)
        {
            return r;
        }
        if (auto r = stmt->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return {};
    }

    std::expected<void, Error> clear_dirty_paths_list(Database& db, std::string_view repo_root_path, const std::vector<std::string>& paths)
    {
        auto stmt = Statement::create(
            db, "DELETE FROM dirty_path WHERE repo_id IN (SELECT repo_id FROM repo WHERE root_path = ?) AND path = ?");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        for (const auto& path : paths)
        {
            if (auto r = stmt->reset(); !r)
            {
                return r;
            }
            if (auto r = stmt->bind(1, repo_root_path); !r)
            {
                return r;
            }
            if (auto r = stmt->bind(2, path); !r)
            {
                return r;
            }
            if (auto r = stmt->step(); !r)
            {
                return std::unexpected(r.error());
            }
        }
        return {};
    }

    std::expected<bool, Error> auto_repair_enabled(Database& db, std::string_view repo_root_path)
    {
        // The repo's seed, or a name of it (old or new).
        auto repo = find_repo_by_seed_or_name(db, repo_root_path);
        if (!repo)
        {
            return std::unexpected(repo.error());
        }
        if (!*repo)
        {
            return false;
        }
        auto stmt = Statement::create(db, "SELECT auto_repair FROM repo WHERE repo_id = ?");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, (*repo)->repo_id); !r)
        {
            return std::unexpected(r.error());
        }
        auto row = stmt->step();
        if (!row)
        {
            return std::unexpected(row.error());
        }
        return *row && stmt->column_int64(0) != 0;
    }

    std::expected<bool, Error> set_auto_repair(Database& db, std::string_view repo_root_path, bool enabled)
    {
        // Existence checked first (Database exposes no sqlite3_changes
        // wrapper): "repo unknown" must read as false, not as a silently
        // ineffective UPDATE.
        // The repo's seed, or a name of it -- an old or a new
        // name of a moved/renamed repo sets the flag on that one row (was: root_path = the argument).
        auto repo = find_repo_by_seed_or_name(db, repo_root_path);
        if (!repo)
        {
            return std::unexpected(repo.error());
        }
        if (!*repo)
        {
            return false;
        }

        auto stmt = Statement::create(db, "UPDATE repo SET auto_repair = ? WHERE repo_id = ?");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, static_cast<std::int64_t>(enabled ? 1 : 0)); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(2, (*repo)->repo_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return true;
    }

    std::expected<std::optional<std::int64_t>, Error> last_stale_count_served(Database& db, std::string_view session_id)
    {
        auto stmt = Statement::create(db, "SELECT stale_count FROM stale_notice_served WHERE session_id = ?");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, session_id); !r)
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
            return std::optional<std::int64_t>{};
        }
        return std::optional<std::int64_t>{stmt->column_int64(0)};
    }

    std::expected<void, Error> record_stale_count_served(Database& db, std::string_view session_id, std::int64_t count)
    {
        auto stmt = Statement::create(
            db,
            "INSERT INTO stale_notice_served (session_id, stale_count, served_at) VALUES (?, ?, {NOW}) "
            "ON CONFLICT(session_id) DO UPDATE SET stale_count = excluded.stale_count, served_at = excluded.served_at");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, session_id); !r)
        {
            return r;
        }
        if (auto r = stmt->bind(2, count); !r)
        {
            return r;
        }
        if (auto r = stmt->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return {};
    }

    std::expected<bool, Error> path_is_partial(Database& db, std::string_view path, std::string_view repo_root)
    {
        std::string sql = "SELECT fs.analysis_mode FROM file f "
                          "JOIN repo r ON r.repo_id = f.repo_id JOIN file_state fs ON fs.file_id = f.file_id ";
        if (!repo_root.empty())
        {
            sql += "WHERE f.path = ? AND r.root_path = ?";
        }
        else
        {
            sql += "WHERE f.path = ?";
        }
        auto stmt = Statement::create(db, sql);
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, path); !r)
        {
            return std::unexpected(r.error());
        }
        if (!repo_root.empty())
        {
            if (auto r = stmt->bind(2, repo_root); !r)
            {
                return std::unexpected(r.error());
            }
        }
        auto row = stmt->step();
        if (!row)
        {
            return std::unexpected(row.error());
        }
        if (!*row || stmt->column_is_null(0))
        {
            return false; // untracked / no mode recorded — not partial
        }
        return stmt->column_text(0) == "declarations";
    }

    std::expected<std::int64_t, Error> count_declarations_only_files_in_range(
        Database& db, std::int64_t repo_id, std::string_view lower, std::string_view upper, std::int64_t cap)
    {
        auto stmt = Statement::create(
            db,
            "SELECT COUNT(*) FROM (SELECT 1 FROM file f JOIN file_state fs ON fs.file_id = f.file_id "
            "WHERE f.repo_id = ? AND f.path >= ? AND f.path < ? AND fs.analysis_mode = 'declarations' LIMIT ?)");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, repo_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(2, lower); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(3, upper); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(4, cap); !r)
        {
            return std::unexpected(r.error());
        }
        auto step = stmt->step();
        if (!step)
        {
            return std::unexpected(step.error());
        }
        return *step ? stmt->column_int64(0) : 0;
    }

    // Moved unchanged from Mcp/Tools/ToolsMemory.cpp.
    // Is any currently-tracked file's path located under
    // `raw_path`? Used to skip the built-in Grep/Glob nudge when the
    // target directory isn't part of what kaarne actually covers, e.g. an
    // unindexed sibling directory on disk to the repo, which would
    // otherwise get a false nudge. Normalizes the same way
    // ingest does so the caller's raw path spelling
    // doesn't matter. A plain LIKE prefix match is a soft heuristic
    // (a sibling directory with a similar-prefixed name could
    // false-positive), not a strict filesystem containment check —
    // fine for a non-blocking reminder; this is the wrong mechanism
    // to lean on if the guard ever needs to be authoritative instead.
    std::expected<bool, Error> path_has_indexed_content(Database& db, std::string_view raw_path)
    {
        const std::string normalized = Storage::normalize_path(raw_path);
        auto stmt = Storage::Statement::create(db, "SELECT 1 FROM file WHERE path {ILIKE} ? LIMIT 1");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, normalized + "%"); !r)
        {
            return std::unexpected(r.error());
        }
        auto row = stmt->step();
        if (!row)
        {
            return std::unexpected(row.error());
        }
        if (*row)
        {
            return true;
        }

        // Stored paths are repo-relative — an absolute probe
        // (the hook's Grep/Glob target) matches nothing directly, so
        // relativize against each repo's local_root and retry. Same
        // soft-heuristic caveat as above; bounded by the repo count.
        auto repos = Storage::Statement::create(
            db, "SELECT repo_id, local_root FROM repo WHERE local_root IS NOT NULL ORDER BY repo_id");
        if (!repos)
        {
            return std::unexpected(repos.error());
        }
        while (true)
        {
            auto repo_row = repos->step();
            if (!repo_row)
            {
                return std::unexpected(repo_row.error());
            }
            if (!*repo_row)
            {
                break;
            }
            const std::string local_root = repos->column_text(1);
            std::optional<std::string> relative = Storage::repo_relative_path(local_root, normalized);
            // The probe target may BE the repo root — every file in
            // that repo is under it, so an empty relative prefix is a
            // real "yes" when the repo tracks anything at all.
            const bool probe_is_root = !relative && Storage::normalize_path(local_root) == normalized;
            if (!relative && !probe_is_root)
            {
                continue;
            }
            auto scoped = Storage::Statement::create(db, "SELECT 1 FROM file WHERE repo_id = ? AND path {ILIKE} ? LIMIT 1");
            if (!scoped)
            {
                return std::unexpected(scoped.error());
            }
            if (auto r = scoped->bind(1, repos->column_int64(0)); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = scoped->bind(2, (relative ? *relative : std::string{}) + "%"); !r)
            {
                return std::unexpected(r.error());
            }
            auto scoped_row = scoped->step();
            if (!scoped_row)
            {
                return std::unexpected(scoped_row.error());
            }
            if (*scoped_row)
            {
                return true;
            }
        }
        return false;
    }

    std::expected<std::vector<RegisteredLocalRoot>, Error> list_registered_local_roots(Database& db)
    {
        auto stmt = Statement::create(
            db, "SELECT repo_id, root_path, local_root FROM repo WHERE local_root IS NOT NULL AND local_root <> '' ORDER BY repo_id");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        std::vector<RegisteredLocalRoot> roots;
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
            roots.push_back(RegisteredLocalRoot{
                .repo_id = stmt->column_int64(0), .root_path = stmt->column_text(1), .local_root = stmt->column_text(2)});
        }
        return roots;
    }
} // namespace kaarne::Storage
