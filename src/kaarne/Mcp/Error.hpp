// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// Not renamed, on purpose: this is not a duplicate of kaarne::Error to merge away — it EXTENDS the
// root type with JSON-RPC error codes and factory functions. The root
// kaarne::Error stays library-agnostic forever (no third-party includes in
// its header, ever); merging protocol codes upward into it would violate
// that invariant itself, so the duplicate basename is deliberate, not an
// oversight.

#include "kaarne/Error.hpp"

#include <string>
#include <utility>

namespace kaarne::Mcp
{
    // Standard JSON-RPC 2.0 reserved error codes. Only meaningful within
    // this module — a Parsing/ failure has no "method not found" concept,
    // for example. Mcp/ tool handlers translate errors from other modules
    // into these codes at the boundary (see Server::handle_tools_call).
    namespace ErrorCode
    {
        constexpr int ParseError = -32700;
        constexpr int InvalidRequest = -32600;
        constexpr int MethodNotFound = -32601;
        constexpr int InvalidParams = -32602;
        constexpr int InternalError = -32603;

        // Not a JSON-RPC reserved code — implementation-defined range
        // (suggested for role enforcement and adopted as-is). Maps to HTTP 403 in HttpServer.cpp's POST /mcp
        // handler; the stdio transport has no HTTP status to map to, so it
        // stays a plain JSON-RPC error there like every other code above.
        constexpr int Forbidden = -32003;

        // The ingest routes (negotiate/blob/commit) are plain
        // REST, not JSON-RPC, but reuse kaarne::Error/std::expected the same
        // way every other module does rather than inventing a second error
        // type — see HttpServer.cpp's ingest_error_status, the one place
        // that maps this whole namespace to an HTTP status for those
        // routes specifically. "An unknown or expired session id" is its
        // own code, not folded into InvalidParams, because it maps to 404
        // (absence), not 400 (a malformed request) — same "absence is a
        // distinct answer from malformed" distinction the rest of Storage/
        // already draws (e.g. find_repo_id's nullopt).
        constexpr int NotFound = -32004;

        // The per-blob size cap (32 MB) — maps to HTTP
        // 413, distinct from the server-wide set_payload_max_length cap
        // (100 MB) POST /mcp itself already enforces
        // at the httplib layer. One blob deliberately gets a tighter cap
        // than the general request-body ceiling.
        constexpr int PayloadTooLarge = -32005;
    } // namespace ErrorCode

    namespace detail
    {
        // The one place that builds a bare Error{} from a code + message —
        // every named factory below delegates here instead of repeating the
        // aggregate shape.
        [[nodiscard]] inline Error make_error(int code, std::string message)
        {
            return Error{.code = code, .message = std::move(message)};
        }
    } // namespace detail

    [[nodiscard]] inline Error make_parse_error(std::string message)
    {
        return detail::make_error(ErrorCode::ParseError, std::move(message));
    }

    [[nodiscard]] inline Error make_invalid_request(std::string message)
    {
        return detail::make_error(ErrorCode::InvalidRequest, std::move(message));
    }

    [[nodiscard]] inline Error make_method_not_found(std::string method)
    {
        return detail::make_error(ErrorCode::MethodNotFound, "unknown method: " + method);
    }

    // Distinct from make_method_not_found: this is a tools/call naming a
    // tool that doesn't exist, not a JSON-RPC method lookup failure. Same
    // reserved error code (-32601 has no more specific "tool not found"
    // equivalent in the spec), deliberately different message wording.
    [[nodiscard]] inline Error make_tool_not_found(std::string tool_name)
    {
        return detail::make_error(ErrorCode::MethodNotFound, "unknown tool: " + tool_name);
    }

    [[nodiscard]] inline Error make_invalid_params(std::string message)
    {
        return detail::make_error(ErrorCode::InvalidParams, std::move(message));
    }

    [[nodiscard]] inline Error make_forbidden(std::string message)
    {
        return detail::make_error(ErrorCode::Forbidden, std::move(message));
    }

    [[nodiscard]] inline Error make_internal_error(std::string message)
    {
        return detail::make_error(ErrorCode::InternalError, std::move(message));
    }

    [[nodiscard]] inline Error make_not_found(std::string message)
    {
        return detail::make_error(ErrorCode::NotFound, std::move(message));
    }

    [[nodiscard]] inline Error make_payload_too_large(std::string message)
    {
        return detail::make_error(ErrorCode::PayloadTooLarge, std::move(message));
    }
} // namespace kaarne::Mcp
