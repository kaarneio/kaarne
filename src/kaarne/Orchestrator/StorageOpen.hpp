// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The resolved
// storage.* config (RootsConfig.hpp) -> a driver from the registry
// (Storage/DriverRegistry.hpp) -> an open Database. sqlite is the default
// and needs no config at all; a backend this build has no driver for
// (postgres until its driver lands) is refused with the shared text,
// storage_backend_unavailable_message() -- "storage backend \"postgres\" is
// not available in this build" -- never a fork of it.
//
// Not wired into the daemon's own open (Server.cpp keeps its
// Database::create(path) for the writer): this is the seam the Postgres driver and the
// reader pool open through.

#include "kaarne/Error.hpp"
#include "kaarne/Orchestrator/RootsConfig.hpp"
#include "kaarne/Storage/Database.hpp"
#include "kaarne/Storage/DriverRegistry.hpp"

#include <expected>
#include <string>

namespace kaarne::Orchestrator
{
    // The backend-neutral StorageConfig for `resolved`: backend = its label;
    // sqlite: target = `database_path` (the file the daemon opens); a server
    // backend: target = the DSN (never a password -- set_storage refuses one),
    // schema = storage.schema. pool_readers = storage.pool.readers.
    [[nodiscard]] Storage::StorageConfig storage_config_for(const StorageResolution& resolved, const std::string& database_path);

    // True when this build has a driver for `backend` (the registry knows its label).
    [[nodiscard]] bool storage_backend_available(StorageBackend backend);

    // Opens `resolved` through the registry. A backend without a driver ->
    // Error{1, storage_backend_unavailable_message(backend)}.
    [[nodiscard]] std::expected<Storage::Database, Error> open_configured_storage(const StorageResolution& resolved,
                                                                                const std::string& database_path,
                                                                                Storage::ConnectionRole role);
} // namespace kaarne::Orchestrator
