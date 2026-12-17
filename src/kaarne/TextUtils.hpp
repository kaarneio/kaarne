// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include <cstddef>
#include <string>
#include <string_view>

namespace kaarne
{
    // A plain std::string::resize(max_bytes)/substr(0, max_bytes) truncates on raw
    // byte count, blind to UTF-8 character boundaries. Any of this
    // codebase's own arbitrary user/model text previews (memory bodies,
    // journal entries, tool_use input dumps, client-log fields) can carry
    // multi-byte characters (prose is full of em-dashes), so a naive cutoff
    // can slice a multi-byte sequence in half, leaving a dangling lead byte.
    // That corrupt string then flows into a later nlohmann::json payload,
    // and json::dump() throws type_error.316 ("invalid UTF-8 byte") the
    // moment it's serialized -- an uncaught exception that crashes the
    // call.
    //
    // Originally private to Mcp/Tools/ToolsOrchestrator.cpp (the first,
    // CONFIRMED-crash site); promoted here — same precedent as
    // path_from_utf8/utf8_string's own move out of GitDiscovery.cpp into
    // this file (Utf8Path.hpp) — so every other truncation site across
    // Mcp/Tools and Mcp/ApiRoutes.cpp can share ONE implementation instead
    // of each growing its own copy.
    //
    // Walks backward from the byte cutoff past any UTF-8 continuation bytes
    // (top two bits `10`) to land on the nearest safe character boundary
    // instead. Takes a string_view and returns a NEW string (never mutates
    // `s`), so it fits both calling shapes at existing call sites:
    //   - "truncate in place": `body = truncate_utf8_safe(body, keep);`
    //   - "excerpt into a new string": `auto excerpt = truncate_utf8_safe(body, 160);`
    [[nodiscard]] std::string truncate_utf8_safe(std::string_view s, std::size_t max_bytes);
} // namespace kaarne
