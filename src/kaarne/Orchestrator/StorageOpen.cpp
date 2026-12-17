// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Orchestrator/StorageOpen.hpp"

namespace kaarne::Orchestrator
{
    Storage::StorageConfig storage_config_for(const StorageResolution& resolved, const std::string& database_path)
    {
        Storage::StorageConfig config;
        config.backend = storage_backend_label(resolved.backend);
        config.target = resolved.backend == StorageBackend::Sqlite ? database_path : resolved.dsn.value_or("");
        config.schema = resolved.backend == StorageBackend::Sqlite ? std::string{} : resolved.schema;
        config.pool_readers = resolved.pool_readers;
        return config;
    }

    bool storage_backend_available(StorageBackend backend)
    {
        return Storage::DriverRegistry::instance().find(storage_backend_label(backend)) != nullptr;
    }

    std::expected<Storage::Database, Error> open_configured_storage(const StorageResolution& resolved,
                                                                   const std::string& database_path,
                                                                   Storage::ConnectionRole role)
    {
        if (!storage_backend_available(resolved.backend))
        {
            return std::unexpected(Error{.code = 1, .message = storage_backend_unavailable_message(resolved.backend)});
        }
        return Storage::open_storage(storage_config_for(resolved, database_path), role);
    }
} // namespace kaarne::Orchestrator
