// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/PrincipalEndpointGrantStore.hpp"

#include "kaarne/Storage/Statement.hpp"

namespace kaarne::Storage
{
    namespace
    {
        [[nodiscard]] std::expected<bool, Error> endpoint_exists(Database& db, std::string_view endpoint_id)
        {
            auto stmt = Statement::create(db, "SELECT 1 FROM endpoint WHERE endpoint_id = ?");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, endpoint_id); !r)
            {
                return std::unexpected(r.error());
            }
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            return *row;
        }

        [[nodiscard]] PrincipalEndpointGrantRow read_grant_row(Statement& stmt)
        {
            PrincipalEndpointGrantRow row;
            row.principal_id = stmt.column_int64(0);
            row.endpoint_id = stmt.column_text(1);
            row.allowed_models_json = stmt.column_text(2);
            if (!stmt.column_is_null(3))
            {
                row.author_id = stmt.column_int64(3);
            }
            row.updated_at = stmt.column_text(4);
            return row;
        }

        constexpr std::string_view kGrantColumns = "principal_id, endpoint_id, allowed_models, author_id, COALESCE(updated_at, '')";
    } // namespace

    std::expected<void, Error> set_principal_endpoint_grant(
        Database& db, const PrincipalEndpointGrantDraft& draft, const PrincipalEndpointGrantProvenance& provenance)
    {
        if (draft.allowed_models_json.empty())
        {
            return std::unexpected(Error{
                .code = 0,
                .message = "set_principal_endpoint_grant: allowed_models_json must not be empty — delete the grant instead of setting an empty one"});
        }
        auto exists = endpoint_exists(db, draft.endpoint_id);
        if (!exists)
        {
            return std::unexpected(exists.error());
        }
        if (!*exists)
        {
            return std::unexpected(
                Error{.code = 0, .message = "set_principal_endpoint_grant: no endpoint \"" + draft.endpoint_id + "\""});
        }

        auto upsert = Statement::create(
            db,
            "INSERT INTO principal_endpoint_grant (principal_id, endpoint_id, allowed_models, author_id, updated_at) "
            "VALUES (?, ?, ?, ?, {NOW}) "
            "ON CONFLICT(principal_id, endpoint_id) DO UPDATE SET allowed_models = excluded.allowed_models, "
            "author_id = excluded.author_id, updated_at = excluded.updated_at");
        if (!upsert)
        {
            return std::unexpected(upsert.error());
        }
        if (auto r = upsert->bind(1, draft.principal_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = upsert->bind(2, draft.endpoint_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = upsert->bind(3, draft.allowed_models_json); !r)
        {
            return std::unexpected(r.error());
        }
        if (provenance.author_id)
        {
            if (auto r = upsert->bind(4, *provenance.author_id); !r)
            {
                return std::unexpected(r.error());
            }
        }
        else
        {
            if (auto r = upsert->bind_null(4); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (auto r = upsert->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return {};
    }

    std::expected<std::optional<PrincipalEndpointGrantRow>, Error> find_principal_endpoint_grant(
        Database& db, std::int64_t principal_id, std::string_view endpoint_id)
    {
        const std::string sql =
            "SELECT " + std::string(kGrantColumns) + " FROM principal_endpoint_grant WHERE principal_id = ? AND endpoint_id = ?";
        auto stmt = Statement::create(db, sql);
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, principal_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(2, endpoint_id); !r)
        {
            return std::unexpected(r.error());
        }
        auto row = stmt->step();
        if (!row)
        {
            return std::unexpected(row.error());
        }
        if (!*row)
        {
            return std::optional<PrincipalEndpointGrantRow>{std::nullopt};
        }
        return read_grant_row(*stmt);
    }

    std::expected<std::vector<PrincipalEndpointGrantRow>, Error> list_grants_for_endpoint(Database& db, std::string_view endpoint_id)
    {
        const std::string sql =
            "SELECT " + std::string(kGrantColumns) + " FROM principal_endpoint_grant WHERE endpoint_id = ? ORDER BY principal_id";
        auto stmt = Statement::create(db, sql);
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, endpoint_id); !r)
        {
            return std::unexpected(r.error());
        }
        std::vector<PrincipalEndpointGrantRow> out;
        while (true)
        {
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                break;
            }
            out.push_back(read_grant_row(*stmt));
        }
        return out;
    }

    std::expected<bool, Error> delete_principal_endpoint_grant(Database& db, std::int64_t principal_id, std::string_view endpoint_id)
    {
        auto stmt = Statement::create(db, "SELECT 1 FROM principal_endpoint_grant WHERE principal_id = ? AND endpoint_id = ?");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, principal_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(2, endpoint_id); !r)
        {
            return std::unexpected(r.error());
        }
        auto found = stmt->step();
        if (!found)
        {
            return std::unexpected(found.error());
        }
        if (!*found)
        {
            return false;
        }

        auto del = Statement::create(db, "DELETE FROM principal_endpoint_grant WHERE principal_id = ? AND endpoint_id = ?");
        if (!del)
        {
            return std::unexpected(del.error());
        }
        if (auto r = del->bind(1, principal_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = del->bind(2, endpoint_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = del->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return true;
    }
} // namespace kaarne::Storage
