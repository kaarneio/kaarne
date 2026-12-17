// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include "kaarne/Mcp/Error.hpp"

// The one Kaarne header that includes the full <nlohmann/json.hpp>, and the
// only one that should. Request/Response hold `nlohmann::json` members by
// value, so a forward declaration genuinely cannot work here — std::optional
// and by-value members both require a complete type. That's appropriate: this
// is the JSON-RPC wire layer, so JSON is part of its interface, not an
// implementation detail leaking through it. Every other Kaarne header stays on
// kaarne/Error.hpp (JSON-free) or <nlohmann/json_fwd.hpp> (kaarne/Json.hpp's
// templates).
#include <nlohmann/json.hpp>

#include <expected>
#include <optional>
#include <string>
#include <string_view>

namespace kaarne::Mcp
{
    // A JSON-RPC 2.0 request. `id` is JSON null when the message is a
    // notification (no `id` key present in the wire message, or an explicit
    // null) — the caller doesn't want a reply either way.
    struct Request
    {
        std::string method;
        nlohmann::json params;
        nlohmann::json id;

        [[nodiscard]] bool is_notification() const
        {
            return id.is_null();
        }

        // Parses a single line of wire input. Construction can fail (malformed
        // JSON, missing `method`), so this is a factory returning expected
        // rather than a throwing constructor.
        static std::expected<Request, Error> parse(std::string_view raw_line);
    };

    // A JSON-RPC 2.0 response — success (`result`) or failure (`error`),
    // never both, per spec.
    struct Response
    {
        nlohmann::json id;
        std::optional<nlohmann::json> result;
        std::optional<Error> error;

        static Response success(nlohmann::json id, nlohmann::json result);
        static Response failure(nlohmann::json id, Error error);

        [[nodiscard]] nlohmann::json to_json() const;
    };
} // namespace kaarne::Mcp
