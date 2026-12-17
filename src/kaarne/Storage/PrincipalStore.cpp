// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/PrincipalStore.hpp"

#include "kaarne/Hash.hpp"
#include "kaarne/Storage/Statement.hpp"

#include <array>
#include <iomanip>
#include <random>
#include <sstream>

namespace kaarne::Storage
{
    namespace
    {
        // 32 bytes (256 bits) of std::random_device entropy, hex-encoded.
        // Deliberately NOT the Tasks::generate_task_id pattern
        // (std::mt19937_64 seeded from ONE std::random_device call) — that
        // pattern is fine for a task id, which only needs to avoid
        // collisions, not resist guessing. A bearer token needs to be
        // unguessable, and seeding a 64-bit PRNG from a single 32-bit seed
        // throws away entropy and makes the whole stream's state a
        // function of something far smaller than 256 bits. Calling
        // std::random_device directly, repeatedly, uses it as the entropy
        // SOURCE rather than a seed — the standard doesn't guarantee
        // non-determinism, but every mainstream implementation (glibc:
        // backed by the OS CSPRNG; MSVC: backed by the Windows CSPRNG)
        // genuinely is, and there is no vendored crypto RNG library in
        // this project to reach for instead (same "hand-roll first,
        // minimal deps" disposition Hash.hpp itself documents).
        [[nodiscard]] std::string generate_token()
        {
            std::random_device rd;
            std::array<unsigned char, 32> bytes{};
            for (auto& byte : bytes)
            {
                // std::random_device::result_type is unsigned int (32-bit)
                // — only the low 8 bits are kept per call, one call per
                // byte, so no entropy is reused across bytes.
                byte = static_cast<unsigned char>(rd() & 0xFFu);
            }

            std::ostringstream hex;
            hex << std::hex << std::setfill('0');
            for (const auto byte : bytes)
            {
                hex << std::setw(2) << static_cast<unsigned int>(byte);
            }
            return hex.str();
        }
    } // namespace

    std::expected<MintedPrincipal, Error> create_principal(Database& db, std::string_view slug, std::string_view label, bool is_admin)
    {
        const std::string token = generate_token();
        const std::string token_hash = sha256_hex(token);

        auto insert = Statement::create(
            db,
            "INSERT INTO principal (slug, label, token_sha256, is_admin, created_at) VALUES (?, ?, ?, ?, {NOW})");
        if (!insert)
        {
            return std::unexpected(insert.error());
        }
        if (auto r = insert->bind(1, slug); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(2, label); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(3, token_hash); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(4, static_cast<std::int64_t>(is_admin ? 1 : 0)); !r)
        {
            return std::unexpected(r.error());
        }
        // No ON CONFLICT clause, deliberately — see this function's own
        // header comment. A duplicate slug surfaces here as a real error
        // ("UNIQUE constraint failed: principal.slug"), not a silent
        // no-op.
        if (auto r = insert->step(); !r)
        {
            return std::unexpected(r.error());
        }

        auto select = Statement::create(db, "SELECT principal_id FROM principal WHERE slug = ?");
        if (!select)
        {
            return std::unexpected(select.error());
        }
        if (auto r = select->bind(1, slug); !r)
        {
            return std::unexpected(r.error());
        }
        auto row = select->step();
        if (!row)
        {
            return std::unexpected(row.error());
        }
        if (!*row)
        {
            return std::unexpected(Error{.code = 0, .message = "create_principal: insert appeared to succeed but the row can't be found"});
        }

        return MintedPrincipal{.principal_id = select->column_int64(0), .token = token};
    }

    std::expected<std::optional<AuthenticatedPrincipal>, Error> authenticate_token(Database& db, std::string_view raw_token)
    {
        const std::string token_hash = sha256_hex(raw_token);

        auto select = Statement::create(
            db, "SELECT principal_id, slug, COALESCE(label, ''), is_admin FROM principal WHERE token_sha256 = ? AND revoked_at IS NULL");
        if (!select)
        {
            return std::unexpected(select.error());
        }
        if (auto r = select->bind(1, token_hash); !r)
        {
            return std::unexpected(r.error());
        }
        auto row = select->step();
        if (!row)
        {
            return std::unexpected(row.error());
        }
        if (!*row)
        {
            return std::optional<AuthenticatedPrincipal>{};
        }

        return std::optional<AuthenticatedPrincipal>{AuthenticatedPrincipal{
            .principal_id = select->column_int64(0),
            .slug = select->column_text(1),
            .label = select->column_text(2),
            .is_admin = select->column_int64(3) != 0,
        }};
    }

    std::expected<bool, Error> any_active_principal_exists(Database& db)
    {
        auto select = Statement::create(db, "SELECT 1 FROM principal WHERE revoked_at IS NULL LIMIT 1");
        if (!select)
        {
            return std::unexpected(select.error());
        }
        auto row = select->step();
        if (!row)
        {
            return std::unexpected(row.error());
        }
        return *row;
    }

    std::expected<std::vector<PrincipalRecord>, Error> list_principals(Database& db)
    {
        auto select = Statement::create(
            db,
            "SELECT principal_id, slug, COALESCE(label, ''), is_admin, COALESCE(created_at, ''), COALESCE(revoked_at, '') "
            "FROM principal ORDER BY slug");
        if (!select)
        {
            return std::unexpected(select.error());
        }

        std::vector<PrincipalRecord> principals;
        for (;;)
        {
            auto row = select->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                break;
            }
            principals.push_back(PrincipalRecord{
                .principal_id = select->column_int64(0),
                .slug = select->column_text(1),
                .label = select->column_text(2),
                .is_admin = select->column_int64(3) != 0,
                .created_at = select->column_text(4),
                .revoked_at = select->column_text(5),
            });
        }
        return principals;
    }

    std::expected<std::optional<std::string>, Error> rotate_token(Database& db, std::string_view slug)
    {
        const std::string token = generate_token();
        const std::string token_hash = sha256_hex(token);

        auto update = Statement::create(db, "UPDATE principal SET token_sha256 = ? WHERE slug = ?");
        if (!update)
        {
            return std::unexpected(update.error());
        }
        if (auto r = update->bind(1, token_hash); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = update->bind(2, slug); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = update->step(); !r)
        {
            return std::unexpected(r.error());
        }

        if (db.changes() == 0)
        {
            return std::optional<std::string>{}; // no such principal
        }
        return std::optional<std::string>{token};
    }

    namespace
    {
        // Shared by the three by-slug UPDATE helpers below: runs the
        // already-bound statement and answers "did any row change" via
        // SELECT changes(), the same found-vs-not signal assign_repo uses.
        [[nodiscard]] std::expected<bool, Error> step_and_report_changes(Database& db, Statement& update)
        {
            if (auto r = update.step(); !r)
            {
                return std::unexpected(r.error());
            }
            return db.changes() > 0;
        }
    } // namespace

    std::expected<bool, Error> revoke_principal(Database& db, std::string_view slug)
    {
        auto update = Statement::create(db, "UPDATE principal SET revoked_at = {NOW} WHERE slug = ?");
        if (!update)
        {
            return std::unexpected(update.error());
        }
        if (auto r = update->bind(1, slug); !r)
        {
            return std::unexpected(r.error());
        }
        return step_and_report_changes(db, *update);
    }

    std::expected<bool, Error> set_principal_admin(Database& db, std::string_view slug, bool is_admin)
    {
        auto update = Statement::create(db, "UPDATE principal SET is_admin = ? WHERE slug = ?");
        if (!update)
        {
            return std::unexpected(update.error());
        }
        if (auto r = update->bind(1, static_cast<std::int64_t>(is_admin ? 1 : 0)); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = update->bind(2, slug); !r)
        {
            return std::unexpected(r.error());
        }
        return step_and_report_changes(db, *update);
    }

    std::expected<bool, Error> set_principal_label(Database& db, std::string_view slug, std::string_view label)
    {
        auto update = Statement::create(db, "UPDATE principal SET label = ? WHERE slug = ?");
        if (!update)
        {
            return std::unexpected(update.error());
        }
        if (auto r = update->bind(1, label); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = update->bind(2, slug); !r)
        {
            return std::unexpected(r.error());
        }
        return step_and_report_changes(db, *update);
    }

    std::expected<std::int64_t, Error> count_active_admins(Database& db)
    {
        auto select = Statement::create(db, "SELECT COUNT(*) FROM principal WHERE is_admin = 1 AND revoked_at IS NULL");
        if (!select)
        {
            return std::unexpected(select.error());
        }
        auto row = select->step();
        if (!row)
        {
            return std::unexpected(row.error());
        }
        return select->column_int64(0);
    }

    std::expected<bool, Error> delete_principal(Database& db, std::string_view slug)
    {
        auto find = Statement::create(db, "SELECT principal_id FROM principal WHERE slug = ?");
        if (!find)
        {
            return std::unexpected(find.error());
        }
        if (auto r = find->bind(1, slug); !r)
        {
            return std::unexpected(r.error());
        }
        auto found_row = find->step();
        if (!found_row)
        {
            return std::unexpected(found_row.error());
        }
        if (!*found_row)
        {
            return false; // no such principal
        }
        const std::int64_t principal_id = find->column_int64(0);

        auto transaction = Transaction::begin(db);
        if (!transaction)
        {
            return std::unexpected(transaction.error());
        }

        auto delete_membership = Statement::create(db, "DELETE FROM workspace_member WHERE principal_id = ?");
        if (!delete_membership)
        {
            return std::unexpected(delete_membership.error());
        }
        if (auto r = delete_membership->bind(1, principal_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = delete_membership->step(); !r)
        {
            return std::unexpected(r.error());
        }

        auto delete_row = Statement::create(db, "DELETE FROM principal WHERE principal_id = ?");
        if (!delete_row)
        {
            return std::unexpected(delete_row.error());
        }
        if (auto r = delete_row->bind(1, principal_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = delete_row->step(); !r)
        {
            return std::unexpected(r.error());
        }

        if (auto committed = transaction->commit(); !committed)
        {
            return std::unexpected(committed.error());
        }
        return true;
    }

    std::optional<std::string> find_principal_slug(Database& db, std::int64_t principal_id)
    {
        auto stmt = Statement::create(db, "SELECT slug FROM principal WHERE principal_id = ?");
        if (stmt && stmt->bind(1, principal_id) && stmt->step().value_or(false))
        {
            return stmt->column_text(0);
        }
        return std::nullopt;
    }
} // namespace kaarne::Storage
