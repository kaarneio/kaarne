// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/CredentialAssignmentStore.hpp"

#include "kaarne/Storage/Statement.hpp"

namespace kaarne::Storage
{
    std::expected<std::optional<std::string>, Error> resolve_or_assign_pool_credential(
        Database& db, std::int64_t principal_id, std::string_view endpoint_id)
    {
        // Atomic lazy-assign: picks the least-loaded pooled, server_held
        // credential on this endpoint and inserts it as the standing
        // assignment, but only if one doesn't already exist (the PK's own
        // ON CONFLICT DO NOTHING) — no separate SELECT-then-INSERT race
        // window under SQLite's single-writer model. Ties on assignment
        // count break on credential_id for a deterministic, testable pick.
        auto assign = Statement::create(
            db,
            "INSERT INTO credential_assignment (principal_id, endpoint_id, credential_id, assigned_at) "
            "SELECT ?, ?, c.credential_id, {NOW} FROM credential c "
            "WHERE c.endpoint_id = ? AND c.storage_kind = 'server_held' "
            "AND c.credential_pool_id IS NOT NULL AND c.credential_pool_id != '' "
            "ORDER BY (SELECT COUNT(*) FROM credential_assignment ca WHERE ca.credential_id = c.credential_id) ASC, "
            "c.credential_id ASC "
            "LIMIT 1 "
            "ON CONFLICT(principal_id, endpoint_id) DO NOTHING");
        if (!assign)
        {
            return std::unexpected(assign.error());
        }
        if (auto r = assign->bind(1, principal_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = assign->bind(2, endpoint_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = assign->bind(3, endpoint_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = assign->step(); !r)
        {
            return std::unexpected(r.error());
        }

        auto lookup = Statement::create(
            db, "SELECT credential_id FROM credential_assignment WHERE principal_id = ? AND endpoint_id = ?");
        if (!lookup)
        {
            return std::unexpected(lookup.error());
        }
        if (auto r = lookup->bind(1, principal_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = lookup->bind(2, endpoint_id); !r)
        {
            return std::unexpected(r.error());
        }
        auto row = lookup->step();
        if (!row)
        {
            return std::unexpected(row.error());
        }
        if (!*row)
        {
            // Neither a pre-existing assignment nor a pool member to
            // assign from — this endpoint simply has no credential pool.
            return std::optional<std::string>{std::nullopt};
        }
        return lookup->column_text(0);
    }

    std::expected<std::vector<CredentialAssignmentRow>, Error> list_assignments_for_endpoint(
        Database& db, std::string_view endpoint_id)
    {
        auto stmt = Statement::create(
            db,
            "SELECT principal_id, endpoint_id, credential_id, COALESCE(assigned_at, '') FROM credential_assignment "
            "WHERE endpoint_id = ? ORDER BY principal_id");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, endpoint_id); !r)
        {
            return std::unexpected(r.error());
        }
        std::vector<CredentialAssignmentRow> out;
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
            CredentialAssignmentRow r;
            r.principal_id = stmt->column_int64(0);
            r.endpoint_id = stmt->column_text(1);
            r.credential_id = stmt->column_text(2);
            r.assigned_at = stmt->column_text(3);
            out.push_back(std::move(r));
        }
        return out;
    }

    std::expected<void, Error> reassign_pool_credential(
        Database& db, std::int64_t principal_id, std::string_view endpoint_id, std::string_view credential_id)
    {
        auto belongs = Statement::create(db, "SELECT 1 FROM credential WHERE credential_id = ? AND endpoint_id = ?");
        if (!belongs)
        {
            return std::unexpected(belongs.error());
        }
        if (auto r = belongs->bind(1, credential_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = belongs->bind(2, endpoint_id); !r)
        {
            return std::unexpected(r.error());
        }
        auto found = belongs->step();
        if (!found)
        {
            return std::unexpected(found.error());
        }
        if (!*found)
        {
            return std::unexpected(Error{
                .code = 0,
                .message = "reassign_pool_credential: credential \"" + std::string(credential_id) + "\" does not belong to endpoint \"" +
                           std::string(endpoint_id) + "\""});
        }

        auto upsert = Statement::create(
            db,
            "INSERT INTO credential_assignment (principal_id, endpoint_id, credential_id, assigned_at) VALUES (?, ?, ?, {NOW}) "
            "ON CONFLICT(principal_id, endpoint_id) DO UPDATE SET credential_id = excluded.credential_id, assigned_at = excluded.assigned_at");
        if (!upsert)
        {
            return std::unexpected(upsert.error());
        }
        if (auto r = upsert->bind(1, principal_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = upsert->bind(2, endpoint_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = upsert->bind(3, credential_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = upsert->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return {};
    }

    std::expected<bool, Error> clear_assignment(Database& db, std::int64_t principal_id, std::string_view endpoint_id)
    {
        auto exists = Statement::create(
            db, "SELECT 1 FROM credential_assignment WHERE principal_id = ? AND endpoint_id = ?");
        if (!exists)
        {
            return std::unexpected(exists.error());
        }
        if (auto r = exists->bind(1, principal_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = exists->bind(2, endpoint_id); !r)
        {
            return std::unexpected(r.error());
        }
        auto found = exists->step();
        if (!found)
        {
            return std::unexpected(found.error());
        }
        if (!*found)
        {
            return false;
        }

        auto del = Statement::create(db, "DELETE FROM credential_assignment WHERE principal_id = ? AND endpoint_id = ?");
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
