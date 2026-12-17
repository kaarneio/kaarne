// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The connection-probe's harness half: "harness -> CLI
// version/auth check". Ollama's own probe (list_models(), OllamaClient.hpp) hits an
// HTTP endpoint directly; a harness provider (Claude Code, or any future
// second harness behind the same abstraction; the rule is supported
// pair first, hardcoded never) has no endpoint to hit at all, just a CLI
// on PATH, so this runs `<command> --version` and reports back whatever it
// printed.

#include "kaarne/Error.hpp"

#include <expected>
#include <string>
#include <string_view>

namespace kaarne::Providers
{
    struct HarnessProbeResult
    {
        bool ok{};
        std::string message; // the CLI's own --version output (trimmed), or a short failure reason
    };

    // Runs `command --version` with a bounded wall-clock timeout
    // (kHarnessProbeTimeoutMs) so a hung or interactively-prompting CLI
    // can never block the caller indefinitely — ApiRoutes.cpp's `authed`
    // wrapper holds the whole-server db_ serialization lock for the
    // duration of a route handler (Server.hpp's own dispatch_mutex_
    // comment), so an unbounded child process here would stall every other
    // /api and MCP call on the server, not just this one request. A
    // process that's still running when the timeout elapses is killed
    // (best-effort) and reported as a failure, never left orphaned in the
    // background. Windows-only for now, the same
    // scoping Kaarne's own AgentProcess primitive uses elsewhere — POSIX is
    // a real follow-up.
    [[nodiscard]] std::expected<HarnessProbeResult, Error> probe_harness_cli(std::string_view command);
} // namespace kaarne::Providers
