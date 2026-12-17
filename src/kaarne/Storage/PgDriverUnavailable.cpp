// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/PgDriver.hpp"

#include "kaarne/Storage/PgError.hpp"

#include <memory>
#include <string>
#include <utility>

// The "postgres" driver of a build
// configured WITHOUT the libpq headers (KAARNE_PG_ROOT unset, or the headers missing under it --
// Cmake/Deps/Postgres.cmake). CMake compiles exactly one of PgDriver.cpp / this file; there is no
// #ifdef. Every open is refused by name -- never a silent fallback, never a pass -- so a run that asks
// for postgres on such a build fails loudly at its first database.

namespace kaarne::Storage
{
    namespace
    {
        constexpr const char* kUnavailable =
            "the postgres storage driver is not available in this build (configured without the libpq headers: "
            "KAARNE_PG_ROOT unset, or no include/libpq-fe.h + include/server/catalog/pg_type_d.h under it)";

        class UnavailablePgDriver final : public Driver
        {
        public:
            std::string_view name() const override
            {
                return "postgres";
            }

            Dialect dialect() const override
            {
                return Dialect::Postgres;
            }

            std::expected<std::unique_ptr<Connection>, Error> open(const ConnectionSpec&, ConnectionRole) override
            {
                return std::unexpected(Error{.code = Pg::kCodeCantOpen, .message = kUnavailable});
            }
        };
    } // namespace

    bool postgres_driver_built()
    {
        return false;
    }

    std::shared_ptr<Driver> make_postgres_driver(std::filesystem::path)
    {
        return std::make_shared<UnavailablePgDriver>();
    }

    std::expected<std::string, Error> postgres_client_library(const std::filesystem::path&)
    {
        return std::unexpected(Error{.code = Pg::kCodeCantOpen, .message = kUnavailable});
    }
} // namespace kaarne::Storage
