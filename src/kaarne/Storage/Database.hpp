// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include "kaarne/Error.hpp"
#include "kaarne/Storage/Driver.hpp"
#include "kaarne/Storage/LockTrace.hpp"

#include <chrono>
#include <expected>
#include <memory>
#include <string>
#include <string_view>

namespace kaarne::Storage
{
    // True when `error.code` is
    // SQLITE_BUSY (5) or SQLITE_LOCKED (6) — a transient lock conflict a
    // caller should retry, never a real failure (corruption, disk full,
    // constraint violation, ...). The raw integers, not the sqlite3.h
    // constants, deliberately: this header stays sqlite-implementation-
    // free (SqliteDriver.cpp is where <sqlite3.h> actually gets included,
    // and where this function is defined) — SQLITE_BUSY/SQLITE_LOCKED are
    // part of SQLite's own stable, documented C API, not something that
    // changes across versions. Requires Error.code to actually carry the
    // real sqlite rc, which every Database.cpp/Statement.cpp error site
    // now does (this same task) — before that fix this function would
    // never have returned true for anything, since every code was 0.
    [[nodiscard]] bool is_busy(const Error& error);

    // The code a write that ran
    // inside a caller's transaction reports when SQLite rolled that
    // transaction back on its own (SQLite's SQLITE_ABORT_ROLLBACK, 516): an
    // earlier statement in it failed with IOERR/FULL/NOMEM and that failure
    // was swallowed by a best-effort writer. Nothing of the transaction is
    // committed when this is returned.
    inline constexpr int kErrorTransactionRolledBack = 516;

    // True for a failure that may go away on its own and whose
    // write committed nothing -- SQLITE_IOERR (10), SQLITE_FULL (13),
    // SQLITE_NOMEM (7), compared on the primary code so an extended IOERR_*
    // code counts too, and kErrorTransactionRolledBack. BUSY/LOCKED are NOT
    // in this set (is_busy() keeps its own unbounded hold-and-retry);
    // a constraint violation, a corrupt file or a caller error is never in it.
    // Meant for a caller that holds the bytes and retries them later with a
    // bound, never for an immediate retry loop.
    [[nodiscard]] bool is_transient_write_failure(const Error& error);


    // RAII owner of one database Connection (Driver.hpp).
    // The dialect-neutral facade every store talks to; create() and
    // open_read_only() open through the SQLite driver (SqliteDriver.hpp),
    // from_connection() adopts a connection any other driver opened.
    // Construction can fail (bad path, corrupt file), so this follows the
    // same private-constructor + static-factory convention as Mcp::Server
    // and Parsing::Parser.
    class Database
    {
    public:
        [[nodiscard]] static std::expected<Database, Error> create(std::string_view path);

        // A Database over a connection some driver already opened (a test
        // driver today, the registry's Driver::open). `connection` must
        // be non-null.
        [[nodiscard]] static Database from_connection(std::unique_ptr<Connection> connection);

        // For `kaarne doctor`: an EXISTING database
        // opened SQLITE_OPEN_READONLY -- never created (a missing file is an
        // error, no file is made), never chmod'ed, and every write on the
        // connection fails. For read-only reports that must not migrate or
        // create anything. With no -wal/-shm beside the file (no live
        // writer) it opens `immutable=1`, so not even those sidecars are
        // created; with them present it is a plain read-only open.
        [[nodiscard]] static std::expected<Database, Error> open_read_only(std::string_view path);

        ~Database();
        Database(const Database&) = delete;
        Database& operator=(const Database&) = delete;
        Database(Database&& other) noexcept;
        Database& operator=(Database&& other) noexcept;

        // Executes `sql` directly with no bound parameters and no result
        // rows expected (DDL, PRAGMA). For SELECT or parameterized
        // statements, prepare a Statement on this Database instead.
        [[nodiscard]] std::expected<void, Error> execute(std::string_view sql);

        // The driver connection under this facade. Statement::create and
        // Transaction go through it; a store never needs it directly.
        // Precondition: not moved-from.
        [[nodiscard]] Connection& connection() const
        {
            return *conn_;
        }

        [[nodiscard]] Dialect dialect() const;
        [[nodiscard]] DriverFeatures features() const;

        // The driver facts a store
        // used to read straight off handle() with sqlite3_* calls, so no
        // store includes <sqlite3.h>. Each forwards to the Connection.
        //
        // changes(): rows the most recent INSERT/UPDATE/DELETE on THIS
        // connection changed -- sqlite3_changes(handle()), unchanged.
        [[nodiscard]] int changes() const;

        // in_transaction(): true while an explicit transaction is open on
        // this connection -- exactly sqlite3_get_autocommit(handle()) == 0.
        [[nodiscard]] bool in_transaction() const;

        // id(): an opaque per-connection identity (on SQLite the sqlite3*
        // itself, the value callers compared the former handle() by) --
        // for "is this the same Database" keys, never for SQL.
        [[nodiscard]] const void* id() const;

        // set_busy_timeout(ms): runs "PRAGMA busy_timeout=<ms>;" through
        // execute() -- character-for-character the statement Mcp::Server
        // used to send itself, same error on failure.
        [[nodiscard]] std::expected<void, Error> set_busy_timeout(int milliseconds);

        // Connection::apply_session_settings / table_exists /
        // column_exists (Driver.hpp), forwarded.
        [[nodiscard]] std::expected<void, Error> apply_session_settings();
        [[nodiscard]] std::expected<bool, Error> table_exists(std::string_view table) const;
        [[nodiscard]] std::expected<bool, Error> column_exists(std::string_view table, std::string_view column) const;

        // An explicit, LOGGED close for the one caller that actually wants
        // one — Mcp::Server's own destructor, once every thread that could
        // still touch this connection has already been joined (see
        // Server.cpp's own ~Server() comment). Uses sqlite3_close_v2, not
        // the plain sqlite3_close the ordinary destructor below still
        // calls: v2 tolerates a still-outstanding prepared statement or
        // backup handle on this connection by deferring the real close
        // instead of returning SQLITE_BUSY and leaking it open, which is
        // sqlite.org's own documented reason to prefer v2 from a shutdown
        // path where there is no good way to react to a failure anyway.
        // The rc is logged ONLY when it's not the ordinary SQLITE_OK (same
        // "silent for the common case" discipline every other write_*_log
        // helper in this codebase already follows) via a small helper
        // duplicated in SqliteDriver.cpp, not shared with Mcp::Server::
        // write_lifecycle_log — Storage:: must not gain an Mcp::
        // dependency just to log a close (see PeriodicBackup.cpp's own
        // write_backup_log comment for this codebase's established
        // precedent on that). Deliberately NOT folded into the ordinary
        // destructor itself: that would log on every single Database
        // close in the whole codebase, including every short-lived test
        // fixture and PeriodicBackup's own per-cycle connection — noise
        // this one-per-real-process-lifetime call site doesn't have.
        // Nulls the connection's handle once done, so the ordinary destructor's own close
        // (unchanged, still silent) becomes a safe no-op afterward;
        // idempotent for the same reason — a second call sees it already
        // null and does nothing.
        void close_now();

    private:
        explicit Database(std::unique_ptr<Connection> connection);
        // Null only once moved-from. close_now() keeps the Connection object
        // (its own handle is what closes), exactly as the raw pointer era kept
        // a Database object around after close_now().
        std::unique_ptr<Connection> conn_;
    };

    // RAII transaction guard — generalized to
    // one reusable type instead of five hand-rolled BEGIN/COMMIT/ROLLBACK
    // copies. A multi-statement write sequence (index_file's ~5-table
    // per-symbol writes, forget_deleted_file's three deletes, remember's
    // memory+fts+links, import_memories, resolve_entity_ids) has several
    // early-return-on-error points scattered through it; wrapping the
    // whole thing by hand would mean remembering to ROLLBACK at every one
    // of them, which is exactly the kind of thing that gets missed. This
    // rolls back automatically on destruction unless commit() ran —
    // ordinary RAII, an early `return std::unexpected(...)` anywhere in
    // the guarded scope is automatically safe.
    //
    // BEGIN IMMEDIATE, not the default DEFERRED: acquires the write lock
    // at the top, so a lock conflict fails fast at `begin()` instead of
    // partway through the sequence.
    class Transaction
    {
    public:
        // `label` defaults to this call's OWN
        // call site (CallSiteLabel, LockTrace.hpp) -- every one of this
        // class's existing begin() call sites gets a distinct, meaningful
        // "<file>:<line>" label for free, with zero call-site edits, the
        // same "small macro/default" instrumentation.
        // Only commit() ever reports it (a transaction that never
        // commits -- rolled back via the destructor -- was never a
        // completed write, so it has nothing to report here).
        [[nodiscard]] static std::expected<Transaction, Error> begin(Database& db, CallSiteLabel label = {});

        // Best-effort ROLLBACK if commit() never ran — a destructor can't
        // return std::expected, so a rollback failure here is unrecoverable
        // by construction; same "swallow it, the original error already
        // told the caller what mattered" reasoning as apply_migrations'
        // own rollback-on-failure path (Schema.cpp).
        ~Transaction();

        Transaction(const Transaction&) = delete;
        Transaction& operator=(const Transaction&) = delete;
        Transaction(Transaction&& other) noexcept;
        Transaction& operator=(Transaction&& other) noexcept;

        [[nodiscard]] std::expected<void, Error> commit();

    private:
        explicit Transaction(Database& db, std::string label, std::chrono::steady_clock::time_point started_at);
        Database* db_ = nullptr; // nullptr after commit() or once moved-from — the destructor's signal to do nothing

        // begin->commit wall-clock timing, for
        // the `sqlite-write-hold` line commit() emits when it's at/above
        // Storage::lock_trace_threshold_ms(). started_at_ is captured right
        // after "BEGIN IMMEDIATE" succeeds (Transaction::begin), i.e. the
        // instant the write lock is actually held.
        std::string label_;
        std::chrono::steady_clock::time_point started_at_{};
    };
} // namespace kaarne::Storage
