// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The SQLite implementation of the
// driver interface (Driver.hpp). SqliteDriver.cpp is the ONE translation
// unit that includes <sqlite3.h> and calls sqlite3_* (besides
// PeriodicBackup.cpp until its backup moves into this driver);
// tests/storage_leak_test.cpp enforces it. Every behaviour here is the
// earlier Database.cpp / Statement.cpp code moved, not rewritten: the same
// open flags, the same error texts, the same rc in Error.code.

#include "kaarne/Storage/Driver.hpp"

#include <expected>
#include <filesystem>
#include <memory>
#include <string_view>

extern "C" struct sqlite3;

namespace kaarne::Storage
{
    class SqliteDriver final : public Driver
    {
    public:
        [[nodiscard]] std::string_view name() const override;
        [[nodiscard]] Dialect dialect() const override;

        // spec.target: a file path, ":memory:" or a "file:" URI. Writer and
        // Reader open the same way on SQLite (READWRITE|CREATE); spec.read_only
        // opens an EXISTING file read-only (immutable=1 when no -wal/-shm
        // sidecar shows a live writer) -- Database::open_read_only's contract.
        [[nodiscard]] std::expected<std::unique_ptr<Connection>, Error> open(const ConnectionSpec& spec, ConnectionRole role) override;
    };

    // The process-wide SQLite driver (stateless).
    [[nodiscard]] SqliteDriver& sqlite_driver();

    class Database;

    namespace Sqlite
    {
        // The raw sqlite3* under a SQLite Connection / Database, or nullptr for
        // any other driver's. The former Database::handle(), now reachable only
        // through this driver header: for SQLite-specific code paths that have
        // no driver-neutral meaning (PeriodicBackup's sqlite3_backup until it
        // moves into the driver; tests that inspect SQLite statement state).
        // A store never needs it -- Statement::create(Database&, sql) is the
        // way to run SQL.
        [[nodiscard]] sqlite3* native_handle(const Connection& connection);
        [[nodiscard]] sqlite3* native_handle(const Database& db);

        // True when another WAL-mode connection holds this database file open, in this process or another: an exclusive lock
        // on it is refused. Every Kaarne connection is one (apply_session_settings). An idle rollback-journal connection keeps no
        // lock and goes unseen. The rename step asks before renaming the file, because on POSIX a rename succeeds under a live daemon.
        // With no other connection this opens the file once, so a leftover WAL is checkpointed. Any other answer from SQLite
        // (a file that is no database, no permission) is false: then the rename decides.
        [[nodiscard]] bool database_file_held_open(const std::filesystem::path& path);
    } // namespace Sqlite
} // namespace kaarne::Storage
