// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The `storage` and `database` objects GET /api/status serves, built from a Storage::DatabaseStatus.
// Pure and DB-free so the exact key sets can be pinned from hand-built structs on any backend.
//
//   storage  = { backend: "sqlite"|"postgres", engineVersion: string|null, latencyMs: number,
//                target: string|null  -- a server backend AND an admin caller only; absent otherwise }
//   database = SQLite:   exactly { path, sizeBytes, pageCount, journalMode } (the legacy four, unchanged)
//              Postgres: { sizeBytes, schema, serverVersionNum, blockSize, databaseSizeBytes, walLevel,
//                          synchronousCommit, inRecovery, maxConnections, numBackends, cacheHitRatio,
//                          xactCommit, xactRollback, deadlocks, statsReset } -- no path/pageCount/journalMode.
//
// Absent = this backend has no such concept (or it is not shown to this caller); null = the backend
// has it but it could not be read. Never 0, "" or a guess as a stand-in.

#include "kaarne/Storage/Status.hpp"

#include "kaarne/ProjectRoot.hpp"

#include <nlohmann/json.hpp>

#include <optional>
#include <string>

namespace kaarne::Mcp
{
    // `target` is the credential-free display form of a server backend's target
    // (Storage::storage_target_for_log); it is emitted only when the backend is not SQLite and
    // `is_admin` (a SQLite target IS database.path). An empty/missing target for an admin on a
    // server backend is null: the concept exists, this daemon has nothing to show.
    [[nodiscard]] nlohmann::json status_storage_json(const Storage::DatabaseStatus& status,
                                                     const std::optional<std::string>& target, bool is_admin);

    // `database_path` is the path db() was opened at (Server::database_path_); read for SQLite only.
    [[nodiscard]] nlohmann::json status_database_json(const Storage::DatabaseStatus& status, const std::string& database_path);

    // {path, source}: the directory the daemon's data lives in. SQLite: the directory of `database_path` (the file
    // db() actually opened, absolute), `source` from `resolved` when that agrees, else "override". A server backend
    // has no database file: `resolved` (where its provider keys are), for an admin only, else null.
    [[nodiscard]] nlohmann::json status_data_root_json(const Storage::DatabaseStatus& status, const std::string& database_path,
                                                       const DataRootResolution& resolved, bool is_admin);
} // namespace kaarne::Mcp
