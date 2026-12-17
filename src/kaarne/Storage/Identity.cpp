// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/Identity.hpp"

#include "kaarne/Storage/Statement.hpp"

#include <cctype>
#include <string>

namespace kaarne::Storage
{
    namespace
    {
        [[nodiscard]] bool plain_identifier(std::string_view name)
        {
            if (name.empty() || std::isdigit(static_cast<unsigned char>(name.front())) != 0)
            {
                return false;
            }
            for (const char c : name)
            {
                if (std::isalnum(static_cast<unsigned char>(c)) == 0 && c != '_')
                {
                    return false;
                }
            }
            return true;
        }
    } // namespace

    std::expected<void, Error> reseed_identity(Database& db, std::string_view table, std::string_view column)
    {
        if (!plain_identifier(table) || !plain_identifier(column))
        {
            return std::unexpected(Error{.code = 0,
                                         .message = "reseed_identity: \"" + std::string(table) + "\".\"" + std::string(column) +
                                                    "\" is not a plain identifier pair"});
        }
        if (db.dialect() != Dialect::Postgres)
        {
            return {}; // SQLite's rowid is already max + 1: nothing to run
        }
        const std::string t(table);
        const std::string c(column);
        const std::string sequence = "pg_get_serial_sequence('" + t + "', '" + c + "')";
        {
            // First: does the column have a sequence at all? (Asked on its own: in one statement with the
            // setval, Postgres type-checks MAX(<column>) first and a non-integer column fails as 42804.)
            auto probe = Statement::create(db, "SELECT " + sequence);
            if (!probe)
            {
                return std::unexpected(probe.error());
            }
            auto row = probe->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row || probe->column_is_null(0))
            {
                return std::unexpected(Error{.code = 0, .message = "reseed_identity: " + t + "." + c + " has no identity sequence"});
            }
        }
        auto stmt = Statement::create(db, "SELECT setval(" + sequence + ", COALESCE((SELECT MAX(" + c + ") FROM " + t + "), 0) + 1, false)");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto row = stmt->step(); !row)
        {
            return std::unexpected(row.error());
        }
        return {};
    }
} // namespace kaarne::Storage
