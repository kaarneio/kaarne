// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// v40: the third
// of the Four Layers -- Credential answers AS WHOM / who pays, split
// entirely from Endpoint (WHERE). Supersedes v38's single
// credential_ref-per-endpoint column, which structurally couldn't say
// "your subscription, a teammate's API key, same endpoint" -- a real
// table, any number of rows per endpoint, scoped per-principal or
// instance-wide.
//
// This store never touches a secret VALUE -- same split ApiRoutes.cpp's
// endpoint routes already use (Storage builds the row, the caller writes
// the actual secret to Providers::LocalSecretStore separately, keyed by
// credential_id for a 'server_held' row). A 'machine_local' row's `ref`
// column IS the whole answer (an "env:NAME"/"file:PATH" pointer,
// resolved wherever the harness actually spawns) -- no secret ever sits
// anywhere Storage can see. Storage stays JSON-free; ApiRoutes.cpp shapes
// the wire, same split as every other store in this directory.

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
    // `storage_kind` is the custody split itself -- the schema's own CHECK
    // constraint enforces exactly these two values. `principal_id`
    // nullopt = instance-wide (a shared credential anyone's default may
    // select); set = a personal BYOK/subscription ref, or an
    // admin-assigned grant scoped to that one principal (the raw value is
    // never shown back to them -- see ApiRoutes.cpp's own comment on why).
    struct CredentialRow
    {
        std::string credential_id;
        std::string endpoint_id;
        std::optional<std::int64_t> principal_id;
        std::string storage_kind; // server_held | machine_local
        std::string ref;          // machine_local only: "env:NAME" | "file:PATH"; empty for server_held
        std::string label;
        bool server_runner_only{};
        // Groups this row into a named pool a
        // principal gets auto-assigned into (CredentialAssignmentStore's
        // job) rather than everyone sharing one key. Empty for every
        // machine_local row and for a standalone server_held row not in
        // any pool.
        std::string credential_pool_id;
        std::optional<std::int64_t> author_id;
        std::string created_at;
        std::string updated_at;
    };

    // Every field a caller may set on create -- `credential_id`/timestamps
    // are assigned by the store itself, never taken from the caller. A
    // 'server_held' draft's `ref` is ignored (always stored empty) --
    // that kind's whole point is the secret living in the server's own
    // secret store keyed by the minted credential_id, not in this column.
    struct CredentialDraft
    {
        std::string endpoint_id;
        std::optional<std::int64_t> principal_id;
        std::string storage_kind;
        std::string ref;
        std::string label;
        bool server_runner_only{};
        std::string credential_pool_id; // empty = not pooled; ignored for machine_local
    };

    // Every field PATCH may change; unset (nullopt) leaves that column
    // untouched -- the same "sparse update" convention RepoStore's PATCH
    // handlers use. `storage_kind` is deliberately NOT patchable: a
    // credential switching custody tiers after creation is a new grant,
    // not an edit (same reasoning as an endpoint's kind never having been
    // patchable back when that column existed).
    struct CredentialUpdate
    {
        std::optional<std::string> ref;
        std::optional<std::string> label;
        std::optional<bool> server_runner_only;
        // Set to clear back to "not pooled" — same "empty string means
        // NULL" convention `ref` itself already uses on this struct.
        std::optional<std::string> credential_pool_id;
    };

    struct CredentialProvenance
    {
        std::optional<std::int64_t> author_id;
    };

    // Refuses (Error) an empty endpoint_id that doesn't resolve to a real
    // endpoint, a storage_kind outside {server_held, machine_local}, an
    // empty label, or a machine_local draft with an empty/untyped `ref`
    // (must start with "env:" or "file:" -- the typed-ref vocabulary).
    // Returns the minted credential_id.
    [[nodiscard]] std::expected<std::string, Error> create_credential(
        Database& db, const CredentialDraft& draft, const CredentialProvenance& provenance);

    // Every credential for one endpoint, ordered by label. Empty (not an
    // error) for an endpoint with none, or an unknown endpoint_id --
    // callers that need "no credentials" distinguished from "no such
    // endpoint" resolve the endpoint first via find_endpoint, same
    // pattern EndpointStore's own list_endpoint_presets uses.
    [[nodiscard]] std::expected<std::vector<CredentialRow>, Error> list_credentials_for_endpoint(
        Database& db, std::string_view endpoint_id);

    // nullopt = no such credential -- same "not found, not leaked"
    // discipline as find_endpoint.
    [[nodiscard]] std::expected<std::optional<CredentialRow>, Error> find_credential(
        Database& db, std::string_view credential_id);

    // Returns false (not an error) for a credential_id that doesn't exist.
    [[nodiscard]] std::expected<bool, Error> update_credential(
        Database& db, std::string_view credential_id, const CredentialUpdate& update);

    [[nodiscard]] std::expected<bool, Error> delete_credential(Database& db, std::string_view credential_id);
} // namespace kaarne::Storage
