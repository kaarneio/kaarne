// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// Drivers by name.
// `storage.backend` in config.json names a driver; the registry maps that
// name to the Driver that opens it. "sqlite" is always registered (the
// zero-config default); a backend this build has no driver for is simply
// not registered -- the caller that resolved the name (Orchestrator/
// StorageOpen.cpp) turns that into its own refusal text, "storage backend
// \"<name>\" is not available in this build".
//
// StorageConfig is the backend-neutral shape a driver is opened from; the
// Orchestrator glue builds it from the resolved storage.* keys (RootsConfig).

#include "kaarne/Error.hpp"
#include "kaarne/Storage/Database.hpp"
#include "kaarne/Storage/Driver.hpp"

#include <expected>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace kaarne::Storage
{
    inline constexpr int kStorageNotRegistered = 2; // Error.code: no driver registered under the requested name

    struct StorageConfig
    {
        std::string backend = "sqlite"; // the registry name (storage.backend)
        std::string target;             // sqlite: the database path (or ":memory:"); a server backend: its DSN (never a password)
        std::string schema;             // a server backend's schema (storage.schema); unused by sqlite
        int pool_readers = 4;           // storage.pool.readers: reader connections for ReaderPool
    };

    inline constexpr std::string_view kRedactedStorageTarget = "<redacted>";

    // The form of `config.target` that may reach a log line. sqlite: the target
    // verbatim (a file path / ":memory:", no credentials). Any other backend: a
    // DSN, never logged as-is -- a "scheme://...@host:port/db?..." DSN is reduced
    // to "scheme://host:port/db" (user-info and query dropped), and anything not
    // of that shape (key=value strings, odd hosts) fails closed to "<redacted>".
    [[nodiscard]] std::string storage_target_for_log(const StorageConfig& config);

    class DriverRegistry
    {
    public:
        // The process-wide registry, with the SQLite driver registered as "sqlite".
        [[nodiscard]] static DriverRegistry& instance();

        // Registers `driver` under driver->name(). Refused (false) when the name is
        // taken -- a backend is never silently replaced.
        bool add(std::shared_ptr<Driver> driver);

        // Removes the driver registered under `name` ("sqlite" cannot be removed).
        bool remove(std::string_view name);

        // The driver for `name`, or nullptr when none is registered.
        [[nodiscard]] std::shared_ptr<Driver> find(std::string_view name) const;

        // Registered names, sorted.
        [[nodiscard]] std::vector<std::string> names() const;

    private:
        DriverRegistry();

        mutable std::mutex mutex_; // guards drivers_ only; a driver is never called under it
        std::vector<std::shared_ptr<Driver>> drivers_;
    };

    // Opens `config` through the registry: the driver named config.backend opens
    // ConnectionSpec{config.target} in `role`. An unregistered backend is an Error
    // with code kStorageNotRegistered (the message names it; callers that own the
    // user-facing wording replace it, see Orchestrator/StorageOpen.hpp).
    [[nodiscard]] std::expected<Database, Error> open_storage(const StorageConfig& config, ConnectionRole role);
} // namespace kaarne::Storage
