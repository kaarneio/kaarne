// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/SymbolStore.hpp"

#include "kaarne/Storage/Statement.hpp"
#include "kaarne/Storage/SymbolStoreInternal.hpp"

namespace kaarne::Storage
{
    std::expected<void, Error> forget_deleted_file(Database& db, std::int64_t file_id)
    {
        // Three deletes across symbol_current's
        // cleanup, file_state, and file — previously three separate
        // autocommits, so a crash between them could leave file_state or
        // file behind with no current-state rows pointing at it.
        auto transaction = Transaction::begin(db);
        if (!transaction)
        {
            return std::unexpected(transaction.error());
        }
        if (auto r = forget_deleted_file_in_transaction(db, file_id); !r)
        {
            return r;
        }
        return transaction->commit();
    }

    std::expected<void, Error> forget_deleted_file_in_transaction(Database& db, std::int64_t file_id)
    {
        // Read before the clear; the file's symbols go, so do their vectors.
        auto symbol_ids = current_symbol_ids_of_file(db, file_id);
        if (!symbol_ids)
        {
            return std::unexpected(symbol_ids.error());
        }

        if (auto r = clear_current_state(db, file_id); !r)
        {
            return r;
        }

        if (auto r = remove_vectors_of_gone_symbols(db, *symbol_ids); !r)
        {
            return r;
        }

        // The file's version-trail rows go with the file row
        // their FK anchors to — this does NOT delete history in the sense
        // forget promises to keep it: the blobs stay (nothing ever deletes
        // a blob) and symbol_occurrence still connects a re-indexed path
        // to them through the honest `derived` rung; only the file_id
        // anchor is retired with the file_id itself.
        auto clear_history = Statement::create(db, "DELETE FROM file_blob_history WHERE file_id = ?");
        if (!clear_history)
        {
            return std::unexpected(clear_history.error());
        }
        if (auto r = clear_history->bind(1, file_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = clear_history->step(); !r)
        {
            return std::unexpected(r.error());
        }

        // file_state before file — file_state.file_id REFERENCES
        // file(file_id) and foreign keys are enforced
        // (SQLITE_DEFAULT_FOREIGN_KEYS=1). symbol_current's own FK to
        // file(file_id) was already satisfied by clear_current_state above.
        auto clear_file_state = Statement::create(db, "DELETE FROM file_state WHERE file_id = ?");
        if (!clear_file_state)
        {
            return std::unexpected(clear_file_state.error());
        }
        if (auto r = clear_file_state->bind(1, file_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = clear_file_state->step(); !r)
        {
            return std::unexpected(r.error());
        }

        // The kept-row record (file_kept, v148) goes with its row -- explicitly, before the file row,
        // so the order is the same on both backends; the FK cascade would also remove it.
        auto clear_kept = Statement::create(db, "DELETE FROM file_kept WHERE file_id = ?");
        if (!clear_kept)
        {
            return std::unexpected(clear_kept.error());
        }
        if (auto r = clear_kept->bind(1, file_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = clear_kept->step(); !r)
        {
            return std::unexpected(r.error());
        }

        auto clear_file = Statement::create(db, "DELETE FROM file WHERE file_id = ?");
        if (!clear_file)
        {
            return std::unexpected(clear_file.error());
        }
        if (auto r = clear_file->bind(1, file_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = clear_file->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return {};
    }
} // namespace kaarne::Storage
