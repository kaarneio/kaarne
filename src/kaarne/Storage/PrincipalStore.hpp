// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include "kaarne/Error.hpp"
#include "kaarne/Storage/Database.hpp"

#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace kaarne::Storage
{
    struct MintedPrincipal
    {
        std::int64_t principal_id{};
        std::string token; // the raw token — exists only in this return value, never persisted anywhere
    };

    // Generates a new random bearer token (32 bytes of std::random_device
    // entropy — see PrincipalStore.cpp's own comment on why this, not
    // std::mt19937 seeded from one random_device call the way
    // Tasks::generate_task_id does for a non-secret id — hex-encoded to 64
    // hex chars), stores only its SHA-256 hash (kaarne::sha256_hex, the same
    // hasher every content-addressed id already uses), and returns the raw
    // token so the caller (a future `kaarne --add-principal` CLI path) can
    // print it exactly once. There is no way to retrieve a principal's
    // token again after this call returns, by design: if it's lost, revoke
    // and mint a new one.
    //
    // Fails (does not silently overwrite) if `slug` is already taken —
    // principal.slug is UNIQUE, and re-minting under an existing slug is a
    // caller mistake worth surfacing, not the find-or-create idempotency
    // `index_file`'s repo lookup uses for a different reason (that one is
    // "hit these unconditionally on every index call"; minting a
    // credential is a deliberate, rare, human-triggered action).
    [[nodiscard]] std::expected<MintedPrincipal, Error> create_principal(
        Database& db, std::string_view slug, std::string_view label, bool is_admin);

    struct AuthenticatedPrincipal
    {
        std::int64_t principal_id{};
        std::string slug;
        // Display label, empty when the principal was minted without one —
        // added for /api/me, which reports it alongside
        // slug; carried here rather than re-queried because
        // authenticate_token's SELECT already reads the principal row.
        std::string label;
        bool is_admin{};

        // Set only when the request authenticated
        // with a DEVICE token (DeviceTokenStore) instead of the principal's own
        // token. The fields above are then the device OWNER's, read from the
        // principal row on this request (so a demoted admin's phone loses admin
        // at once); this mark is what the /api allowlist and the device-only
        // narrowings key on. Never set by authenticate_token itself.
        struct DeviceMark
        {
            std::string device_id;
            std::string label;
            std::string expires_at; // "YYYY-MM-DD HH:MM:SS" UTC, as stored
        };
        std::optional<DeviceMark> device;
    };

    // Hashes `raw_token` and looks it up against principal.token_sha256.
    // nullopt (not an error) for "no active principal has this token" —
    // covers unknown, malformed, and revoked (revoked_at IS NOT NULL)
    // tokens alike, deliberately indistinguishable to the caller (see
    // Mcp/Error.hpp's own precedent: a JSON-RPC error has structurally
    // nowhere to leak which case it was — the HTTP transport's 401 carries
    // the same principle forward).
    [[nodiscard]] std::expected<std::optional<AuthenticatedPrincipal>, Error> authenticate_token(
        Database& db, std::string_view raw_token);

    // True if at least one active (non-revoked) principal exists at all —
    // the gate for ever opening the bind address
    // beyond loopback ("refuse non-loopback binding unless a principal
    // exists"). A database with zero principals, or only revoked ones,
    // cannot authenticate anyone — opening the network to it would mean
    // opening it to nobody in particular, which is not the intended
    // "team on the LAN" shape at all.
    [[nodiscard]] std::expected<bool, Error> any_active_principal_exists(Database& db);

    // ---- The dashboard's principal management ----

    // One row of GET /api/principals: everything the mock's
    // principals.json carries except the memberships array (join that on
    // per principal via workspaces_for_principal — a team-of-four admin
    // list doesn't need a single-query join). Includes REVOKED principals
    // on purpose: the dashboard shows them with their revoked date, it
    // doesn't pretend they never existed.
    struct PrincipalRecord
    {
        std::int64_t principal_id{};
        std::string slug;
        std::string label;      // empty when minted without one
        bool is_admin{};
        std::string created_at; // "YYYY-MM-DD HH:MM:SS" UTC, as stored
        std::string revoked_at; // empty = active
    };
    [[nodiscard]] std::expected<std::vector<PrincipalRecord>, Error> list_principals(Database& db);

    // Mints a fresh token for an existing principal, replacing the old one
    // (which stops authenticating immediately — token_sha256 is a single
    // column, not a list). Returns nullopt for an unknown slug. Does NOT
    // touch revoked_at either way: rotating a revoked principal's token
    // does not quietly re-activate them (un-revoking is a deliberate,
    // separate decision this store doesn't offer yet), matching the mock's
    // own /token route leaving revokedAt untouched.
    [[nodiscard]] std::expected<std::optional<std::string>, Error> rotate_token(Database& db, std::string_view slug);

    // Sets revoked_at = now. false (not an error) for an unknown slug —
    // the route decides what HTTP status that becomes. Idempotent: a
    // second revoke just overwrites the timestamp.
    [[nodiscard]] std::expected<bool, Error> revoke_principal(Database& db, std::string_view slug);

    // Screen 2's PATCH /api/principals/:slug halves. Each returns false
    // for an unknown slug. The last-admin guard is the ROUTE's job (it
    // needs count_active_admins below plus the request context) — these
    // are mechanism, not policy.
    [[nodiscard]] std::expected<bool, Error> set_principal_admin(Database& db, std::string_view slug, bool is_admin);
    [[nodiscard]] std::expected<bool, Error> set_principal_label(Database& db, std::string_view slug, std::string_view label);

    // Active (non-revoked) admins — the last_admin guard's input.
    [[nodiscard]] std::expected<std::int64_t, Error> count_active_admins(Database& db);

    // `kaarne --remove-principal` remediation for a stray
    // principal that has no place in the live DB at all (e.g. one an
    // offline smoke-test accidentally minted), as opposed to revoke_principal's soft
    // "deauthorize but keep the history" row above. A genuine DELETE, not
    // an UPDATE. False (not an error) for an unknown slug, same
    // found-vs-not convention as revoke_principal/set_principal_*.
    //
    // Deletes workspace_member rows for this principal FIRST:
    // workspace_member.principal_id is NOT NULL with no ON DELETE CASCADE
    // (Schema.cpp), and PRAGMA foreign_keys=ON (Schema.cpp) means the
    // principal DELETE below would otherwise fail outright with an
    // existing membership row still pointing at it. Every OTHER FK to
    // principal(principal_id) in this schema is either already ON DELETE
    // CASCADE (credential_assignment, principal_endpoint_grant,
    // principal_session_default) or a nullable `author_id`/similar
    // historical-authorship column — left alone on purpose, the same way
    // this codebase already tolerates a deleted-but-still-referenced
    // author elsewhere; scrubbing every author_id a principal ever wrote
    // is a much larger, unrelated operation this remediation path has no
    // need to perform. One transaction: a failure partway leaves the
    // principal (and its membership) fully intact rather than half-gone.
    [[nodiscard]] std::expected<bool, Error> delete_principal(Database& db, std::string_view slug);

    // A principal's slug (moved here from Mcp/Tools/ToolsWork.cpp); nullopt on ANY failure or no such row (the caller
    // falls back to the bare id, as before).
    [[nodiscard]] std::optional<std::string> find_principal_slug(Database& db, std::int64_t principal_id);
} // namespace kaarne::Storage
