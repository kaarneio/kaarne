// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The BYOK budget guardrail — which models a
// principal may launch under BYOK auth against one endpoint. No row =
// unrestricted (the default; most principals never get one).
// Deliberately never consulted for AmbientSubscription launches — see
// kSchemaDdl's own comment on principal_endpoint_grant for why.
//
// `allowed_models` is stored and returned as an opaque JSON array
// string, never parsed here — Storage stays JSON-free, same discipline
// endpoint.extra_env already uses (HarnessRegistry.cpp's own
// append_extra_env does the parsing on the read side, ApiRoutes.cpp does
// it on the write side for this table).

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
    struct PrincipalEndpointGrantRow
    {
        std::int64_t principal_id{};
        std::string endpoint_id;
        std::string allowed_models_json; // a JSON array of model name strings, e.g. ["claude-haiku-4-5"]
        std::optional<std::int64_t> author_id;
        std::string updated_at;
    };

    struct PrincipalEndpointGrantDraft
    {
        std::int64_t principal_id{};
        std::string endpoint_id;
        std::string allowed_models_json;
    };

    struct PrincipalEndpointGrantProvenance
    {
        std::optional<std::int64_t> author_id;
    };

    // Upserts the one grant row per (principal, endpoint) — setting a
    // grant is how an admin RESTRICTS a principal; to lift a restriction
    // entirely, delete the row (delete_principal_endpoint_grant), don't
    // set an empty list here. Refuses (Error) an empty allowed_models_json
    // or an unknown endpoint_id.
    [[nodiscard]] std::expected<void, Error> set_principal_endpoint_grant(
        Database& db, const PrincipalEndpointGrantDraft& draft, const PrincipalEndpointGrantProvenance& provenance);

    // nullopt = unrestricted (no row) — this IS the common case, not an
    // error.
    [[nodiscard]] std::expected<std::optional<PrincipalEndpointGrantRow>, Error> find_principal_endpoint_grant(
        Database& db, std::int64_t principal_id, std::string_view endpoint_id);

    // Every grant for one endpoint, ordered by principal_id — the admin
    // Access & Limits tab's own listing.
    [[nodiscard]] std::expected<std::vector<PrincipalEndpointGrantRow>, Error> list_grants_for_endpoint(
        Database& db, std::string_view endpoint_id);

    // Removes the restriction — the principal becomes unrestricted again.
    // Returns false (not an error) when no grant existed.
    [[nodiscard]] std::expected<bool, Error> delete_principal_endpoint_grant(
        Database& db, std::int64_t principal_id, std::string_view endpoint_id);
} // namespace kaarne::Storage
