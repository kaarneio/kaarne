// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The shared-DB bus a spawned session's
// permission_prompt MCP tool call (the WRITER, running inside a nested
// per-session kaarne.exe) and the dashboard's approve/deny API route (the
// READER/decider, running inside kaarned) coordinate through, since a
// sqlite file is the only thing those two PROCESSES actually share (see
// Schema.cpp's own agent_permission_request comment for the full
// reasoning, including why session_id is intentionally not FK-constrained
// — same convention as agent_transcript_event).
//
// The lifecycle: create_permission_request writes one 'pending' row and
// hands back its request_id; the tool call then POLLS get_permission_request
// on that id until status stops being 'pending' (no
// timeout, matches the CLI's own indefinite wait for a human). Meanwhile
// the dashboard lists pending rows for a session (list_permission_requests)
// and answers one via decide_permission_request, which only succeeds while
// the row is STILL 'pending' — a second decision on an already-decided row
// is refused (false), not silently overwritten, so a double-click or a
// race between two dashboard tabs can't flip a decision after the tool
// call already acted on the first one.

#include "kaarne/Error.hpp"
#include "kaarne/Storage/Database.hpp"

#include <cstddef>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace kaarne::Storage
{
    struct AgentPermissionRequestRow
    {
        std::string request_id;
        std::string session_id;
        std::string tool_name;
        std::string tool_input; // opaque JSON text — this table never queries into it
        std::string tool_use_id;
        std::string status; // "pending" | "allow" | "deny"
        std::optional<std::string> message; // the deny reason; always nullopt for "allow"/"pending"
        std::string created_at;
        std::optional<std::string> decided_at; // nullopt while "pending"
        // The input a human
        // EDITED before allowing, as opaque JSON text; nullopt for every
        // unedited decision (and always for "deny"/"pending"). The
        // permission_prompt tool returns it as Claude Code's updatedInput
        // instead of tool_input, and Claude is NOT told the input changed —
        // so this column, next to tool_input, IS the audit trail.
        std::optional<std::string> updated_input;
    };

    // The largest edited input (its serialized JSON, in bytes)
    // decide_permission_request accepts — 64 KiB. A Bash command or an Edit
    // body is far below it; the bound keeps the row, the poll read and the
    // transcript note small. The decide route answers 400 above it.
    inline constexpr std::size_t kMaxPermissionUpdatedInputBytes = 64 * 1024;

    // Refuses an empty session_id/tool_name/tool_use_id (tool_input MAY be
    // empty — "{}" is the honest shape for a tool call with no arguments,
    // not something to special-case).
    [[nodiscard]] std::expected<std::string, Error> create_permission_request(
        Database& db, std::string_view session_id, std::string_view tool_name, std::string_view tool_input,
        std::string_view tool_use_id);

    // nullopt for a request_id nothing was ever created under — the poll
    // loop's own signal that the row it's waiting on doesn't exist (a
    // caller bug, not a real "not decided yet" state, which is a real row
    // still reading status="pending").
    [[nodiscard]] std::expected<std::optional<AgentPermissionRequestRow>, Error> get_permission_request(
        Database& db, std::string_view request_id);

    // Every row for `session_id`, newest first — the dashboard's own
    // "what's waiting on me" read. `status_filter` narrows to exactly one
    // status (e.g. "pending" for the badge/approve-deny block); nullopt
    // returns the session's full history, decided rows included, so a
    // transcript replay can still show how a past request was answered.
    [[nodiscard]] std::expected<std::vector<AgentPermissionRequestRow>, Error> list_permission_requests(
        Database& db, std::string_view session_id, std::optional<std::string_view> status_filter = std::nullopt);

    // Sets a still-'pending' row's status to "allow" or "deny" (any other
    // value is refused as a caller error, not written) plus `message`
    // and decided_at. Returns false — NOT an error — for a request_id that
    // doesn't exist, or one that's already been decided; both mean this
    // call had no effect, same "false means nothing happened" convention
    // as RepoStore::set_repo_label.
    //
    // `updated_input`: the human-edited input, stored
    // verbatim; valid only with "allow" and at most
    // kMaxPermissionUpdatedInputBytes — either violation is a caller error,
    // nothing is written. nullopt = an unedited decision (column NULL).
    [[nodiscard]] std::expected<bool, Error> decide_permission_request(
        Database& db, std::string_view request_id, std::string_view status, std::optional<std::string_view> message,
        std::optional<std::string_view> updated_input = std::nullopt);
} // namespace kaarne::Storage
