// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The sticky pool-member assignment a principal gets
// on their FIRST BYOK launch against an endpoint with a credential pool.
// Picked once (least-assigned pool member across ALL that endpoint's
// server_held, pooled credentials — v1 doesn't scope by a specific
// credential_pool_id, since "the pool" is treated as
// singular per endpoint; multiple concurrent pools per endpoint is a
// later extension, not a v1 need), then reused forever unless an admin
// reassigns it. The principal never sees which credential they landed on
// — resolve_or_assign_pool_credential returns only the credential_id for
// the harness spawn path to inject, never surfaced to the principal.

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
    struct CredentialAssignmentRow
    {
        std::int64_t principal_id{};
        std::string endpoint_id;
        std::string credential_id;
        std::string assigned_at;
    };

    // Returns the principal's existing standing assignment for this
    // endpoint if one exists; otherwise atomically picks the pool member
    // with the fewest current assignments (ties broken by credential_id,
    // for a deterministic pick) among that endpoint's server_held, pooled
    // credentials, persists it, and returns it. nullopt (not an error)
    // when the endpoint has no pooled credentials at all — the caller
    // falls back to whatever auth mode it would otherwise have used.
    [[nodiscard]] std::expected<std::optional<std::string>, Error> resolve_or_assign_pool_credential(
        Database& db, std::int64_t principal_id, std::string_view endpoint_id);

    // Every standing assignment for one endpoint, ordered by principal_id
    // — the admin Credential Pool tab's own listing.
    [[nodiscard]] std::expected<std::vector<CredentialAssignmentRow>, Error> list_assignments_for_endpoint(
        Database& db, std::string_view endpoint_id);

    // Admin override ("Reassign" in the Credential Pool tab) — points a
    // principal at a specific credential explicitly, upserting the one
    // standing row per (principal, endpoint). Refuses (Error) a
    // credential that doesn't belong to the given endpoint; does NOT
    // require the credential to be pooled (an admin can hand-assign a
    // standalone key too).
    [[nodiscard]] std::expected<void, Error> reassign_pool_credential(
        Database& db, std::int64_t principal_id, std::string_view endpoint_id, std::string_view credential_id);

    // Removes the standing assignment — the principal gets freshly
    // (re-)assigned from the pool on their next BYOK use. Returns false
    // (not an error) when no assignment existed.
    [[nodiscard]] std::expected<bool, Error> clear_assignment(
        Database& db, std::int64_t principal_id, std::string_view endpoint_id);
} // namespace kaarne::Storage
