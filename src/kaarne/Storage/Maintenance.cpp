// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/Maintenance.hpp"

#include "kaarne/Storage/SearchIndex.hpp"

#include <string>

namespace kaarne::Storage
{
    std::expected<void, Error> vacuum_into(Database& db, std::string_view snapshot_path)
    {
        // SQL string-literal escaping (double any embedded '), not a
        // parameter bind — VACUUM INTO's target is a filename expression,
        // not an ordinary bound value, and SQLite's own docs point at
        // exactly this literal-escaping approach for it.
        std::string escaped_snapshot_path;
        escaped_snapshot_path.reserve(snapshot_path.size());
        for (const char c : snapshot_path)
        {
            if (c == '\'')
            {
                escaped_snapshot_path.push_back('\'');
            }
            escaped_snapshot_path.push_back(c);
        }
        return db.execute("VACUUM INTO '" + escaped_snapshot_path + "'");
    }

    std::expected<void, Error> reset_code_index_tables(Database& db)
    {
        // The one DELETE script, split only
        // where the two search corpora sit so their clears go through
        // SearchIndex -- same statements, same order, same caller-owned
        // transaction; the first failure still stops the run.
        if (auto r = db.execute(R"sql(
            DELETE FROM edge;
            DELETE FROM edge_current;
            DELETE FROM symbol_current;
            DELETE FROM symbol_occurrence;
        )sql");
            !r)
        {
            return r;
        }
        if (auto r = search_index(db).clear_symbols(db); !r)
        {
            return r;
        }
        if (auto r = db.execute(R"sql(
            DELETE FROM symbol;
            DELETE FROM file_include;
        )sql");
            !r)
        {
            return r;
        }
        if (auto r = search_index(db).clear_file_lines(db); !r)
        {
            return r;
        }
        return db.execute(R"sql(
            DELETE FROM file_blob_history;
            DELETE FROM file_state;
            DELETE FROM dirty_path;
            DELETE FROM file_kept;
            DELETE FROM file;
            DELETE FROM extraction;
            DELETE FROM blob;
            DELETE FROM embedding WHERE owner_kind = 'symbol';
        )sql");
    }

    std::expected<Statement, Error> prepare_engine_version_query(Database& db)
    {
        return Statement::create(db, "SELECT sqlite_version()");
    }

    bool probe_fts5(Database& db)
    {
        return search_index(db).probe(db);
    }
} // namespace kaarne::Storage
