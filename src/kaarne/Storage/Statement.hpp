// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include "kaarne/Error.hpp"
#include "kaarne/Storage/Driver.hpp"

#include <cstdint>
#include <expected>
#include <memory>
#include <string>
#include <string_view>

namespace kaarne::Storage
{
    class Database;

    // RAII owner of one prepared statement (a driver StatementImpl,
    // Driver.hpp). Move-only, same
    // private-constructor + factory convention as Database and
    // Parsing::Parser. Must not outlive the Database it was prepared on.
    class Statement
    {
    public:
        // Prepare `sql` on `db`'s connection, whatever its driver.
        [[nodiscard]] static std::expected<Statement, Error> create(const Database& db, std::string_view sql);

        ~Statement();
        Statement(const Statement&) = delete;
        Statement& operator=(const Statement&) = delete;
        Statement(Statement&& other) noexcept;
        Statement& operator=(Statement&& other) noexcept;

        // Parameter indices are 1-based, matching SQLite's own bind_*
        // convention directly rather than translating to/from 0-based.
        [[nodiscard]] std::expected<void, Error> bind(int index, std::string_view value);
        [[nodiscard]] std::expected<void, Error> bind(int index, std::int64_t value);
        [[nodiscard]] std::expected<void, Error> bind(int index, double value);
        [[nodiscard]] std::expected<void, Error> bind_null(int index);

        // Distinct from bind(string_view), which stores SQLite's TEXT
        // storage class — genuinely binary data (e.g. a float32 vector)
        // must go through bind_blob (sqlite3_bind_blob) instead, not text, to avoid any
        // encoding-aware handling of bytes that aren't valid text.
        [[nodiscard]] std::expected<void, Error> bind_blob(int index, std::string_view bytes);

        // Advances to the next row. `true` means a row is available (read it
        // via column_*()); `false` means the statement is done (SQLITE_DONE).
        // A genuine step failure comes back as the Error rather than folded
        // into a third bool state a caller could silently misread as "done".
        [[nodiscard]] std::expected<bool, Error> step();

        // Column indices are 0-based, matching SQLite's own column_*
        // convention. Only valid to call after step() returned true.
        [[nodiscard]] std::string column_text(int index) const;
        [[nodiscard]] std::int64_t column_int64(int index) const;
        [[nodiscard]] double column_double(int index) const;
        [[nodiscard]] bool column_is_null(int index) const;

        // Raw bytes, not NUL-truncated like column_text — required for a
        // genuinely binary column (e.g. a float32 vector).
        [[nodiscard]] std::string column_blob(int index) const;

        // Rewinds to before the first row and clears all bound parameters,
        // so the same prepared Statement can be re-executed.
        [[nodiscard]] std::expected<void, Error> reset();

    private:
        explicit Statement(std::unique_ptr<StatementImpl> impl);
        std::unique_ptr<StatementImpl> impl_; // null only once moved-from
    };
} // namespace kaarne::Storage
