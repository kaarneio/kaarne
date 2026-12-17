// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/Status.hpp"

#include "kaarne/Storage/Schema.hpp"
#include "kaarne/Storage/Statement.hpp"

#include <chrono>

namespace kaarne::Storage
{
    namespace
    {
        [[nodiscard]] std::expected<std::int64_t, Error> single_int64(Database& db, std::string_view sql)
        {
            auto stmt = Statement::create(db, sql);
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                return std::unexpected(Error{.code = 0, .message = "database_status: query returned no row: " + std::string(sql)});
            }
            return stmt->column_int64(0);
        }
    } // namespace

    std::expected<DatabaseStatus, Error> database_status(Database& db)
    {
        DatabaseStatus status;

        // Fixed literals throughout — nothing here interpolates caller
        // input into SQL (see the header's own note on why row counts are
        // fixed fields, not a generic count-any-table helper).
        struct CountTarget
        {
            std::string_view sql;
            std::int64_t* destination;
        };
        const CountTarget counts[] = {
            {"SELECT COUNT(*) FROM file", &status.file_count},
            {"SELECT COUNT(*) FROM blob", &status.blob_count},
            {"SELECT COUNT(*) FROM symbol_current", &status.symbol_current_count},
            {"SELECT COUNT(*) FROM edge_current", &status.edge_current_count},
            {"SELECT COUNT(*) FROM memory", &status.memory_count},
            {"SELECT COUNT(*) FROM workspace", &status.workspace_count},
            {"SELECT COUNT(*) FROM principal", &status.principal_count},
            {"SELECT COUNT(*) FROM repo", &status.repo_count},
        };
        for (const auto& target : counts)
        {
            auto count = single_int64(db, target.sql);
            if (!count)
            {
                return std::unexpected(count.error());
            }
            *target.destination = *count;
        }

        // The engine's own facts, from the driver -- the
        // PRAGMAs this function used to run are SqliteDriver's now; Postgres answers with native
        // catalog probes (PgDriver). No engine SQL here.
        auto facts = db.connection().storage_facts();
        if (!facts)
        {
            return std::unexpected(facts.error());
        }
        status.backend = db.dialect();
        status.size_bytes = facts->size_bytes;
        status.server_version = std::move(facts->server_version);
        status.sqlite = std::move(facts->sqlite);
        status.postgres = std::move(facts->postgres);
        if (status.sqlite.has_value() == status.postgres.has_value() ||
            status.sqlite.has_value() != (status.backend == Dialect::Sqlite))
        {
            return std::unexpected(Error{.code = 0,
                                         .message = "database_status: the storage driver's facts do not match its dialect (" +
                                                    std::string(dialect_name(status.backend)) + ")"});
        }

        // One trivial round trip, timed: on a server backend this is the network + server
        // latency an operator wants to see; on SQLite it is sub-millisecond.
        const auto round_trip_start = std::chrono::steady_clock::now();
        auto one = single_int64(db, "SELECT 1");
        if (!one)
        {
            return std::unexpected(one.error());
        }
        status.latency_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - round_trip_start).count();

        // Kaarne's own version ledger (kaarne_meta.schema_version, via the
        // existing Schema.cpp accessor) — NOT PRAGMA user_version, which
        // this codebase has never written and always reads 0.
        auto version = schema_version(db);
        if (!version)
        {
            return std::unexpected(version.error());
        }
        status.schema_version = *version;
        status.migrations_pending = status.schema_version < kSchemaVersion;

        return status;
    }
} // namespace kaarne::Storage
