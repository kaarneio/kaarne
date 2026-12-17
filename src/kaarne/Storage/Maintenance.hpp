// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include "kaarne/Error.hpp"
#include "kaarne/Storage/Database.hpp"
#include "kaarne/Storage/Statement.hpp"

#include <expected>
#include <string_view>

namespace kaarne::Storage
{
    // The whole-database operations
    // and engine probes that used to hand SQL text to Database::execute /
    // Statement::create from outside Storage/ (AdminCli.cpp, RootsConfig.cpp).
    // Every statement below is character-for-character the one its caller
    // used to run; behaviour, errors and connection are unchanged.

    // `kaarne --backup`'s snapshot: "VACUUM INTO '<path>'" with every
    // embedded ' doubled (SQL string-literal escaping -- VACUUM INTO's
    // target is a filename expression, not a bindable value). The
    // execute() error comes back unchanged.
    [[nodiscard]] std::expected<void, Error> vacuum_into(Database& db, std::string_view snapshot_path);

    // `kaarne --reset-code-index`'s one multi-statement DELETE script (child
    // tables before their FK parents). Runs on `db` as-is: the caller owns
    // the surrounding Transaction, exactly as before.
    [[nodiscard]] std::expected<void, Error> reset_code_index_tables(Database& db);

    // The storage check's engine-version read: "SELECT sqlite_version()"
    // prepared on `db`. The caller steps it and reads column 0 (so a
    // prepare failure and a step failure stay distinguishable).
    [[nodiscard]] std::expected<Statement, Error> prepare_engine_version_query(Database& db);

    // Whether FTS5 is compiled in: creates the temp probe table
    // temp.kaarne_storage_check_fts on `db` (a throwaway connection) and
    // answers whether that succeeded.
    [[nodiscard]] bool probe_fts5(Database& db);
} // namespace kaarne::Storage
