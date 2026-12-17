// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// How a PostgreSQL error becomes a
// Kaarne Error. Pure functions, no libpq: PgDriver.cpp feeds them the fields of
// a failed result; tests/storage_pg_error_test.cpp pins them without a server.
//
// Errors keep SQLite's rc vocabulary where callers branch on it: a
// serialization failure / deadlock / lock timeout (40001, 40P01, 55P03) is
// code 5 (SQLITE_BUSY: is_busy() and is_transient() say retry), an integrity
// violation (class 23) is code 19 (SQLITE_CONSTRAINT) with SQLite's own
// "UNIQUE constraint failed: t.c" wording first, anything else code 1. The
// SQLSTATE is always part of the message.

#include <string>
#include <string_view>

namespace kaarne::Storage::Pg
{
    inline constexpr int kCodeError = 1;      // SQLITE_ERROR's value
    inline constexpr int kCodeBusy = 5;       // SQLITE_BUSY's value
    inline constexpr int kCodeCantOpen = 14;  // SQLITE_CANTOPEN's value
    inline constexpr int kCodeConstraint = 19;// SQLITE_CONSTRAINT's value
    inline constexpr int kCodeMisuse = 21;    // SQLITE_MISUSE's value
    inline constexpr int kCodeRange = 25;     // SQLITE_RANGE's value

    // The rc a SQLSTATE maps to (kCodeBusy transient, kCodeConstraint integrity, kCodeError otherwise).
    [[nodiscard]] int error_code(std::string_view sqlstate);

    // SQLite's constraint-failure wording for an integrity SQLSTATE, from the
    // server's table/column/constraint/detail fields ("" when not class 23).
    [[nodiscard]] std::string constraint_message(std::string_view sqlstate, std::string_view table, std::string_view column,
                                                 std::string_view constraint, std::string_view detail);

    // The whole message for a failed statement: "[<constraint text> (]postgres <SQLSTATE>: <primary>[ -- <detail>][)][ [sql: <head>]]".
    [[nodiscard]] std::string error_message(std::string_view sqlstate, std::string_view primary, std::string_view detail, std::string_view table,
                                            std::string_view column, std::string_view constraint, std::string_view sql);

    // The first 200 bytes of `sql`, newlines/tabs flattened to spaces (for an error message).
    [[nodiscard]] std::string sql_head(std::string_view sql);
} // namespace kaarne::Storage::Pg
