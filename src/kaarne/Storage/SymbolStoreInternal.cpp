// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/SymbolStoreInternal.hpp"

#include "kaarne/Storage/FileLineIndex.hpp"
#include "kaarne/Storage/SearchIndex.hpp"
#include "kaarne/Storage/Statement.hpp"
#include "kaarne/Vector/Store.hpp"


#include <cassert>

namespace kaarne::Storage
{
    std::string join_fields(std::initializer_list<std::string_view> fields)
    {
        std::string joined;
        bool first = true;
        for (const auto field : fields)
        {
            if (!first)
            {
                joined.push_back('\x1f');
            }
            joined += field;
            first = false;
        }
        return joined;
    }

    std::expected<std::vector<std::string>, Error> current_symbol_ids_of_file(Database& db, std::int64_t file_id)
    {
        auto select = Statement::create(db, "SELECT symbol_id FROM symbol_current WHERE file_id = ?");
        if (!select)
        {
            return std::unexpected(select.error());
        }
        if (auto r = select->bind(1, file_id); !r)
        {
            return std::unexpected(r.error());
        }
        std::vector<std::string> symbol_ids;
        while (true)
        {
            auto row = select->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                return symbol_ids;
            }
            symbol_ids.push_back(select->column_text(0));
        }
    }

    std::expected<void, Error> remove_vectors_of_gone_symbols(Database& db, const std::vector<std::string>& symbol_ids)
    {
        assert(db.in_transaction() && "remove_vectors_of_gone_symbols: must share the transaction that removed the rows");
        if (symbol_ids.empty())
        {
            return {};
        }
        auto still_current = Statement::create(db, "SELECT 1 FROM symbol_current WHERE symbol_id = ?");
        if (!still_current)
        {
            return std::unexpected(still_current.error());
        }
        for (const auto& symbol_id : symbol_ids)
        {
            if (auto r = still_current->bind(1, symbol_id); !r)
            {
                return std::unexpected(r.error());
            }
            auto row = still_current->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            const bool survives = *row;
            // Closed before the write below: no open read across it, on any backend.
            if (auto r = still_current->reset(); !r)
            {
                return std::unexpected(r.error());
            }
            if (survives)
            {
                continue;
            }
            if (auto removed = Vector::default_store().remove_owner(db, "symbol", symbol_id); !removed)
            {
                return std::unexpected(removed.error());
            }
        }
        return {};
    }

    std::expected<void, Error> clear_current_state(Database& db, std::int64_t file_id)
    {
        // This function does NOT
        // own its own Transaction — it deletes across five tables
        // (edge_current, symbol_fts, symbol_current, file_include, and
        // file_line_fts via forget_file_lines below), and a crash/BUSY
        // partway through would tear exactly the way this task's other
        // transaction wraps exist to prevent. Instead, both of today's
        // callers (IndexFile.cpp's index_file, Forget.cpp's
        // forget_deleted_file) already wrap their own call to this function
        // in a Storage::Transaction that also covers work before/after it —
        // so clear_current_state only documents (and, in debug builds,
        // asserts) that contract rather than nesting a second BEGIN
        // IMMEDIATE of its own, which SQLite doesn't support anyway.
        assert(
            db.in_transaction() &&
            "clear_current_state: caller must already hold a Storage::Transaction (BEGIN IMMEDIATE) — see this function's own comment");

        // dst-only was correct for 'contains' edges alone —
        // a containment pair's src (the parent) and dst (the child) are
        // always in the SAME file, so checking dst already caught every
        // 'contains' row this file was ever part of. It's NOT correct for
        // 'calls' (and, later, 'includes'/'inherits'): a resolved cross-
        // file call has its src in THIS file and its dst somewhere else
        // entirely — dst-only would never clear that row, leaving a stale
        // edge_current entry whose src symbol no longer exists in
        // symbol_current the moment this file's old symbols are replaced
        // below. Checking both directions makes this correct for every
        // edge kind uniformly, not just the one 'contains' happened to
        // work for by coincidence of its own shape.
        auto clear_edges = Statement::create(
            db,
            "DELETE FROM edge_current WHERE "
            "src_symbol_id IN (SELECT symbol_id FROM symbol_current WHERE file_id = ?) OR "
            "dst_symbol_id IN (SELECT symbol_id FROM symbol_current WHERE file_id = ?)");
        if (!clear_edges)
        {
            return std::unexpected(clear_edges.error());
        }
        if (auto r = clear_edges->bind(1, file_id); !r)
        {
            return r;
        }
        if (auto r = clear_edges->bind(2, file_id); !r)
        {
            return r;
        }
        if (auto r = clear_edges->step(); !r)
        {
            return std::unexpected(r.error());
        }

        // Same reasoning as edge_current above: clear symbol_fts (the
        // standalone lexical index, see Schema.cpp) for this file's old
        // symbols before symbol_current itself is cleared, while it can
        // still be used to enumerate which symbol_ids to drop.
        if (auto r = search_index(db).delete_file_symbols(db, file_id); !r)
        {
            return r;
        }

        auto clear_symbols = Statement::create(db, "DELETE FROM symbol_current WHERE file_id = ?");
        if (!clear_symbols)
        {
            return std::unexpected(clear_symbols.error());
        }
        if (auto r = clear_symbols->bind(1, file_id); !r)
        {
            return r;
        }
        if (auto r = clear_symbols->step(); !r)
        {
            return std::unexpected(r.error());
        }

        // file_include is CURRENT-only and keyed directly on
        // src_file_id (files aren't symbols, so it can't ride the
        // symbol_current-scoped deletes above) — cleared here so both
        // re-index and forget_deleted_file replace/retire this file's own
        // include rows the same way they already do for edge_current/
        // symbol_fts/symbol_current.
        auto clear_includes = Statement::create(db, "DELETE FROM file_include WHERE src_file_id = ?");
        if (!clear_includes)
        {
            return std::unexpected(clear_includes.error());
        }
        if (auto r = clear_includes->bind(1, file_id); !r)
        {
            return r;
        }
        if (auto r = clear_includes->step(); !r)
        {
            return std::unexpected(r.error());
        }

        // file_line_fts is keyed on file_id directly, the
        // same shape as file_include above — cleared here so
        // forget_deleted_file (the only OTHER caller of this function)
        // retires a deleted file's line rows too, not just its symbols.
        // index_file's own re-index path already calls index_file_lines/
        // forget_file_lines itself for the file it's actively writing, so
        // this is a harmless no-op there, not a second write race.
        if (auto r = forget_file_lines(db, file_id); !r)
        {
            return r;
        }
        return {};
    }
} // namespace kaarne::Storage
