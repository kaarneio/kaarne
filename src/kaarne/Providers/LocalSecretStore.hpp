// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// An endpoint's "inline" credential is
// per-machine local config, never the shared vault DB — a runner spawns
// with tokens on its own disk; endpoints sync globally via
// Storage::EndpointStore, secrets never enter it. This is that per-machine
// disk store: one small JSON file, keyed by endpoint_id, holding the raw
// token text for whichever endpoints THIS machine's kaarned has been given a
// token for. Genuinely local — nothing here is ever read by another
// machine's kaarned, and the file path itself is a caller-supplied argument,
// never resolved from the shared database.
//
// Deliberately NOT a Storage:: type: it never touches the sqlite connection,
// and living in Providers/ keeps it next to AiConfig.hpp/OllamaClient.hpp —
// the same shared AI-provider core module.

#include "kaarne/Error.hpp"

#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>

namespace kaarne::Providers
{
    // Stateless on purpose (no cached in-memory map, no constructor beyond
    // holding `path`) — every call re-reads/re-writes the file. A provider
    // settings page issues at most a handful of these calls per request, so
    // the extra disk round-trip costs nothing next to the value of never
    // having a second source of truth to keep in sync with the file. `path`
    // is never created implicitly by merely constructing this — only
    // set_token's first real write creates it (and its parent directory).
    struct LocalSecretStore
    {
        std::filesystem::path path;

        [[nodiscard]] std::expected<bool, Error> has_token(std::string_view provider_id) const;

        // nullopt when no token is on file for this provider_id (never
        // distinguished from "file doesn't exist yet" — both honestly mean
        // "this machine holds no token for it").
        [[nodiscard]] std::expected<std::optional<std::string>, Error> token(std::string_view provider_id) const;

        [[nodiscard]] std::expected<void, Error> set_token(std::string_view provider_id, std::string_view token) const;

        // Idempotent: clearing a provider_id that never had a token is not
        // an error.
        [[nodiscard]] std::expected<void, Error> clear_token(std::string_view provider_id) const;
    };
} // namespace kaarne::Providers
