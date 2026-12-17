// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include "kaarne/Error.hpp"
#include "kaarne/Storage/Database.hpp"

#include <chrono>
#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// The device_token table's store (schema v95). Devices are per member:
// messages must reach the correct principal, and an admin can always see
// all. A token's lifetime is a fixed 30 days from pairing. A device token belongs to ONE
// member (device_token.principal_id): every request made with it acts as
// that principal. paired_by_principal_id records the admin who created the
// pairing code; it is provenance only and never what a token authenticates
// as. A principal may own several devices, each revoked alone.
//
// Mechanism, not policy (PrincipalStore.hpp's own convention): whether the
// pairing principal is an admin, which routes a device may reach and what the
// owner may see are the caller's job. This store returns the OWNER's
// principal_id only -- the caller reads the principal row, so is_admin is
// always the principal's current value.
//
// Clock seam: every call that reads or writes a time takes an optional `now`
// (whole seconds, UTC); omitted, the system clock is used. Times are stored as
// 'YYYY-MM-DD HH:MM:SS' UTC, the same format as principal.created_at, so text
// comparison orders them correctly.
namespace kaarne::Storage
{
    // Fixed lifetime: expires_at = created_at + 30 days, written once
    // by create_device_token and never moved by use.
    inline constexpr std::chrono::days kDeviceTokenLifetime{30};

    // touch_device_token writes at most once per device per this interval.
    inline constexpr std::chrono::seconds kDeviceTouchInterval{60};

    struct CreatedDeviceToken
    {
        std::string device_id;
        std::string token; // the raw token -- exists only in this return value, never persisted
        std::string created_at;
        std::string expires_at;
    };

    // Mints a device token for `principal_id` (the member it belongs to),
    // recording `paired_by_principal_id` as the pairing admin. Stores only
    // the token's SHA-256 (kaarne::sha256_hex, as principal tokens). Refuses
    // (an Error, nothing written) an empty label, an unknown or revoked owner
    // principal and an unknown pairing principal.
    [[nodiscard]] std::expected<CreatedDeviceToken, Error> create_device_token(
        Database& db, std::int64_t principal_id, std::int64_t paired_by_principal_id, std::string_view label,
        std::optional<std::chrono::sys_seconds> now = std::nullopt);

    struct AuthenticatedDevice
    {
        std::string device_id;
        std::string label;
        std::string expires_at;
        std::int64_t principal_id{}; // the OWNER, never the pairing principal
    };

    // nullopt (not an error) unless the hash matches, the row is not revoked,
    // now < expires_at, and the owning principal exists and is not revoked.
    // The cases are deliberately indistinguishable to the caller (same
    // principle as authenticate_token). Does not write: last use is
    // touch_device_token's job.
    [[nodiscard]] std::expected<std::optional<AuthenticatedDevice>, Error> authenticate_device_token(
        Database& db, std::string_view raw_token, std::optional<std::chrono::sys_seconds> now = std::nullopt);

    // One row of the desktop's Settings -> Devices list. Includes revoked and
    // expired rows on purpose (the list shows them, it does not hide them).
    // Optional columns are empty when NULL.
    struct DeviceTokenRecord
    {
        std::string device_id;
        std::int64_t principal_id{};
        std::int64_t paired_by_principal_id{};
        std::string label;
        std::string scope;
        std::string created_at;
        std::string expires_at;
        std::string last_used_at;     // empty = never used
        std::string last_remote_addr; // empty = never used
        std::string revoked_at;       // empty = active
    };

    // Every device (principal_id omitted) or one principal's devices, newest
    // first (created_at DESC, then device_id).
    [[nodiscard]] std::expected<std::vector<DeviceTokenRecord>, Error> list_device_tokens(
        Database& db, std::optional<std::int64_t> principal_id = std::nullopt);

    // Sets revoked_at = now. false (not an error) for an unknown device_id.
    // A second revoke keeps the first revocation time.
    [[nodiscard]] std::expected<bool, Error> revoke_device_token(
        Database& db, std::string_view device_id, std::optional<std::chrono::sys_seconds> now = std::nullopt);

    // re-pair: mints a NEW token
    // for the SAME row. token_sha256 is replaced (the old token stops
    // authenticating at once), created_at = now, expires_at = now + 30 days,
    // revoked_at is cleared, and paired_by_principal_id becomes
    // `rotated_by_principal_id` (the audit "who"; created_at is the "when").
    // device_id, principal_id, label and scope are kept. nullopt (not an
    // error) for an unknown device; an Error (nothing written) when the
    // owner principal is revoked or the rotating principal does not exist.
    [[nodiscard]] std::expected<std::optional<CreatedDeviceToken>, Error> rotate_device_token(
        Database& db, std::string_view device_id, std::int64_t rotated_by_principal_id,
        std::optional<std::chrono::sys_seconds> now = std::nullopt);

    enum class DeleteDeviceResult : std::uint8_t
    {
        Deleted,
        NotFound,
        Active, // neither revoked nor expired: refused, nothing written (revoke it first)
    };

    // Deletes the row only when it is revoked or expired (expires_at <= now)
    // -- one conditional DELETE, so a concurrent re-pair cannot slip between
    // a check and the delete. Active and NotFound write nothing.
    [[nodiscard]] std::expected<DeleteDeviceResult, Error> delete_device_token(
        Database& db, std::string_view device_id, std::optional<std::chrono::sys_seconds> now = std::nullopt);

    // Records last use (last_used_at = now, last_remote_addr = remote_addr),
    // at most once per kDeviceTouchInterval per device so polling reads do
    // not become a write each. true = this call wrote; false = throttled, or
    // the device is unknown or revoked. Never touches expires_at.
    [[nodiscard]] std::expected<bool, Error> touch_device_token(
        Database& db, std::string_view device_id, std::string_view remote_addr,
        std::optional<std::chrono::sys_seconds> now = std::nullopt);

    // Moved from Mcp/ApiRoutes.cpp
    // (describe_failed_device_token): for a token hash that matches a KNOWN
    // device row, why it no longer authenticates -- "device-revoked" |
    // "device-expired" | "device-owner-revoked" -- and the row's expiry.
    // nullopt on no row or ANY read failure (the caller logs/401s as before).
    struct DeviceTokenFailureRow
    {
        std::string device_id;
        std::string reason;
        std::string expires_at;
    };
    [[nodiscard]] std::optional<DeviceTokenFailureRow> describe_device_token_failure(Database& db, std::string_view token_sha256);
} // namespace kaarne::Storage
