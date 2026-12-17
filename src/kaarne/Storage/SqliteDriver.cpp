// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/SqliteDriver.hpp"

#include "kaarne/LogPath.hpp"
#include "kaarne/Platform/Paths.hpp"
#include "kaarne/SecretFiles.hpp"
#include "kaarne/Storage/Database.hpp"
#include "kaarne/Utf8Path.hpp"

#include <sqlite3.h>

#include <algorithm>
#include <filesystem>
#include <optional>
#include <string>
#include <utility>

// This file is the former
// Database.cpp + Statement.cpp sqlite3 code, moved behind Connection /
// StatementImpl unchanged -- same calls, same order, same error texts.

namespace kaarne::Storage
{
    namespace
    {
        [[nodiscard]] std::expected<std::unique_ptr<StatementImpl>, Error> prepare_native(sqlite3* db, std::string_view sql);

        // Same fopen/fallback/timestamp shape as
        // every other write_*_log helper in this codebase (Mcp::Server::
        // write_lifecycle_log, ToolsOrchestrator.cpp's write_tools_log,
        // PeriodicBackup.cpp's write_backup_log, ...) — deliberately
        // duplicated rather than shared; see close_now()'s own header
        // comment (Database.hpp) for why Storage:: can't just call
        // Mcp::Server::write_lifecycle_log here.
        void write_database_close_log(int rc)
        {
            // Routed through the shared root
            // resolver (kaarne/LogPath.hpp) instead of a bare cwd-relative
            // fopen(".kaarne/server.log").
            const char* error_text = sqlite3_errstr(rc);
            kaarne::append_server_log_line("Database::close_now: sqlite3_close_v2 returned non-OK rc=" + std::to_string(rc) + " (" +
                                          (error_text != nullptr ? error_text : "(null)") + ")");
        }

        // This used to call sqlite3_errmsg(db)
        // when a live connection was available — but that reads the
        // CONNECTION's own last-error slot, which is shared, mutable state:
        // any other statement on the same db_ (sqlite3_step, sqlite3_reset/
        // sqlite3_clear_bindings, another Statement's own prepare/bind) can
        // overwrite that slot between this rc being produced and this line
        // reading it back out. A log line once paired
        // "sqlite rc 5" (SQLITE_BUSY) with sqlite3_errmsg's text for rc 0
        // ("not an error") — a stale read of that shared slot, not a real
        // mismatch. sqlite3_errstr(rc) is a pure lookup from the integer
        // result code alone — zero connection-state dependency, so it can
        // never go stale — same shape as a constexpr-style lookup table
        // elsewhere in this codebase. `db` is no longer needed here at all.
        // `.code` used to always
        // be 0 — every caller checking BUSY/LOCKED-ness (retry logic,
        // is_busy() below) had nothing to branch on and had to
        // string-match `.message`, which nobody actually did, so no write
        // path in this codebase retried on BUSY; a lock
        // conflict just silently failed and dropped whatever was being
        // written. `rc` is the real sqlite result code at every call site
        // below — carrying it costs nothing and was always the intent (see
        // Error.hpp's own top comment: "the field's only real use was
        // carrying an sqlite return code").
        [[nodiscard]] Error sqlite_error(std::string_view what, int rc)
        {
            return Error{
                .code = rc,
                .message = std::string(what) + ": " + sqlite3_errstr(rc) + " (sqlite rc " + std::to_string(rc) + ")",
            };
        }

        class SqliteStatement final : public StatementImpl
        {
        public:
            explicit SqliteStatement(sqlite3_stmt* stmt) : stmt_(stmt)
            {
            }

            ~SqliteStatement() override
            {
                if (stmt_ != nullptr)
                {
                    sqlite3_finalize(stmt_);
                }
            }

            SqliteStatement(const SqliteStatement&) = delete;
            SqliteStatement& operator=(const SqliteStatement&) = delete;

            std::expected<void, Error> bind_text(int index, std::string_view value) override
            {
                const int rc = sqlite3_bind_text(
                    stmt_,
                    index,
                    value.data(),
                    static_cast<int>(value.size()),
                    SQLITE_TRANSIENT); // SQLite makes its own copy; `value` need not outlive this call

                if (rc != SQLITE_OK)
                {
                    return std::unexpected(sqlite_error("sqlite3_bind_text", rc));
                }
                return {};
            }

            std::expected<void, Error> bind_int64(int index, std::int64_t value) override
            {
                const int rc = sqlite3_bind_int64(stmt_, index, value);
                if (rc != SQLITE_OK)
                {
                    return std::unexpected(sqlite_error("sqlite3_bind_int64", rc));
                }
                return {};
            }

            std::expected<void, Error> bind_double(int index, double value) override
            {
                const int rc = sqlite3_bind_double(stmt_, index, value);
                if (rc != SQLITE_OK)
                {
                    return std::unexpected(sqlite_error("sqlite3_bind_double", rc));
                }
                return {};
            }

            std::expected<void, Error> bind_blob(int index, std::string_view bytes) override
            {
                const int rc = sqlite3_bind_blob(
                    stmt_,
                    index,
                    bytes.data(),
                    static_cast<int>(bytes.size()),
                    SQLITE_TRANSIENT); // SQLite makes its own copy; `bytes` need not outlive this call

                if (rc != SQLITE_OK)
                {
                    return std::unexpected(sqlite_error("sqlite3_bind_blob", rc));
                }
                return {};
            }

            std::expected<void, Error> bind_null(int index) override
            {
                const int rc = sqlite3_bind_null(stmt_, index);
                if (rc != SQLITE_OK)
                {
                    return std::unexpected(sqlite_error("sqlite3_bind_null", rc));
                }
                return {};
            }

            std::expected<bool, Error> step() override
            {
                const int rc = sqlite3_step(stmt_);
                if (rc == SQLITE_ROW)
                {
                    return true;
                }
                if (rc == SQLITE_DONE)
                {
                    return false;
                }
                return std::unexpected(sqlite_error("sqlite3_step", rc));
            }

            std::string column_text(int index) const override
            {
                // sqlite3_column_text's return is NOT
                // guaranteed null-terminated at the semantic end of the value —
                // an embedded NUL byte is valid TEXT content, and std::string's
                // C-string constructor would silently truncate there. Same fix
                // shape as column_blob just below: call sqlite3_column_bytes()
                // AFTER sqlite3_column_text() (SQLite's own documented safe
                // order — the reverse can trigger a representation conversion)
                // and use it as the real length.
                const auto* text = reinterpret_cast<const char*>(sqlite3_column_text(stmt_, index));
                const int size = sqlite3_column_bytes(stmt_, index);
                return text != nullptr && size > 0 ? std::string(text, static_cast<std::size_t>(size)) : std::string{};
            }

            std::int64_t column_int64(int index) const override
            {
                return sqlite3_column_int64(stmt_, index);
            }

            double column_double(int index) const override
            {
                return sqlite3_column_double(stmt_, index);
            }

            std::string column_blob(int index) const override
            {
                const auto* data = reinterpret_cast<const char*>(sqlite3_column_blob(stmt_, index));
                const int size = sqlite3_column_bytes(stmt_, index);
                return data != nullptr && size > 0 ? std::string(data, static_cast<std::size_t>(size)) : std::string{};
            }

            bool column_is_null(int index) const override
            {
                return sqlite3_column_type(stmt_, index) == SQLITE_NULL;
            }

            std::expected<void, Error> reset() override
            {
                // Also clears bound parameters (not just execution position) —
                // reset() exists specifically to re-run a Statement for another row,
                // and leaving a stale bound value for any parameter the caller
                // forgets to rebind is the more dangerous default.
                const int rc = sqlite3_reset(stmt_);
                sqlite3_clear_bindings(stmt_);
                if (rc != SQLITE_OK)
                {
                    return std::unexpected(sqlite_error("sqlite3_reset", rc));
                }
                return {};
            }

        private:
            sqlite3_stmt* stmt_ = nullptr;
        };

        // sqlite3_backup_init/step/finish behind BackupJob,
        // moved from PeriodicBackup.cpp's online_backup -- the same calls and
        // the same error texts; the retry/stop/progress policy stays in
        // PeriodicBackup, which drives step() exactly as it drove
        // sqlite3_backup_step.
        class SqliteBackupJob final : public BackupJob
        {
        public:
            explicit SqliteBackupJob(sqlite3_backup* backup) : backup_(backup)
            {
            }

            ~SqliteBackupJob() override
            {
                if (backup_ != nullptr)
                {
                    sqlite3_backup_finish(backup_);
                }
            }

            SqliteBackupJob(const SqliteBackupJob&) = delete;
            SqliteBackupJob& operator=(const SqliteBackupJob&) = delete;

            BackupStep step(int pages) override
            {
                if (backup_ == nullptr)
                {
                    return BackupStep{.state = BackupStep::State::Failed, .code = SQLITE_MISUSE};
                }
                last_rc_ = sqlite3_backup_step(backup_, pages);
                BackupStep result{.code = last_rc_};
                if (last_rc_ == SQLITE_OK)
                {
                    result.state = BackupStep::State::Progress;
                }
                else if (last_rc_ == SQLITE_DONE)
                {
                    result.state = BackupStep::State::Done;
                }
                else if (last_rc_ == SQLITE_BUSY || last_rc_ == SQLITE_LOCKED)
                {
                    result.state = BackupStep::State::Busy;
                }
                else
                {
                    result.state = BackupStep::State::Failed;
                }
                if (result.state == BackupStep::State::Progress || result.state == BackupStep::State::Done)
                {
                    result.remaining = sqlite3_backup_remaining(backup_);
                    result.page_count = sqlite3_backup_pagecount(backup_);
                }
                return result;
            }

            std::expected<void, Error> finish() override
            {
                const int finish_rc = backup_ != nullptr ? sqlite3_backup_finish(backup_) : SQLITE_MISUSE;
                backup_ = nullptr;
                if (last_rc_ != SQLITE_DONE)
                {
                    return std::unexpected(Error{.code = last_rc_, .message = "sqlite3_backup_step failed (sqlite rc " + std::to_string(last_rc_) + ")"});
                }
                if (finish_rc != SQLITE_OK)
                {
                    return std::unexpected(
                        Error{.code = finish_rc, .message = "sqlite3_backup_finish failed (sqlite rc " + std::to_string(finish_rc) + ")"});
                }
                return {};
            }

        private:
            sqlite3_backup* backup_ = nullptr;
            int last_rc_ = SQLITE_OK; // the former loop's `int rc = SQLITE_OK;`
        };

        class SqliteConnection final : public Connection
        {
        public:
            SqliteConnection(sqlite3* db, bool file_backed) : db_(db), file_backed_(file_backed)
            {
            }

            ~SqliteConnection() override
            {
                if (db_ != nullptr)
                {
                    sqlite3_close(db_);
                }
            }

            SqliteConnection(const SqliteConnection&) = delete;
            SqliteConnection& operator=(const SqliteConnection&) = delete;

            [[nodiscard]] sqlite3* native() const
            {
                return db_;
            }

            Dialect dialect() const override
            {
                return Dialect::Sqlite;
            }

            DriverFeatures features() const override
            {
                return DriverFeatures{
                    .fts = true,
                    .returning = true,
                    .online_backup = file_backed_,
                    .read_pool = file_backed_,
                    .file_backed = file_backed_,
                };
            }

            std::expected<std::unique_ptr<StatementImpl>, Error> prepare(std::string_view sql) override
            {
                return prepare_native(db_, sql);
            }

            std::expected<void, Error> execute(std::string_view sql) override
            {
                const std::string sql_owned{sql}; // sqlite3_exec needs a null-terminated C string.
                char* errmsg = nullptr;
                const int rc = sqlite3_exec(db_, sql_owned.c_str(), nullptr, nullptr, &errmsg);

                if (rc != SQLITE_OK)
                {
                    std::string message = errmsg != nullptr ? errmsg : sqlite3_errstr(rc);
                    sqlite3_free(errmsg);
                    // Carry the real rc — see sqlite_error()'s
                    // own comment for why this used to always be 0.
                    return std::unexpected(Error{
                        .code = rc,
                        .message = "sqlite3_exec: " + message + " (sqlite rc " + std::to_string(rc) + ")",
                    });
                }

                return {};
            }

            std::expected<void, Error> begin(TxMode mode) override
            {
                // BEGIN IMMEDIATE, not the default DEFERRED, for Transaction:
                // acquires the write lock at the top, so a lock conflict fails
                // fast at begin() instead of partway through the sequence.
                // The exact text the earlier Transaction::begin sent.
                return execute(mode == TxMode::Immediate ? "BEGIN IMMEDIATE;" : "BEGIN;");
            }

            std::expected<void, Error> commit() override
            {
                return execute("COMMIT;");
            }

            std::expected<void, Error> rollback() override
            {
                return execute("ROLLBACK;");
            }

            int changes() const override
            {
                return sqlite3_changes(db_);
            }

            bool in_transaction() const override
            {
                return sqlite3_get_autocommit(db_) == 0;
            }

            bool is_transient(const Error& error) const override
            {
                return is_busy(error);
            }

            std::expected<void, Error> lock_in_transaction(std::string_view) override
            {
                return {}; // begin(TxMode::Immediate) already holds the database's one write lock
            }

            const void* id() const override
            {
                return db_;
            }

            std::expected<void, Error> set_busy_timeout(int milliseconds) override
            {
                return execute("PRAGMA busy_timeout=" + std::to_string(milliseconds) + ";");
            }

            void close_now() override
            {
                if (db_ == nullptr)
                {
                    return;
                }
                const int rc = sqlite3_close_v2(db_);
                if (rc != SQLITE_OK)
                {
                    write_database_close_log(rc);
                }
                db_ = nullptr;
            }

            std::expected<void, Error> apply_session_settings() override
            {
                // Session-scoped PRAGMAs: not persisted in the database file, so
                // every connection (including this one) needs to set them again on
                // open, regardless of whether the schema itself needs creating.
                //
                // journal_mode is not a fire-and-forget PRAGMA like the two below —
                // SQLite documents that a failed journal-mode change "returns the
                // original journal mode" rather than an error, so a plain
                // execute() (sqlite3_exec with a null callback) would silently
                // discard the one signal that tells us whether WAL actually took.
                // That matters specifically because WAL requires shared memory
                // between processes on the SAME machine — it "does not work over a
                // network filesystem" (SQLite's own wal.html) — so a kaarne.db placed
                // on a mapped network drive is exactly the configuration this check
                // exists to refuse rather than run silently.
                // Scoped to a nested block so journal_mode_stmt's underlying
                // prepared sqlite3_stmt is finalized (via Statement's destructor)
                // before this function does anything else — critically, before
                // apply_migrations below ever runs a BEGIN/COMMIT. With this
                // statement left open for the rest of the
                // function's stack frame, apply_migrations' `COMMIT;` fails with
                // "cannot commit transaction - SQL statements in progress" —
                // SQLite refuses to commit while ANY prepared statement on the
                // same connection is still unfinalized, and this one, having been
                // stepped exactly once and never reset or finalized, would stay open
                // for as long as ensure_schema's own stack frame did.
                std::string actual_journal_mode;
                {
                    auto journal_mode_stmt = prepare_native(db_, "PRAGMA journal_mode=WAL;");
                    if (!journal_mode_stmt)
                    {
                        return std::unexpected(journal_mode_stmt.error());
                    }
                    auto journal_mode_row = (*journal_mode_stmt)->step();
                    if (!journal_mode_row)
                    {
                        return std::unexpected(journal_mode_row.error());
                    }
                    if (!*journal_mode_row)
                    {
                        return std::unexpected(Error{.code = 0, .message = "ensure_schema: PRAGMA journal_mode=WAL returned no row"});
                    }
                    actual_journal_mode = (*journal_mode_stmt)->column_text(0);
                }
                // "memory" is the one other acceptable answer, not a failure: SQLite
                // documents that an in-memory database's journal_mode "is either
                // MEMORY or OFF and can not be changed to any other value" — it's
                // structurally exempt, not silently degraded, and the whole reason
                // for this check (multiple processes sharing one file over a
                // filesystem that may not honor locking) doesn't apply to a
                // connection with no file at all. Kaarne's own test suite opens
                // ":memory:" throughout, so this exemption is load-bearing, not
                // theoretical.
                if (actual_journal_mode != "wal" && actual_journal_mode != "memory")
                {
                    return std::unexpected(Error{
                        .code = 0,
                        .message = "ensure_schema: could not enable WAL journal mode (got \"" + actual_journal_mode +
                                   "\" instead). This usually means the database file is on a filesystem that doesn't support WAL — e.g. a "
                                   "network share or mapped drive. Refusing to start rather than risk running the corruption-prone "
                                   "configuration SQLite's own documentation warns about (see wal.html and useovernet.html): the database "
                                   "must live on genuinely local storage.",
                    });
                }

                if (auto r = execute("PRAGMA foreign_keys=ON;"); !r)
                {
                    return r;
                }
                if (auto r = execute("PRAGMA busy_timeout=5000;"); !r)
                {
                    return r;
                }
                // The WAL
                // check right above is what makes this safe. SQLite's docs on
                // synchronous=NORMAL are explicit that its one real risk is losing
                // the most recent commit(s) — never corruption — and ONLY on an
                // actual power loss/OS crash that tears through the OS write cache
                // before it reaches the disk; a plain process crash (Kaarne segfaults,
                // gets killed, whatever) is fully safe under WAL+NORMAL because the
                // OS itself already has every committed page durably in its own
                // cache/filesystem by the time write()/fsync() for that commit
                // returned to sqlite — what NORMAL skips is the *extra* fsync
                // FULL(default) would also do per-commit, which only guards against
                // the disk losing power mid-write, not against this process dying.
                // For a transcript log specifically — high-volume, replayable
                // append-only rows, not the kind of financial-ledger data where
                // losing the literal last transaction on a power outage would be
                // unacceptable — that's exactly the right trade: every ordinary
                // crash/restart this codebase actually has to survive (the case
                // retry_on_busy/pending_unpersisted_output above exist for) keeps
                // full durability, and only the genuinely rare "the machine lost
                // power mid-fsync" case can drop the last tick or two of output,
                // which is also the scenario an in-flight AgentProcess's own stdout
                // was never going to survive anyway.
                if (auto r = execute("PRAGMA synchronous=NORMAL;"); !r)
                {
                    return r;
                }
                return {};
            }

            std::expected<bool, Error> table_exists(std::string_view table) override
            {
                return exists_query("SELECT 1 FROM sqlite_master WHERE type = 'table' AND name = ?1", table, {});
            }

            std::expected<bool, Error> column_exists(std::string_view table, std::string_view column) override
            {
                return exists_query("SELECT 1 FROM pragma_table_info(?1) WHERE name = ?2", table, column);
            }

            std::expected<std::unique_ptr<BackupJob>, Error> begin_backup_to(Connection& destination) override
            {
                auto* dest = dynamic_cast<SqliteConnection*>(&destination);
                if (dest == nullptr)
                {
                    return std::unexpected(Error{.code = SQLITE_MISUSE, .message = "sqlite3_backup_init: the destination is not a SQLite connection"});
                }
                sqlite3_backup* backup = sqlite3_backup_init(dest->db_, "main", db_, "main");
                if (backup == nullptr)
                {
                    // sqlite3_backup_init returning nullptr means the FAILURE is
                    // recorded on the destination connection's own error state
                    // (SQLite's documented contract) — sqlite3_errcode reads it
                    // back, same rc-carrying fix as everywhere else.
                    return std::unexpected(Error{
                        .code = sqlite3_errcode(dest->db_),
                        .message = "sqlite3_backup_init failed: " + std::string(sqlite3_errmsg(dest->db_)),
                    });
                }
                return std::make_unique<SqliteBackupJob>(backup);
            }

            // The PRAGMAs Status.cpp used to run itself,
            // moved here verbatim (same statements, same order, same "no row" text), plus
            // freelist_count and the library version. size_bytes = page_count * page_size.
            std::expected<StorageFacts, Error> storage_facts() override
            {
                auto page_count = single_value(db_, "PRAGMA page_count");
                if (!page_count)
                {
                    return std::unexpected(page_count.error());
                }
                auto page_size = single_value(db_, "PRAGMA page_size");
                if (!page_size)
                {
                    return std::unexpected(page_size.error());
                }
                auto journal_mode = single_value(db_, "PRAGMA journal_mode");
                if (!journal_mode)
                {
                    return std::unexpected(journal_mode.error());
                }
                auto freelist_count = single_value(db_, "PRAGMA freelist_count");
                if (!freelist_count)
                {
                    return std::unexpected(freelist_count.error());
                }
                auto version = single_value(db_, "SELECT sqlite_version()");
                if (!version)
                {
                    return std::unexpected(version.error());
                }
                SqliteStatus sqlite{
                    .page_count = page_count->int64,
                    .page_size = page_size->int64,
                    .freelist_count = freelist_count->int64,
                    .journal_mode = std::move(journal_mode->text),
                };
                StorageFacts facts;
                facts.size_bytes = sqlite.page_count * sqlite.page_size;
                facts.server_version = std::move(version->text);
                facts.sqlite = std::move(sqlite);
                return facts;
            }

        private:
            struct SingleValue
            {
                std::int64_t int64 = 0;
                std::string text;
            };

            // The one row `sql` returns, column 0 read both ways; the statement is finalized
            // before returning. No row is an error, in database_status's own words.
            [[nodiscard]] static std::expected<SingleValue, Error> single_value(sqlite3* db, std::string_view sql)
            {
                auto stmt = prepare_native(db, sql);
                if (!stmt)
                {
                    return std::unexpected(stmt.error());
                }
                auto row = (*stmt)->step();
                if (!row)
                {
                    return std::unexpected(row.error());
                }
                if (!*row)
                {
                    return std::unexpected(Error{.code = 0, .message = "database_status: query returned no row: " + std::string(sql)});
                }
                return SingleValue{.int64 = (*stmt)->column_int64(0), .text = (*stmt)->column_text(0)};
            }

            // One row or none: true when `sql` (with ?1/?2 bound to `a`/`b`)
            // returns a row. The statement is finalized before returning.
            [[nodiscard]] std::expected<bool, Error> exists_query(std::string_view sql, std::string_view a, std::optional<std::string_view> b)
            {
                auto stmt = prepare_native(db_, sql);
                if (!stmt)
                {
                    return std::unexpected(stmt.error());
                }
                if (auto bound = (*stmt)->bind_text(1, a); !bound)
                {
                    return std::unexpected(bound.error());
                }
                if (b)
                {
                    if (auto bound = (*stmt)->bind_text(2, *b); !bound)
                    {
                        return std::unexpected(bound.error());
                    }
                }
                return (*stmt)->step();
            }

            sqlite3* db_ = nullptr;
            bool file_backed_ = false;
        };

        [[nodiscard]] std::expected<std::unique_ptr<Connection>, Error> open_read_write(const std::string& path_owned)
        {
            sqlite3* db = nullptr;
            // A database FILE is created owner-only (0600) on POSIX -- sqlite's own create would take the
            // umask default (0644). Only a real file path: not ":memory:", not a "file:" URI, not empty. On
            // Windows this is an honest no-op. Never an error: if the create fails, sqlite's own open reports it.
            const bool is_plain_file = !path_owned.empty() && path_owned != ":memory:" && !path_owned.starts_with("file:");
            if (is_plain_file)
            {
                Platform::create_private_file_if_missing(path_from_utf8(path_owned));
            }
            const int rc = sqlite3_open_v2(
                path_owned.c_str(),
                &db,
                SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE,
                nullptr);

            if (rc != SQLITE_OK)
            {
                // sqlite3_open_v2 can still hand back a non-null db on failure
                // (it's how the caller would normally read the detailed error),
                // but Kaarne surfaces the error directly instead, so close it here.
                const std::string message = db != nullptr ? sqlite3_errmsg(db) : sqlite3_errstr(rc);
                if (db != nullptr)
                {
                    sqlite3_close(db);
                }
                // Carry the real rc — see sqlite_error()'s own
                // comment for why this used to always be 0.
                return std::unexpected(Error{
                    .code = rc,
                    .message = "sqlite3_open_v2: " + message + " (sqlite rc " + std::to_string(rc) + ")",
                });
            }

            if (is_plain_file)
            {
                // An EXISTING database that is group/world accessible: warn loudly, never refuse.
                warn_if_secret_file_loose(path_from_utf8(path_owned), "database");
            }
            return std::make_unique<SqliteConnection>(db, is_plain_file);
        }

        [[nodiscard]] std::expected<std::unique_ptr<Connection>, Error> open_read_only(const std::string& path_owned)
        {
            sqlite3* db = nullptr;
            // A read-only connection to a WAL database still creates <db>-wal and <db>-shm when they
            // are absent (they exist whenever a writer has the file open). Absent means no writer is
            // live, so the file is self-contained: open it `immutable=1` (no locks, no sidecars) and
            // the open creates nothing at all. Present: a plain read-only open, which reuses them.
            std::error_code ec;
            const std::filesystem::path file = path_from_utf8(path_owned);
            const bool sidecars = std::filesystem::exists(path_from_utf8(path_owned + "-wal"), ec) ||
                std::filesystem::exists(path_from_utf8(path_owned + "-shm"), ec);
            int rc = SQLITE_OK;
            std::string generic = path_owned;
            std::replace(generic.begin(), generic.end(), '\\', '/');
            // A UNC path ("//server/share") would read as a URI authority; it takes the plain open.
            if (!sidecars && !generic.starts_with("//") && std::filesystem::is_regular_file(file, ec))
            {
                // The file: URI as SQLite parses it: '/' separators, '%', '?' and '#' escaped,
                // "file:///C:/..." for a drive-letter path, "file:<path>" for a rooted or relative one.
                const bool drive_letter = generic.size() >= 2 && generic[1] == ':';
                std::string escaped;
                for (const char c : generic)
                {
                    if (c == '%')
                    {
                        escaped += "%25";
                    }
                    else if (c == '?')
                    {
                        escaped += "%3F";
                    }
                    else if (c == '#')
                    {
                        escaped += "%23";
                    }
                    else
                    {
                        escaped += c;
                    }
                }
                const std::string uri = (drive_letter ? "file:///" : "file:") + escaped + "?immutable=1";
                rc = sqlite3_open_v2(uri.c_str(), &db, SQLITE_OPEN_READONLY | SQLITE_OPEN_URI, nullptr);
            }
            else
            {
                rc = sqlite3_open_v2(path_owned.c_str(), &db, SQLITE_OPEN_READONLY, nullptr);
            }
            if (rc != SQLITE_OK)
            {
                const std::string message = db != nullptr ? sqlite3_errmsg(db) : sqlite3_errstr(rc);
                if (db != nullptr)
                {
                    sqlite3_close(db);
                }
                return std::unexpected(Error{
                    .code = rc,
                    .message = "sqlite3_open_v2 (read-only): " + message + " (sqlite rc " + std::to_string(rc) + ")",
                });
            }
            const bool is_plain_file = !path_owned.empty() && path_owned != ":memory:" && !path_owned.starts_with("file:");
            return std::make_unique<SqliteConnection>(db, is_plain_file);
        }
        std::expected<std::unique_ptr<StatementImpl>, Error> prepare_native(sqlite3* db, std::string_view sql)
        {
            sqlite3_stmt* stmt = nullptr;
            const int rc = sqlite3_prepare_v2(
                db,
                sql.data(),
                static_cast<int>(sql.size()),
                &stmt,
                nullptr);

            if (rc != SQLITE_OK)
            {
                return std::unexpected(sqlite_error("sqlite3_prepare_v2", rc));
            }

            return std::make_unique<SqliteStatement>(stmt);
        }
    } // namespace

    bool is_busy(const Error& error)
    {
        return error.code == SQLITE_BUSY || error.code == SQLITE_LOCKED;
    }

    bool is_transient_write_failure(const Error& error)
    {
        static_assert(kErrorTransactionRolledBack == SQLITE_ABORT_ROLLBACK);
        if (error.code == kErrorTransactionRolledBack)
        {
            return true;
        }
        const int primary = error.code & 0xff;
        return primary == SQLITE_IOERR || primary == SQLITE_FULL || primary == SQLITE_NOMEM;
    }

    std::string_view SqliteDriver::name() const
    {
        return "sqlite";
    }

    Dialect SqliteDriver::dialect() const
    {
        return Dialect::Sqlite;
    }

    std::expected<std::unique_ptr<Connection>, Error> SqliteDriver::open(const ConnectionSpec& spec, ConnectionRole /*role*/)
    {
        // Writer and Reader open identically on SQLite: WAL lets any number
        // of connections read beside the one writer, and the WriteQueue (not
        // the open flags) is what keeps general writes on one connection.
        const std::string path_owned{spec.target}; // sqlite3_open_v2 needs a null-terminated C string
        return spec.read_only ? open_read_only(path_owned) : open_read_write(path_owned);
    }

    SqliteDriver& sqlite_driver()
    {
        static SqliteDriver driver;
        return driver;
    }

    namespace Sqlite
    {
        sqlite3* native_handle(const Connection& connection)
        {
            const auto* sqlite = dynamic_cast<const SqliteConnection*>(&connection);
            return sqlite != nullptr ? sqlite->native() : nullptr;
        }

        sqlite3* native_handle(const Database& db)
        {
            return native_handle(db.connection());
        }

        bool database_file_held_open(const std::filesystem::path& path)
        {
            sqlite3* db = nullptr;
            const std::string utf8_path = utf8_string(path);
            bool held = false;
            if (sqlite3_open_v2(utf8_path.c_str(), &db, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK)
            {
                // locking_mode alone takes nothing. The lock comes with the first statement that touches the file, and with
                // locking_mode=EXCLUSIVE a WAL database asks for it on the database file, where every open connection holds
                // a shared lock. No busy timeout: this answers now.
                sqlite3_exec(db, "PRAGMA locking_mode=EXCLUSIVE", nullptr, nullptr, nullptr);
                const int rc = sqlite3_exec(db, "BEGIN EXCLUSIVE; COMMIT", nullptr, nullptr, nullptr);
                held = rc == SQLITE_BUSY || rc == SQLITE_LOCKED;
            }
            if (db != nullptr)
            {
                sqlite3_close(db);
            }
            return held;
        }
    } // namespace Sqlite
} // namespace kaarne::Storage
