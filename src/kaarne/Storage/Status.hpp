// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The read-only "status snapshot" the /api/status route
// serves — one helper, not eight ad-hoc queries sprinkled through a route
// handler (the handoff doc's own wording). Storage stays JSON-free per the
// include policy; ApiRoutes.cpp does the JSON shaping.

#include "kaarne/Error.hpp"
#include "kaarne/Storage/Database.hpp"

#include "kaarne/Storage/Driver.hpp"

#include <cstdint>
#include <expected>
#include <optional>
#include <string>

namespace kaarne::Storage
{
    struct DatabaseStatus
    {
        // BACKEND-DISCRIMINATED. `backend` says which engine answered and exactly one of
        // `sqlite` / `postgres` is engaged, matching it -- the reader knows which fields exist;
        // nothing is filled in for an engine that has no such concept. The engine facts come
        // from Connection::storage_facts() (the engine SQL lives in the driver).
        Dialect backend = Dialect::Sqlite;
        // SQLite: page_count * page_size -- the database's own accounting, which also answers
        // correctly for ":memory:" (where no file exists to stat). Postgres: Kaarne's own schema
        // footprint (sum of pg_total_relation_size; the whole database is
        // postgres->database_size_bytes). Never a guess: a probe that cannot produce it is the
        // call's error.
        std::int64_t size_bytes{};
        std::optional<std::string> server_version; // the engine's version text
        double latency_ms{};                       // one trivial round trip (SELECT 1), this call
        std::optional<SqliteStatus> sqlite;        // PRAGMA page_count/page_size/freelist_count/journal_mode
        std::optional<PostgresStatus> postgres;    // server identity, durability posture, activity

        // Schema.cpp's own kaarne_meta.schema_version ledger (via
        // Storage::schema_version) vs. kSchemaVersion — pending should
        // always be false on a database ensure_schema just opened, but
        // /api/status reads the honest answer rather than asserting it.
        int schema_version{};
        bool migrations_pending{};

        // The eight tables web/mock/status.json's rowCounts names, fixed
        // fields rather than a table-name-to-count map — a fixed struct
        // can't be coaxed into COUNT(*)ing an attacker-supplied table name,
        // and the mock's key set IS the wire contract anyway.
        std::int64_t file_count{};
        std::int64_t blob_count{};
        std::int64_t symbol_current_count{};
        std::int64_t edge_current_count{};
        std::int64_t memory_count{};
        std::int64_t workspace_count{};
        std::int64_t principal_count{};
        std::int64_t repo_count{};
    };

    [[nodiscard]] std::expected<DatabaseStatus, Error> database_status(Database& db);
} // namespace kaarne::Storage
