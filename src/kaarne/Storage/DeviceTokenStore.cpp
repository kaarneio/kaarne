// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/DeviceTokenStore.hpp"

#include "kaarne/Hash.hpp"
#include "kaarne/Storage/Statement.hpp"


#include <format>
#include <iomanip>
#include <random>
#include <sstream>

namespace kaarne::Storage
{
    namespace
    {
        // `byte_count` bytes of std::random_device entropy, hex-encoded. The
        // same generator as PrincipalStore.cpp's generate_token (see its
        // comment on why std::random_device per byte rather than a seeded
        // PRNG); duplicated because that one is file-local and this task may
        // not touch PrincipalStore.
        [[nodiscard]] std::string random_hex(std::size_t byte_count)
        {
            std::random_device rd;
            std::ostringstream hex;
            hex << std::hex << std::setfill('0');
            for (std::size_t i = 0; i < byte_count; ++i)
            {
                hex << std::setw(2) << static_cast<unsigned int>(rd() & 0xFFu);
            }
            return hex.str();
        }

        [[nodiscard]] std::chrono::sys_seconds resolve_now(std::optional<std::chrono::sys_seconds> now)
        {
            return now.value_or(std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now()));
        }

        // 'YYYY-MM-DD HH:MM:SS' UTC -- datetime('now')'s own format, which
        // principal.created_at uses, so text comparison orders correctly.
        [[nodiscard]] std::string format_time(std::chrono::sys_seconds t)
        {
            return std::format("{:%Y-%m-%d %H:%M:%S}", t);
        }

        // 0 = unknown, 1 = active, 2 = revoked.
        [[nodiscard]] std::expected<int, Error> principal_state(Database& db, std::int64_t principal_id)
        {
            auto select = Statement::create(db, "SELECT revoked_at IS NULL FROM principal WHERE principal_id = ?");
            if (!select)
            {
                return std::unexpected(select.error());
            }
            if (auto r = select->bind(1, principal_id); !r)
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
                return 0;
            }
            return select->column_int64(0) != 0 ? 1 : 2;
        }
    } // namespace

    std::expected<CreatedDeviceToken, Error> create_device_token(
        Database& db, std::int64_t principal_id, std::int64_t paired_by_principal_id, std::string_view label,
        std::optional<std::chrono::sys_seconds> now)
    {
        if (label.empty())
        {
            return std::unexpected(Error{.code = 0, .message = "create_device_token: label is required"});
        }
        auto owner = principal_state(db, principal_id);
        if (!owner)
        {
            return std::unexpected(owner.error());
        }
        if (*owner != 1)
        {
            return std::unexpected(Error{
                .code = 0,
                .message = "create_device_token: principal " + std::to_string(principal_id) + (*owner == 0 ? " does not exist" : " is revoked")});
        }
        auto pairer = principal_state(db, paired_by_principal_id);
        if (!pairer)
        {
            return std::unexpected(pairer.error());
        }
        if (*pairer == 0)
        {
            return std::unexpected(Error{.code = 0,
                                         .message = "create_device_token: pairing principal " + std::to_string(paired_by_principal_id) +
                                                    " does not exist"});
        }

        const auto created = resolve_now(now);
        CreatedDeviceToken minted{
            .device_id = random_hex(16),
            .token = random_hex(32),
            .created_at = format_time(created),
            .expires_at = format_time(created + kDeviceTokenLifetime),
        };

        auto insert = Statement::create(db,
                                        "INSERT INTO device_token (device_id, principal_id, paired_by_principal_id, label, token_sha256, scope, "
                                        "created_at, expires_at) VALUES (?, ?, ?, ?, ?, 'mobile', ?, ?)");
        if (!insert)
        {
            return std::unexpected(insert.error());
        }
        const std::string token_hash = sha256_hex(minted.token);
        if (auto r = insert->bind(1, minted.device_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(2, principal_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(3, paired_by_principal_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(4, label); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(5, token_hash); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(6, minted.created_at); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(7, minted.expires_at); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return minted;
    }

    std::expected<std::optional<AuthenticatedDevice>, Error> authenticate_device_token(
        Database& db, std::string_view raw_token, std::optional<std::chrono::sys_seconds> now)
    {
        const std::string token_hash = sha256_hex(raw_token);
        const std::string at = format_time(resolve_now(now));

        // The JOIN is the "owning principal exists" condition; principal.
        // revoked_at IS NULL the "and is not revoked" one.
        auto select = Statement::create(db,
                                        "SELECT d.device_id, d.label, d.expires_at, d.principal_id FROM device_token d "
                                        "JOIN principal p ON p.principal_id = d.principal_id "
                                        "WHERE d.token_sha256 = ? AND d.scope = 'mobile' AND d.revoked_at IS NULL AND d.expires_at > ? "
                                        "AND p.revoked_at IS NULL");
        if (!select)
        {
            return std::unexpected(select.error());
        }
        if (auto r = select->bind(1, token_hash); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = select->bind(2, at); !r)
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
            return std::optional<AuthenticatedDevice>{};
        }
        return std::optional<AuthenticatedDevice>{AuthenticatedDevice{
            .device_id = select->column_text(0),
            .label = select->column_text(1),
            .expires_at = select->column_text(2),
            .principal_id = select->column_int64(3),
        }};
    }

    std::expected<std::vector<DeviceTokenRecord>, Error> list_device_tokens(Database& db, std::optional<std::int64_t> principal_id)
    {
        std::string sql =
            "SELECT device_id, principal_id, paired_by_principal_id, label, scope, created_at, expires_at, COALESCE(last_used_at, ''), "
            "COALESCE(last_remote_addr, ''), COALESCE(revoked_at, '') FROM device_token";
        if (principal_id)
        {
            sql += " WHERE principal_id = ?";
        }
        sql += " ORDER BY created_at DESC, device_id";
        auto select = Statement::create(db, sql);
        if (!select)
        {
            return std::unexpected(select.error());
        }
        if (principal_id)
        {
            if (auto r = select->bind(1, *principal_id); !r)
            {
                return std::unexpected(r.error());
            }
        }
        std::vector<DeviceTokenRecord> rows;
        while (true)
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
            rows.push_back(DeviceTokenRecord{
                .device_id = select->column_text(0),
                .principal_id = select->column_int64(1),
                .paired_by_principal_id = select->column_int64(2),
                .label = select->column_text(3),
                .scope = select->column_text(4),
                .created_at = select->column_text(5),
                .expires_at = select->column_text(6),
                .last_used_at = select->column_text(7),
                .last_remote_addr = select->column_text(8),
                .revoked_at = select->column_text(9),
            });
        }
        return rows;
    }

    std::expected<bool, Error> revoke_device_token(Database& db, std::string_view device_id, std::optional<std::chrono::sys_seconds> now)
    {
        auto update = Statement::create(db, "UPDATE device_token SET revoked_at = COALESCE(revoked_at, ?) WHERE device_id = ?");
        if (!update)
        {
            return std::unexpected(update.error());
        }
        if (auto r = update->bind(1, format_time(resolve_now(now))); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = update->bind(2, device_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = update->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return db.changes() > 0;
    }

    std::expected<std::optional<CreatedDeviceToken>, Error> rotate_device_token(
        Database& db, std::string_view device_id, std::int64_t rotated_by_principal_id, std::optional<std::chrono::sys_seconds> now)
    {
        auto owner_of = Statement::create(db, "SELECT principal_id FROM device_token WHERE device_id = ?");
        if (!owner_of)
        {
            return std::unexpected(owner_of.error());
        }
        if (auto r = owner_of->bind(1, device_id); !r)
        {
            return std::unexpected(r.error());
        }
        auto found = owner_of->step();
        if (!found)
        {
            return std::unexpected(found.error());
        }
        if (!*found)
        {
            return std::optional<CreatedDeviceToken>{};
        }
        const std::int64_t owner_id = owner_of->column_int64(0);
        auto owner = principal_state(db, owner_id);
        if (!owner)
        {
            return std::unexpected(owner.error());
        }
        if (*owner != 1)
        {
            return std::unexpected(Error{.code = 0,
                                         .message = "rotate_device_token: the device's member " + std::to_string(owner_id) +
                                                    (*owner == 0 ? " does not exist" : " is revoked")});
        }
        auto rotator = principal_state(db, rotated_by_principal_id);
        if (!rotator)
        {
            return std::unexpected(rotator.error());
        }
        if (*rotator == 0)
        {
            return std::unexpected(Error{.code = 0,
                                         .message = "rotate_device_token: rotating principal " + std::to_string(rotated_by_principal_id) +
                                                    " does not exist"});
        }

        const auto created = resolve_now(now);
        CreatedDeviceToken minted{
            .device_id = std::string(device_id),
            .token = random_hex(32),
            .created_at = format_time(created),
            .expires_at = format_time(created + kDeviceTokenLifetime),
        };
        auto update = Statement::create(db,
                                        "UPDATE device_token SET token_sha256 = ?1, created_at = ?2, expires_at = ?3, revoked_at = NULL, "
                                        "paired_by_principal_id = ?4 WHERE device_id = ?5");
        if (!update)
        {
            return std::unexpected(update.error());
        }
        if (auto r = update->bind(1, sha256_hex(minted.token)); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = update->bind(2, minted.created_at); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = update->bind(3, minted.expires_at); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = update->bind(4, rotated_by_principal_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = update->bind(5, device_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = update->step(); !r)
        {
            return std::unexpected(r.error());
        }
        if (db.changes() == 0)
        {
            return std::optional<CreatedDeviceToken>{}; // deleted between the SELECT and the UPDATE
        }
        return std::optional<CreatedDeviceToken>{std::move(minted)};
    }

    std::expected<DeleteDeviceResult, Error> delete_device_token(Database& db, std::string_view device_id,
                                                                 std::optional<std::chrono::sys_seconds> now)
    {
        auto erase = Statement::create(db,
                                       "DELETE FROM device_token WHERE device_id = ?1 AND (revoked_at IS NOT NULL OR expires_at <= ?2)");
        if (!erase)
        {
            return std::unexpected(erase.error());
        }
        if (auto r = erase->bind(1, device_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = erase->bind(2, format_time(resolve_now(now))); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = erase->step(); !r)
        {
            return std::unexpected(r.error());
        }
        if (db.changes() > 0)
        {
            return DeleteDeviceResult::Deleted;
        }
        auto exists = Statement::create(db, "SELECT 1 FROM device_token WHERE device_id = ?");
        if (!exists)
        {
            return std::unexpected(exists.error());
        }
        if (auto r = exists->bind(1, device_id); !r)
        {
            return std::unexpected(r.error());
        }
        auto row = exists->step();
        if (!row)
        {
            return std::unexpected(row.error());
        }
        return *row ? DeleteDeviceResult::Active : DeleteDeviceResult::NotFound;
    }

    std::expected<bool, Error> touch_device_token(
        Database& db, std::string_view device_id, std::string_view remote_addr, std::optional<std::chrono::sys_seconds> now)
    {
        const auto at = resolve_now(now);
        // The throttle is in the WHERE clause, so a throttled call is a
        // statement that matches no row -- no write, no lock upgrade beyond
        // the statement itself.
        auto update = Statement::create(db,
                                        "UPDATE device_token SET last_used_at = ?1, last_remote_addr = ?2 "
                                        "WHERE device_id = ?3 AND revoked_at IS NULL AND (last_used_at IS NULL OR last_used_at <= ?4)");
        if (!update)
        {
            return std::unexpected(update.error());
        }
        if (auto r = update->bind(1, format_time(at)); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = update->bind(2, remote_addr); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = update->bind(3, device_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = update->bind(4, format_time(at - kDeviceTouchInterval)); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = update->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return db.changes() > 0;
    }

    std::optional<DeviceTokenFailureRow> describe_device_token_failure(Database& db, std::string_view token_sha256)
    {
        auto stmt = Statement::create(
            db,
            "SELECT device_id, CASE WHEN revoked_at IS NOT NULL THEN 'device-revoked' "
            "WHEN expires_at <= {NOW} THEN 'device-expired' ELSE 'device-owner-revoked' END, expires_at "
            "FROM device_token WHERE token_sha256 = ?1");
        if (!stmt || !stmt->bind(1, token_sha256))
        {
            return std::nullopt;
        }
        auto row = stmt->step();
        if (!row || !*row)
        {
            return std::nullopt;
        }
        return DeviceTokenFailureRow{.device_id = stmt->column_text(0), .reason = stmt->column_text(1), .expires_at = stmt->column_text(2)};
    }
} // namespace kaarne::Storage
