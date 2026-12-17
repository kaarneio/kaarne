// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/SymbolStore.hpp"

#include "kaarne/Storage/Statement.hpp"

namespace kaarne::Storage
{
    std::expected<std::optional<std::int64_t>, Error> find_repo_id(Database& db, std::string_view repo_root_path)
    {
        auto repo_select = Statement::create(db, "SELECT repo_id FROM repo WHERE root_path = ?");
        if (!repo_select)
        {
            return std::unexpected(repo_select.error());
        }
        if (auto r = repo_select->bind(1, repo_root_path); !r)
        {
            return std::unexpected(r.error());
        }
        auto repo_row = repo_select->step();
        if (!repo_row)
        {
            return std::unexpected(repo_row.error());
        }
        if (!*repo_row)
        {
            return std::optional<std::int64_t>{};
        }
        return std::optional<std::int64_t>{repo_select->column_int64(0)};
    }

    std::expected<std::optional<std::int64_t>, Error> find_symbol_repo_id(Database& db, std::string_view symbol_id)
    {
        auto stmt = Statement::create(
            db, "SELECT f.repo_id FROM symbol_current sc JOIN file f ON f.file_id = sc.file_id WHERE sc.symbol_id = ?");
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
            return std::optional<std::int64_t>{};
        }
        return std::optional<std::int64_t>{stmt->column_int64(0)};
    }

    std::expected<std::vector<TrackedFile>, Error> list_indexed_paths(Database& db, std::string_view repo_root_path)
    {
        // Read-only repo_id lookup — deliberately not find_or_create_repo:
        // a repo that was never indexed has nothing to list deletions
        // against, and shouldn't be created just by asking.
        auto repo_id = find_repo_id(db, repo_root_path);
        if (!repo_id)
        {
            return std::unexpected(repo_id.error());
        }
        if (!*repo_id)
        {
            return std::vector<TrackedFile>{};
        }

        // With the row's current content, so a deletion list carries what it saw (the
        // O1 job guard compares it; a kept row's record is matched on it). LEFT JOIN: a row with no file_state reads "".
        auto file_select = Statement::create(
            db, "SELECT f.file_id, f.path, COALESCE(s.blob_id, '') FROM file f LEFT JOIN file_state s ON s.file_id = f.file_id WHERE f.repo_id = ?");
        if (!file_select)
        {
            return std::unexpected(file_select.error());
        }
        if (auto r = file_select->bind(1, **repo_id); !r)
        {
            return std::unexpected(r.error());
        }

        std::vector<TrackedFile> out;
        while (true)
        {
            auto row = file_select->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                break;
            }
            out.push_back(TrackedFile{
                .file_id = file_select->column_int64(0),
                .path = file_select->column_text(1),
                .blob_id = file_select->column_text(2),
            });
        }
        return out;
    }
} // namespace kaarne::Storage
