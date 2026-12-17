// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/DriverRegistry.hpp"

#include "kaarne/Storage/SqliteDriver.hpp"

#include <algorithm>
#include <utility>

namespace kaarne::Storage
{
    namespace
    {
        // The registry holds shared_ptrs; the SQLite driver is a process-wide
        // static (sqlite_driver()), so its entry must never delete it.
        [[nodiscard]] std::shared_ptr<Driver> borrowed_sqlite_driver()
        {
            return std::shared_ptr<Driver>(&sqlite_driver(), [](Driver*) {});
        }
    } // namespace

    DriverRegistry::DriverRegistry()
    {
        drivers_.push_back(borrowed_sqlite_driver());
        // No "postgres" entry here. Registering a driver
        // is what turns a configured storage.backend=postgres on for
        // production (StorageOpen's storage_backend_available). PgDriver.hpp's
        // make_postgres_driver (runtime libpq) is added by
        // the caller that owns that decision: the recorded per-job backend/root
        // seam for tests, and production enablement behind its own ruling.
    }

    DriverRegistry& DriverRegistry::instance()
    {
        static DriverRegistry registry;
        return registry;
    }

    bool DriverRegistry::add(std::shared_ptr<Driver> driver)
    {
        if (driver == nullptr || driver->name().empty())
        {
            return false;
        }
        const std::lock_guard lock(mutex_);
        const bool taken = std::any_of(drivers_.begin(), drivers_.end(), [&](const auto& d) { return d->name() == driver->name(); });
        if (taken)
        {
            return false;
        }
        drivers_.push_back(std::move(driver));
        return true;
    }

    bool DriverRegistry::remove(std::string_view name)
    {
        if (name == sqlite_driver().name())
        {
            return false;
        }
        const std::lock_guard lock(mutex_);
        const auto it = std::find_if(drivers_.begin(), drivers_.end(), [&](const auto& d) { return d->name() == name; });
        if (it == drivers_.end())
        {
            return false;
        }
        drivers_.erase(it);
        return true;
    }

    std::shared_ptr<Driver> DriverRegistry::find(std::string_view name) const
    {
        const std::lock_guard lock(mutex_);
        const auto it = std::find_if(drivers_.begin(), drivers_.end(), [&](const auto& d) { return d->name() == name; });
        return it == drivers_.end() ? nullptr : *it;
    }

    std::vector<std::string> DriverRegistry::names() const
    {
        std::vector<std::string> out;
        {
            const std::lock_guard lock(mutex_);
            for (const auto& driver : drivers_)
            {
                out.emplace_back(driver->name());
            }
        }
        std::sort(out.begin(), out.end());
        return out;
    }

    namespace
    {
        bool all_of_chars(std::string_view text, std::string_view allowed)
        {
            return std::all_of(text.begin(), text.end(), [&](char c) { return allowed.find(c) != std::string_view::npos; });
        }
    } // namespace

    std::string storage_target_for_log(const StorageConfig& config)
    {
        if (config.backend == "sqlite")
        {
            return config.target;
        }
        const std::string redacted(kRedactedStorageTarget);
        const std::string_view target = config.target;
        const auto scheme_end = target.find("://");
        if (scheme_end == std::string_view::npos || scheme_end == 0)
        {
            return redacted;
        }
        const std::string_view scheme = target.substr(0, scheme_end);
        if (!all_of_chars(scheme, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789+.-"))
        {
            return redacted;
        }
        const std::string_view rest = target.substr(scheme_end + 3);
        // Split the authority from the path/query/fragment FIRST: it ends at the first '/', '?'
        // or '#'. User-info ('@') is looked for only inside it, at the LAST '@' (a password may
        // hold '@'). An '@' after the authority is either a query/fragment value or a password
        // with an unescaped '/', '?' or '#' -- ambiguous, so fail closed rather than guess.
        const auto authority_end = rest.find_first_of("/?#");
        const std::string_view authority = rest.substr(0, authority_end);
        if (authority_end != std::string_view::npos && rest.find('@', authority_end) != std::string_view::npos)
        {
            return redacted;
        }
        std::string_view host_port = authority;
        if (const auto at = authority.rfind('@'); at != std::string_view::npos)
        {
            host_port = authority.substr(at + 1);
        }
        // host_port must be exactly "name[:port]", "ipv4[:port]" or "[ipv6][:port]".
        const auto digits = [](std::string_view s) { return !s.empty() && all_of_chars(s, "0123456789"); };
        if (host_port.empty())
        {
            return redacted;
        }
        if (host_port.front() == '[')
        {
            const auto close = host_port.find(']');
            if (close == std::string_view::npos || close == 1
                || !all_of_chars(host_port.substr(1, close - 1), "0123456789abcdefABCDEF:."))
            {
                return redacted;
            }
            const std::string_view tail = host_port.substr(close + 1);
            if (!tail.empty() && !(tail.front() == ':' && digits(tail.substr(1))))
            {
                return redacted;
            }
        }
        else
        {
            const auto colon = host_port.find(':');
            const std::string_view name = host_port.substr(0, colon);
            if (name.empty() || !all_of_chars(name, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-_")
                || (colon != std::string_view::npos && !digits(host_port.substr(colon + 1))))
            {
                return redacted;
            }
        }
        std::string out = std::string(scheme) + "://" + std::string(host_port);
        if (authority_end != std::string_view::npos && rest[authority_end] == '/')
        {
            const std::string_view after = rest.substr(authority_end + 1);
            const std::string_view db = after.substr(0, after.find_first_of("/?#"));
            if (!db.empty() && all_of_chars(db, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-"))
            {
                out += "/" + std::string(db);
            }
        }
        return out;
    }

    std::expected<Database, Error> open_storage(const StorageConfig& config, ConnectionRole role)
    {
        // Looked up under the registry lock, opened outside it: a driver's open
        // (file I/O, a network connect) never runs while the registry is locked.
        const auto driver = DriverRegistry::instance().find(config.backend);
        if (driver == nullptr)
        {
            return std::unexpected(Error{.code = kStorageNotRegistered,
                                         .message = "no storage driver registered as \"" + config.backend + "\""});
        }
        auto connection = driver->open(ConnectionSpec{.target = config.target, .schema = config.schema}, role);
        if (!connection)
        {
            return std::unexpected(connection.error());
        }
        return Database::from_connection(std::move(*connection));
    }
} // namespace kaarne::Storage
