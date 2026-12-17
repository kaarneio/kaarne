// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/Database.hpp"

#include "kaarne/Storage/SqliteDriver.hpp" // sqlite_driver(): create/open_read_only open through it
#include "kaarne/Storage/SqlTokens.hpp"

#include <chrono>
#include <string>
#include <utility>

namespace kaarne::Storage
{
    namespace
    {
        // A moved-from Database has no Connection. The raw-pointer era passed
        // a null sqlite3* to sqlite3_exec (SQLITE_MISUSE); this keeps the call
        // a clean error instead of a null dereference.
        [[nodiscard]] Error no_connection(std::string_view what)
        {
            return Error{.code = 0, .message = std::string(what) + ": Database has no connection (moved-from)"};
        }
    } // namespace

    std::string_view dialect_name(Dialect dialect)
    {
        switch (dialect)
        {
        case Dialect::Sqlite:
            return "sqlite";
        case Dialect::Postgres:
            return "postgres";
        }
        return "unknown";
    }

    std::expected<Database, Error> Database::create(std::string_view path)
    {
        auto connection = sqlite_driver().open(ConnectionSpec{.target = std::string(path)}, ConnectionRole::Writer);
        if (!connection)
        {
            return std::unexpected(connection.error());
        }
        return Database(std::move(*connection));
    }

    std::expected<Database, Error> Database::open_read_only(std::string_view path)
    {
        auto connection = sqlite_driver().open(ConnectionSpec{.target = std::string(path), .read_only = true}, ConnectionRole::Reader);
        if (!connection)
        {
            return std::unexpected(connection.error());
        }
        return Database(std::move(*connection));
    }

    Database Database::from_connection(std::unique_ptr<Connection> connection)
    {
        return Database(std::move(connection));
    }

    Database::Database(std::unique_ptr<Connection> connection) : conn_(std::move(connection))
    {
    }

    Database::~Database() = default;

    Database::Database(Database&& other) noexcept = default;

    Database& Database::operator=(Database&& other) noexcept = default;

    void Database::close_now()
    {
        if (conn_ != nullptr)
        {
            conn_->close_now();
        }
    }

    std::expected<void, Error> Database::execute(std::string_view sql)
    {
        if (conn_ == nullptr)
        {
            return std::unexpected(no_connection("Database::execute"));
        }
        // Same token expansion as Statement::create (SqlTokens.hpp).
        return sql.find('{') == std::string_view::npos ? conn_->execute(sql) : conn_->execute(expand_sql_tokens(conn_->dialect(), sql));
    }

    Dialect Database::dialect() const
    {
        return conn_ != nullptr ? conn_->dialect() : Dialect::Sqlite;
    }

    DriverFeatures Database::features() const
    {
        return conn_ != nullptr ? conn_->features() : DriverFeatures{};
    }

    int Database::changes() const
    {
        return conn_ != nullptr ? conn_->changes() : 0;
    }

    bool Database::in_transaction() const
    {
        return conn_ != nullptr && conn_->in_transaction();
    }

    const void* Database::id() const
    {
        return conn_ != nullptr ? conn_->id() : nullptr;
    }

    std::expected<void, Error> Database::set_busy_timeout(int milliseconds)
    {
        if (conn_ == nullptr)
        {
            return std::unexpected(no_connection("Database::set_busy_timeout"));
        }
        return conn_->set_busy_timeout(milliseconds);
    }

    std::expected<void, Error> Database::apply_session_settings()
    {
        if (conn_ == nullptr)
        {
            return std::unexpected(no_connection("Database::apply_session_settings"));
        }
        return conn_->apply_session_settings();
    }

    std::expected<bool, Error> Database::table_exists(std::string_view table) const
    {
        if (conn_ == nullptr)
        {
            return std::unexpected(no_connection("Database::table_exists"));
        }
        return conn_->table_exists(table);
    }

    std::expected<bool, Error> Database::column_exists(std::string_view table, std::string_view column) const
    {
        if (conn_ == nullptr)
        {
            return std::unexpected(no_connection("Database::column_exists"));
        }
        return conn_->column_exists(table, column);
    }

    std::expected<Transaction, Error> Transaction::begin(Database& db, CallSiteLabel label)
    {
        // Captured before "BEGIN IMMEDIATE" runs, not after it returns:
        // BEGIN IMMEDIATE can itself block internally (SQLite's own
        // busy_timeout) before acquiring the write lock — starting the
        // clock here means a caller stuck in THAT wait, not just the time
        // after the lock is actually held, is what commit()'s own
        // sqlite-write-hold line reports ("closer to
        // max_attempts * 5000ms" is exactly this kind of pre-lock wait).
        const auto started_at = std::chrono::steady_clock::now();
        if (auto r = db.connection().begin(TxMode::Immediate); !r)
        {
            return std::unexpected(r.error());
        }
        return Transaction(db, label.value(), started_at);
    }

    Transaction::Transaction(Database& db, std::string label, std::chrono::steady_clock::time_point started_at)
        : db_(&db), label_(std::move(label)), started_at_(started_at)
    {
    }

    Transaction::~Transaction()
    {
        if (db_ != nullptr)
        {
            (void)db_->connection().rollback();
        }
    }

    Transaction::Transaction(Transaction&& other) noexcept
        : db_(std::exchange(other.db_, nullptr)), label_(std::move(other.label_)), started_at_(other.started_at_)
    {
    }

    Transaction& Transaction::operator=(Transaction&& other) noexcept
    {
        if (this != &other)
        {
            if (db_ != nullptr)
            {
                (void)db_->connection().rollback();
            }
            db_ = std::exchange(other.db_, nullptr);
            label_ = std::move(other.label_);
            started_at_ = other.started_at_;
        }
        return *this;
    }

    std::expected<void, Error> Transaction::commit()
    {
        if (db_ == nullptr)
        {
            return std::unexpected(Error{.code = 0, .message = "Transaction::commit: already committed, rolled back, or moved-from"});
        }
        // db_ must stay set while
        // COMMIT is in flight. If COMMIT itself fails (e.g. SQLITE_BUSY from
        // a conflicting reader holding a shared lock at commit time), the
        // transaction is still open and the destructor's ROLLBACK is the
        // only thing that can clean it up — clearing db_ beforehand (the old
        // behavior) left the Transaction unable to ROLLBACK exactly when it
        // needed to. Only clear db_ once COMMIT has actually succeeded.
        if (auto r = db_->connection().commit(); !r)
        {
            return std::unexpected(r.error());
        }

        // The begin->commit half of "name the
        // lock holders" — measurement only, threshold-gated, never on the
        // success/failure path above (a failed COMMIT already returned).
        const auto held_ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started_at_).count();
        db_ = nullptr;
        if (held_ms >= lock_trace_threshold_ms())
        {
            append_lock_trace_log(
                "sqlite-write-hold pid=" + std::to_string(current_process_id()) + " transport=" + current_transport()
                + " label=\"" + label_ + "\" heldMs=" + std::to_string(held_ms));
        }
        return {};
    }
} // namespace kaarne::Storage
