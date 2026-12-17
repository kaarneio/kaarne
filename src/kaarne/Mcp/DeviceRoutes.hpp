// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The ONE table of /api routes a device token may reach (a device per
// member: messages must reach the correct principal, and an admin can always
// see all), and the pure matcher over it. Exported (not file-local to
// ApiRoutes.cpp) so the KAARNE_LAN_SCOPE
// pre-routing check reuses the same rows instead of a second copy.
//
// A device token acts as exactly one member (device_token.principal_id). On
// a route in this table it gets what that member's own principal token gets,
// minus the device-only narrowing named by the row's `filter` -- never more.
// Every other /api route answers 403 device_scope before its handler runs
// (Server::authenticate_api_bearer). The role checks inside the handlers
// (require_admin on the question PATCH, the launch and the messages route)
// stay as they are.
//
// Pure: no I/O, no httplib, no Storage. Matching is on (method, decoded
// path) alone, the same inputs a pre-routing check has.

#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

namespace kaarne::Mcp
{
    // What the request handler (or the authed wrapper) narrows for a device
    // token on that route, beyond the route's own existing rules.
    enum class DeviceRouteFilter : std::uint8_t
    {
        None,               // the route's existing rule is the whole answer (inbox, feed, dismiss)
        AddDeviceField,     // GET /api/me: adds device {id, label, expiresAt}
        MemberWorkspaces,   // a non-admin member's device sees only their membership workspaces
        QuestionRulingBody, // PATCH question: only answer / chosen_option / chosen_proposal_id
        AskAiLaunch,        // POST /api/agent-sessions: the launch is built server-side
        ThreadOrOwnSession, // POST .../messages: a visible thread of :id, or :id launched by this device
        OwnLaunchedSession, // GET agent-sessions/:id/events|/transcript|/permission-requests, POST :id/resume: launched by this device only
        DeviceSelf,         // GET /api/devices/self, POST /api/devices/self/forget
        TaskStatusNoteBody, // PATCH task: only status / note; a task of a workspace outside the member's is 404
        VisibleSession,     // GET agent-sessions/:id: admin all; a member only their workspaces' sessions
                            // (or one this device launched); anything else 404, the same answer as an unknown id
    };

    struct DeviceRouteRule
    {
        std::string_view method;  // "GET" / "POST" / "PATCH"
        std::string_view pattern; // "/"-separated; a ":name" segment matches one non-empty segment
        DeviceRouteFilter filter;
        // A literal that a ":name" segment of this pattern must NOT match,
        // because a sibling route with that literal is registered first and
        // would otherwise be reached through this row (GET
        // /api/agent-sessions/worktrees vs GET /api/agent-sessions/:id).
        // Empty = none.
        std::string_view reserved_segment = {};
    };

    // The allowlist (including the VisibleSession widening of row 10's GET /:id).
    [[nodiscard]] std::span<const DeviceRouteRule> device_route_allowlist();

    // The matching row's filter, or nullopt = not on the allowlist (403
    // device_scope). `path` is the decoded request path without the query.
    [[nodiscard]] std::optional<DeviceRouteFilter> match_device_route(std::string_view method, std::string_view path);

    // Pairing codes: 8 characters from an alphabet with
    // no look-alikes (no 0/O, 1/I/L, 5/S, 2/Z, 8/B), valid 5 minutes, single
    // use, one active at a time, memory only. The alphabet is the phone
    // page's own (web/api.js MOCK_CODE_ALPHABET): no 0/O, 1/I/L. The
    // server compares after the page's normalizeCode rule (drop spaces and
    // '-', upper-case), so a code typed in lower case or in groups matches.
    inline constexpr std::string_view kPairingCodeAlphabet = "ABCDEFGHJKMNPQRSTUVWXYZ23456789";
    inline constexpr std::size_t kPairingCodeLength = 8;
    inline constexpr std::int64_t kPairingCodeLifetimeSeconds = 300;
} // namespace kaarne::Mcp
