// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// SymbolStore.cpp split by operation into IndexFile.cpp
// / SymbolQueries.cpp / Forget.cpp / EntityResolve.cpp. Two helpers are
// needed by more than one of those files (join_fields by IndexFile.cpp and
// EntityResolve.cpp; clear_current_state by IndexFile.cpp and Forget.cpp),
// so they can't stay `static`/anonymous-namespace private the way the rest
// of the old file's helpers do — this header is their one shared home.
// Not part of the public Storage:: API; SymbolStore.hpp is unchanged and
// still the only header external callers include.

#include "kaarne/Error.hpp"
#include "kaarne/Storage/Database.hpp"

#include <cstdint>
#include <expected>
#include <initializer_list>
#include <string>
#include <string_view>
#include <vector>

namespace kaarne::Storage
{
    // 0x1F (ASCII Unit Separator) joins fields for a content-addressed hash
    // input — avoids "ab"+"c" colliding with "a"+"bc" for any field that
    // might itself contain a printable separator.
    [[nodiscard]] std::string join_fields(std::initializer_list<std::string_view> fields);

    // Clears this file's OLD current-state rows (edge_current, symbol_fts,
    // symbol_current, file_include) before writing fresh ones or retiring
    // the file entirely — correct for first-time indexing (no-op),
    // re-indexing (a removed/re-parented symbol doesn't linger), and
    // forget_deleted_file (the whole point of the call — this IS the
    // "forget_file coverage" for 'calls'/'includes' edges too,
    // since forget_deleted_file delegates entirely to this function; no
    // separate Forget.cpp change needed). edge_current is cleared by BOTH
    // src and dst matching this file's symbols — a resolved
    // cross-file 'calls' edge has its src here and its dst elsewhere,
    // unlike 'contains' whose src and dst are always in the same file.
    // file_include is cleared by src_file_id directly (files aren't
    // symbols, so it can't ride the symbol_current-scoped deletes above).
    [[nodiscard]] std::expected<void, Error> clear_current_state(Database& db, std::int64_t file_id);

    // No vector outlives its symbol. clear_current_state's callers take this file's
    // ids BEFORE the clear, then, once the file's new rows are written, hand them to
    // remove_vectors_of_gone_symbols. Only an id no longer in symbol_current loses
    // its vectors: a re-index rewrites every row, and a symbol that survives it (same
    // id) must not pay for a new embedding. Both run in the caller's transaction, so
    // the removal commits or rolls back with the rows.
    [[nodiscard]] std::expected<std::vector<std::string>, Error> current_symbol_ids_of_file(Database& db, std::int64_t file_id);
    [[nodiscard]] std::expected<void, Error> remove_vectors_of_gone_symbols(Database& db, const std::vector<std::string>& symbol_ids);
} // namespace kaarne::Storage
