// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/CredentialStore.hpp"

#include "kaarne/Storage/Statement.hpp"

namespace kaarne::Storage
{
    namespace
    {
        // Same shape as EndpointStore's generate_endpoint_id, for the
        // same reason: a credential is user-authored, not
        // content-addressed, so SQLite's own random blob is the id source
        // rather than a UUID library.
        [[nodiscard]] std::expected<std::string, Error> generate_credential_id(Database& db)
        {
            auto stmt = Statement::create(db, "SELECT {NEWID()}");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            return stmt->column_text(0);
        }

        [[nodiscard]] std::expected<void, Error> bind_int_or_null(Statement& stmt, int index, const std::optional<std::int64_t>& value)
        {
            if (!value)
            {
                return stmt.bind_null(index);
            }
            return stmt.bind(index, *value);
        }

        [[nodiscard]] std::expected<void, Error> bind_text_or_null(Statement& stmt, int index, std::string_view value)
        {
            if (value.empty())
            {
                return stmt.bind_null(index);
            }
            return stmt.bind(index, value);
        }

        [[nodiscard]] std::expected<bool, Error> row_exists(Database& db, const char* sql, std::string_view id)
        {
            auto stmt = Statement::create(db, sql);
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, id); !r)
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

        constexpr std::string_view kCredentialColumns =
            "credential_id, endpoint_id, principal_id, storage_kind, COALESCE(ref, ''), label, "
            "server_runner_only, COALESCE(credential_pool_id, ''), author_id, COALESCE(created_at, ''), COALESCE(updated_at, '')";

        [[nodiscard]] CredentialRow read_credential_row(Statement& stmt)
        {
            CredentialRow row;
            row.credential_id = stmt.column_text(0);
            row.endpoint_id = stmt.column_text(1);
            if (!stmt.column_is_null(2))
            {
                row.principal_id = stmt.column_int64(2);
            }
            row.storage_kind = stmt.column_text(3);
            row.ref = stmt.column_text(4);
            row.label = stmt.column_text(5);
            row.server_runner_only = stmt.column_int64(6) != 0;
            row.credential_pool_id = stmt.column_text(7);
            if (!stmt.column_is_null(8))
            {
                row.author_id = stmt.column_int64(8);
            }
            row.created_at = stmt.column_text(9);
            row.updated_at = stmt.column_text(10);
            return row;
        }
    } // namespace

    std::expected<std::string, Error> create_credential(
        Database& db, const CredentialDraft& draft, const CredentialProvenance& provenance)
    {
        if (draft.storage_kind != "server_held" && draft.storage_kind != "machine_local")
        {
            return std::unexpected(
                Error{.code = 0, .message = "credential storage_kind must be \"server_held\" or \"machine_local\""});
        }
        if (draft.label.empty())
        {
            return std::unexpected(Error{.code = 0, .message = "a credential needs a label"});
        }
        if (draft.storage_kind == "machine_local")
        {
            if (draft.ref.rfind("env:", 0) != 0 && draft.ref.rfind("file:", 0) != 0)
            {
                return std::unexpected(
                    Error{.code = 0, .message = "a machine_local credential needs a ref starting with \"env:\" or \"file:\""});
            }
        }
        auto endpoint_exists = row_exists(db, "SELECT 1 FROM endpoint WHERE endpoint_id = ?", draft.endpoint_id);
        if (!endpoint_exists)
        {
            return std::unexpected(endpoint_exists.error());
        }
        if (!*endpoint_exists)
        {
            return std::unexpected(
                Error{.code = 0, .message = "create_credential: no endpoint \"" + draft.endpoint_id + "\""});
        }

        auto credential_id = generate_credential_id(db);
        if (!credential_id)
        {
            return std::unexpected(credential_id.error());
        }

        auto insert = Statement::create(
            db,
            "INSERT INTO credential (credential_id, endpoint_id, principal_id, storage_kind, ref, label, "
            "server_runner_only, credential_pool_id, author_id, created_at, updated_at) "
            "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, {NOW}, {NOW})");
        if (!insert)
        {
            return std::unexpected(insert.error());
        }
        if (auto r = insert->bind(1, *credential_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(2, draft.endpoint_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_int_or_null(*insert, 3, draft.principal_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(4, draft.storage_kind); !r)
        {
            return std::unexpected(r.error());
        }
        // server_held: ref is always empty -- the secret store is keyed
        // by credential_id itself, this column has nothing to say.
        if (auto r = bind_text_or_null(*insert, 5, draft.storage_kind == "server_held" ? std::string_view{} : draft.ref); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(6, draft.label); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(7, static_cast<std::int64_t>(draft.server_runner_only ? 1 : 0)); !r)
        {
            return std::unexpected(r.error());
        }
        // machine_local: a pool is meaningless for a personal ref, same
        // reasoning server_held's own ref column is ignored above.
        if (auto r = bind_text_or_null(*insert, 8, draft.storage_kind == "machine_local" ? std::string_view{} : draft.credential_pool_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_int_or_null(*insert, 9, provenance.author_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return *credential_id;
    }

    std::expected<std::vector<CredentialRow>, Error> list_credentials_for_endpoint(Database& db, std::string_view endpoint_id)
    {
        const std::string sql =
            "SELECT " + std::string(kCredentialColumns) + " FROM credential WHERE endpoint_id = ? ORDER BY label";
        auto stmt = Statement::create(db, sql);
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, endpoint_id); !r)
        {
            return std::unexpected(r.error());
        }
        std::vector<CredentialRow> out;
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
            out.push_back(read_credential_row(*stmt));
        }
        return out;
    }

    std::expected<std::optional<CredentialRow>, Error> find_credential(Database& db, std::string_view credential_id)
    {
        const std::string sql = "SELECT " + std::string(kCredentialColumns) + " FROM credential WHERE credential_id = ?";
        auto stmt = Statement::create(db, sql);
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, credential_id); !r)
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
            return std::optional<CredentialRow>{std::nullopt};
        }
        return read_credential_row(*stmt);
    }

    std::expected<bool, Error> update_credential(Database& db, std::string_view credential_id, const CredentialUpdate& update)
    {
        auto exists = row_exists(db, "SELECT 1 FROM credential WHERE credential_id = ?", credential_id);
        if (!exists)
        {
            return std::unexpected(exists.error());
        }
        if (!*exists)
        {
            return false;
        }

        std::string sql = "UPDATE credential SET updated_at = {NOW}";
        if (update.ref)
        {
            sql += update.ref->empty() ? ", ref = NULL" : ", ref = ?";
        }
        if (update.label)
        {
            sql += ", label = ?";
        }
        if (update.server_runner_only)
        {
            sql += ", server_runner_only = ?";
        }
        if (update.credential_pool_id)
        {
            sql += update.credential_pool_id->empty() ? ", credential_pool_id = NULL" : ", credential_pool_id = ?";
        }
        sql += " WHERE credential_id = ?";

        auto stmt = Statement::create(db, sql);
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        int index = 1;
        if (update.ref && !update.ref->empty())
        {
            if (auto r = stmt->bind(index++, *update.ref); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (update.label)
        {
            if (auto r = stmt->bind(index++, *update.label); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (update.server_runner_only)
        {
            if (auto r = stmt->bind(index++, static_cast<std::int64_t>(*update.server_runner_only ? 1 : 0)); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (update.credential_pool_id && !update.credential_pool_id->empty())
        {
            if (auto r = stmt->bind(index++, *update.credential_pool_id); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (auto r = stmt->bind(index++, credential_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return true;
    }

    std::expected<bool, Error> delete_credential(Database& db, std::string_view credential_id)
    {
        auto exists = row_exists(db, "SELECT 1 FROM credential WHERE credential_id = ?", credential_id);
        if (!exists)
        {
            return std::unexpected(exists.error());
        }
        if (!*exists)
        {
            return false;
        }
        auto stmt = Statement::create(db, "DELETE FROM credential WHERE credential_id = ?");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, credential_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return true;
    }
} // namespace kaarne::Storage
