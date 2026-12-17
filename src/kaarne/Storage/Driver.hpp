// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The driver
// interface every database backend implements. Database / Statement /
// Transaction (Database.hpp, Statement.hpp) keep their public names and
// become thin facades over these types, so the 722 statement sites in the
// stores never see a backend. SqliteDriver (SqliteDriver.{hpp,cpp}) is the
// first and, in this release, the only real implementation; a Postgres
// driver comes later. This header is backend-free: no <sqlite3.h>, no sqlite3
// types (tests/storage_leak_test.cpp enforces that sqlite3 lives only in
// SqliteDriver.*).
//
// Lifetimes: a Database owns exactly one Connection; a Statement owns
// exactly one StatementImpl prepared on that Connection and must not
// outlive it (the same rule the sqlite3_stmt / sqlite3 pair always had).
// The WriteQueue keeps owning the writer Database by value on
// every backend -- its ordering and locking are not a driver concern.

#include "kaarne/Error.hpp"

#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace kaarne::Storage
{
    // The SQL dialect a connection speaks. Stores never branch on it for
    // ordinary SQL (the portable subset, doc §5); the driver services --
    // placeholders, DDL/SQL-time tokens, table/column_exists -- do.
    enum class Dialect
    {
        Sqlite,
        Postgres,
    };

    [[nodiscard]] std::string_view dialect_name(Dialect dialect); // "sqlite" | "postgres"

    // What a backend can do. Callers ask instead of string-comparing a path
    // (":memory:") or a backend name.
    struct DriverFeatures
    {
        bool fts = false;           // a full-text engine behind SearchIndex (FTS5 on SQLite)
        bool returning = false;     // INSERT/UPDATE ... RETURNING
        bool online_backup = false; // Driver::backup (sqlite3_backup on SQLite)
        bool read_pool = false;     // reader connections are worth opening (false for SQLite ":memory:")
        bool file_backed = false;   // the database is a file Kaarne owns (false for ":memory:" and servers)
    };

    // How a transaction takes its locks. Immediate = SQLite's BEGIN IMMEDIATE
    // (the write lock at the top); a server backend maps
    // both to a plain BEGIN, so it serialises nothing: a count-then-write that
    // must not race takes Connection::lock_in_transaction too.
    enum class TxMode
    {
        Immediate,
        Deferred,
    };

    // Which connection a caller asks a driver for: the one general writer
    // (owned by the WriteQueue) or a reader.
    enum class ConnectionRole
    {
        Writer,
        Reader,
    };

    // One prepared statement. Parameter indices are 1-based, column indices
    // 0-based -- SQLite's own convention, which Statement has always exposed.
    class StatementImpl
    {
    public:
        virtual ~StatementImpl() = default;

        [[nodiscard]] virtual std::expected<void, Error> bind_text(int index, std::string_view value) = 0;
        [[nodiscard]] virtual std::expected<void, Error> bind_int64(int index, std::int64_t value) = 0;
        [[nodiscard]] virtual std::expected<void, Error> bind_double(int index, double value) = 0;
        [[nodiscard]] virtual std::expected<void, Error> bind_blob(int index, std::string_view bytes) = 0;
        [[nodiscard]] virtual std::expected<void, Error> bind_null(int index) = 0;

        // true = a row is available; false = done. A failure is the Error.
        [[nodiscard]] virtual std::expected<bool, Error> step() = 0;

        [[nodiscard]] virtual std::string column_text(int index) const = 0;
        [[nodiscard]] virtual std::int64_t column_int64(int index) const = 0;
        [[nodiscard]] virtual double column_double(int index) const = 0;
        [[nodiscard]] virtual std::string column_blob(int index) const = 0;
        [[nodiscard]] virtual bool column_is_null(int index) const = 0;

        // Rewind to before the first row AND clear every bound parameter.
        [[nodiscard]] virtual std::expected<void, Error> reset() = 0;
    };

    // One step of an online backup (BackupJob::step).
    struct BackupStep
    {
        enum class State
        {
            Progress, // pages copied, more to go
            Done,     // the copy is complete
            Busy,     // a lock conflict this step; the caller may retry
            Failed,   // anything else; finish() reports it
        };
        State state = State::Failed;
        int code = 0;       // the driver's native result code for this step (SQLite rc)
        int remaining = 0;  // pages still to copy after this step
        int page_count = 0; // pages in the source
    };

    // An online copy of one connection's database into another's, driven
    // step by step so the caller owns the policy (retry ceiling, stop
    // token, progress ticks -- PeriodicBackup). Destroying a job without
    // finish() releases it; finish() reports the outcome.
    class BackupJob
    {
    public:
        virtual ~BackupJob() = default;

        [[nodiscard]] virtual BackupStep step(int pages) = 0;

        // Releases the job and reports it: the last step's failure when it
        // did not reach Done, else a failure of the release itself.
        [[nodiscard]] virtual std::expected<void, Error> finish() = 0;
    };

    // What a
    // backend reports about ITSELF for /api/status -- typed per engine, so a reader knows
    // which fields exist. Nothing here is invented: a field a backend has no concept of is
    // absent (it lives in the other engine's struct), and an optional is empty only when its
    // probe was refused or returned no row.
    struct SqliteStatus
    {
        std::int64_t page_count{};     // PRAGMA page_count
        std::int64_t page_size{};      // PRAGMA page_size
        std::int64_t freelist_count{}; // PRAGMA freelist_count: unused (reclaimable) pages
        std::string journal_mode;      // lowercase, verbatim from PRAGMA journal_mode ("wal" | "memory" | "delete" | ...)
    };

    struct PostgresStatus
    {
        // Core: always read (a failure is the whole call's error).
        std::string server_version; // current_setting('server_version')
        int server_version_num{};   // current_setting('server_version_num')
        int block_size{};           // current_setting('block_size')
        std::string schema;         // current_schema(): the storage.schema Kaarne lives in

        // Extended / activity: empty when that probe was refused (privileges) or found no row.
        std::optional<std::int64_t> database_size_bytes; // pg_database_size(current_database()): the WHOLE database
        std::optional<std::string> wal_level;            // minimal | replica | logical
        std::optional<std::string> synchronous_commit;   // on | off | local | remote_write | remote_apply
        std::optional<bool> in_recovery;                 // pg_is_in_recovery(): true = a standby, writes fail
        std::optional<int> max_connections;
        std::optional<int> num_backends;                 // pg_stat_database.numbackends for this database
        std::optional<std::int64_t> xact_commit;
        std::optional<std::int64_t> xact_rollback;
        std::optional<std::int64_t> blks_hit;
        std::optional<std::int64_t> blks_read;
        std::optional<std::int64_t> deadlocks;
        std::optional<std::string> stats_reset;          // ISO-8601 UTC "YYYY-MM-DDTHH:MM:SSZ"; empty = never reset
    };

    // Connection::storage_facts(). Exactly one of `sqlite` / `postgres` is engaged, matching the
    // connection's dialect().
    struct StorageFacts
    {
        // SQLite: page_count * page_size (the file's own accounting, also right for ":memory:").
        // Postgres: Kaarne's own footprint, sum(pg_total_relation_size) over the tables and
        // materialized views of current_schema() -- what Kaarne stores, not the shared database.
        std::int64_t size_bytes{};
        std::optional<std::string> server_version; // the engine's version text (sqlite_version() / server_version)
        std::optional<SqliteStatus> sqlite;
        std::optional<PostgresStatus> postgres;
    };

    // A SERVER backend's schema-independent read for the storage check (Orchestrator::
    // run_storage_check), by Connection::server_probe(). Unlike StorageFacts it answers while the configured
    // schema does not exist yet (a fresh install the daemon has not migrated), so that case reads as
    // "reachable, schema_version 0" rather than a failed probe.
    struct ServerProbe
    {
        std::string server_version; // the server's version text (Postgres: current_setting('server_version'))
        bool in_recovery = false;   // a standby: writes fail (Postgres: pg_is_in_recovery())
        bool schema_exists = false; // the configured schema exists (Postgres: current_schema() is not NULL)
    };

    // One open connection to one database.
    class Connection
    {
    public:
        virtual ~Connection() = default;

        [[nodiscard]] virtual Dialect dialect() const = 0;
        [[nodiscard]] virtual DriverFeatures features() const = 0;

        [[nodiscard]] virtual std::expected<std::unique_ptr<StatementImpl>, Error> prepare(std::string_view sql) = 0;

        // SQL with no bound parameters and no result rows (DDL, scripts).
        [[nodiscard]] virtual std::expected<void, Error> execute(std::string_view sql) = 0;

        [[nodiscard]] virtual std::expected<void, Error> begin(TxMode mode) = 0;
        [[nodiscard]] virtual std::expected<void, Error> commit() = 0;
        [[nodiscard]] virtual std::expected<void, Error> rollback() = 0;

        // A named lock held until the open transaction ends, for a
        // count-then-write that must not race another connection, in this process
        // or another. SQLite: nothing to do, BEGIN IMMEDIATE already holds the one
        // write lock (no SQL runs). Postgres: an advisory lock scoped to the schema,
        // refused outside a transaction; its wait is bounded by set_busy_timeout and
        // ends in a transient error, like SQLite's busy wait. The statements after it
        // see what the previous holder committed. The default refuses by name, so a
        // new driver cannot silently over-admit; a wrapping Connection forwards it.
        [[nodiscard]] virtual std::expected<void, Error> lock_in_transaction(std::string_view name)
        {
            return std::unexpected(Error{.code = 0, .message = "lock_in_transaction(" + std::string(name) + ") is not supported by this storage driver"});
        }

        // Rows the most recent INSERT/UPDATE/DELETE on this connection changed.
        [[nodiscard]] virtual int changes() const = 0;

        // True while an explicit transaction is open on this connection.
        [[nodiscard]] virtual bool in_transaction() const = 0;

        // A lock conflict the caller should retry (SQLite BUSY/LOCKED; on a
        // server backend a serialization failure or deadlock).
        [[nodiscard]] virtual bool is_transient(const Error& error) const = 0;

        // An opaque per-connection identity for "is this the same database"
        // keys, never for SQL. Null once close_now() ran.
        [[nodiscard]] virtual const void* id() const = 0;

        [[nodiscard]] virtual std::expected<void, Error> set_busy_timeout(int milliseconds) = 0;

        // An explicit, logged close for a shutdown path; idempotent. The
        // Connection object stays valid (every later call fails cleanly).
        virtual void close_now() = 0;

        // The per-connection session settings a Kaarne database runs
        // with (SQLite: journal_mode=WAL checked, foreign_keys, busy_timeout,
        // synchronous). ensure_schema applies them, at the point it always
        // set those PRAGMAs; a backend with nothing to set does nothing.
        [[nodiscard]] virtual std::expected<void, Error> apply_session_settings()
        {
            return {};
        }

        // Existence checks for migration steps written once
        // for every backend (SQLite: sqlite_master / pragma_table_info).
        [[nodiscard]] virtual std::expected<bool, Error> table_exists(std::string_view table) = 0;
        [[nodiscard]] virtual std::expected<bool, Error> column_exists(std::string_view table, std::string_view column) = 0;

        // An online backup of this connection's database into
        // `destination` (features().online_backup). The default refuses --
        // a server backend's backup is the server's job.
        [[nodiscard]] virtual std::expected<std::unique_ptr<BackupJob>, Error> begin_backup_to(Connection& destination)
        {
            (void)destination;
            return std::unexpected(Error{.code = 0, .message = "online backup is not supported by this storage driver"});
        }

        // The engine's own facts for /api/status
        // (StorageFacts above). The engine-specific SQL lives here, behind the driver, never in
        // Status.cpp. The default refuses by name; a wrapping Connection forwards it.
        [[nodiscard]] virtual std::expected<StorageFacts, Error> storage_facts()
        {
            return std::unexpected(Error{.code = 0, .message = "storage facts are not supported by this storage driver"});
        }

        // The server probe above, read with the engine's own SQL behind the driver (never in
        // generic Storage code). Tolerates a missing schema. The default refuses by name; a wrapping
        // Connection forwards it.
        [[nodiscard]] virtual std::expected<ServerProbe, Error> server_probe()
        {
            return std::unexpected(Error{.code = 0, .message = "a server probe is not supported by this storage driver"});
        }
    };

    // Where a driver connects. The registry builds one from the resolved storage.*
    // config (RootsConfig); until then the SQLite facade fills `target`
    // with a file path or ":memory:".
    struct ConnectionSpec
    {
        std::string target;      // SQLite: a path, ":memory:" or a file: URI; a server backend: its DSN
        bool read_only = false;  // open an existing database without write access
        std::string schema;      // A server backend's schema (storage.schema; search_path), created by a Writer open; unused by sqlite
    };

    // One backend. Stateless: every Connection it opens is independent.
    class Driver
    {
    public:
        virtual ~Driver() = default;

        [[nodiscard]] virtual std::string_view name() const = 0; // the storage.backend value: "sqlite", ...
        [[nodiscard]] virtual Dialect dialect() const = 0;

        [[nodiscard]] virtual std::expected<std::unique_ptr<Connection>, Error> open(const ConnectionSpec& spec, ConnectionRole role) = 0;
    };
} // namespace kaarne::Storage
