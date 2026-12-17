// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include "kaarne/Error.hpp"
#include "kaarne/Mcp/Error.hpp"

#include <cstddef>
#include <expected>
#include <nlohmann/json_fwd.hpp>
#include <string>
#include <string_view>
#include <utility>

// The two helpers minted in Server.cpp ahead
// of the Tools/ split, now living where every tool file can reach them
// without depending on Server at all.
namespace kaarne::Mcp::Tools
{
    // The named `.transform_error` wrapper that used to be hand-rolled 16
    // times in Server.cpp, each re-typing the same three lines (set .code
    // to InvalidParams, overwrite .message, return error) around a
    // require_field/optional_field call.
    template <typename T>
    [[nodiscard]] std::expected<T, Error> invalid_params(std::expected<T, Error> result, std::string message)
    {
        return std::move(result).transform_error([msg = std::move(message)](Error error) mutable {
            error.code = ErrorCode::InvalidParams;
            error.message = std::move(msg);
            return error;
        });
    }

    // One-argument overload: remaps `.code` only, keeping require_field's
    // own generated message (distinguishes "missing" from "wrong type"
    // more informatively than one fixed string could) — handle_tools_call's
    // own tool-name lookup is the one call site that wants this instead of
    // a fixed message.
    template <typename T>
    [[nodiscard]] std::expected<T, Error> invalid_params(std::expected<T, Error> result)
    {
        return std::move(result).transform_error([](Error error) {
            error.code = ErrorCode::InvalidParams;
            return error;
        });
    }

    // The MCP tool-call response envelope: `{content: [{type: "text",
    // text}], structuredContent?, isError: false}`. The text-only overload
    // omits `structuredContent` from the envelope entirely (ping's own
    // shape — the one handler with no structured payload at all); every
    // other call site uses the two-argument form. Two overloads rather
    // than one function with a defaulted `nlohmann::json{}` parameter
    // deliberately — a default argument's expression is parsed where the
    // function is DECLARED, which would need the complete nlohmann::json
    // type right here in a json_fwd-only header; both overloads are
    // defined in ToolHelpers.cpp instead, where the real
    // <nlohmann/json.hpp> is visible (see json_test.cpp's own
    // include-order comment for the same underlying hazard).
    [[nodiscard]] nlohmann::json tool_result(std::string text);
    [[nodiscard]] nlohmann::json tool_result(std::string text, nlohmann::json structured);

    // Note hygiene. A `work update note` or an
    // `orchestrator report summary` longer than this is still stored in
    // full (no truncation, no refusal); the RESPONSE just carries a
    // warnings[] entry asking for a delta note. Leads re-read these notes
    // on every poll, so a 5 KB note restating the task history costs far
    // more than the one write that produced it.
    inline constexpr std::size_t kNoteSizeWarnBytes = 2048;

    // "note is N bytes (> 2 KB): write the delta since the last note,
    // evidence by path" (with `label` in place of "note") when `text` is
    // strictly longer than kNoteSizeWarnBytes; empty string otherwise.
    [[nodiscard]] std::string note_size_warning(std::string_view label, std::string_view text);

    // Appends `warning` to `result`'s structuredContent.warnings[] (created
    // if absent; structuredContent itself created if the envelope has none)
    // and as a "warning: …" line on the text content. No-op for an empty
    // `warning`, so callers can pass note_size_warning's result straight in.
    void append_result_warning(nlohmann::json& result, const std::string& warning);
} // namespace kaarne::Mcp::Tools
