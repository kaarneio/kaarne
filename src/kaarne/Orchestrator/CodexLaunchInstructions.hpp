// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// How a Codex session is
// launched and resumed: the app-server command line, the mapping of the instruction resolver
// onto thread/start|resume fields, and the resume-handle
// guard. Header-only, no I/O: every route (ApiRoutes launch/resume/
// interrupt-respawn, the MCP launch tool, the daemon process proxy) builds
// its CodexThreadOptions through these so they cannot drift apart.

#include "kaarne/Orchestrator/CodexHarness.hpp"
#include "kaarne/Orchestrator/CodexModels.hpp"
#include "kaarne/Orchestrator/HarnessRegistry.hpp"
#include "kaarne/Orchestrator/LaunchInstructions.hpp"
#include "kaarne/Platform/Process.hpp"

#include <optional>
#include <string>
#include <string_view>

namespace kaarne::Orchestrator
{
    // AgentProcess uses CreateProcessW directly on Windows. The npm Codex
    // install exposes codex.cmd, which needs cmd.exe to run; cmd resolves it
    // through PATH/PATHEXT. Keep the app-server transport explicit so stdout
    // belongs solely to its newline-delimited protocol (the session is
    // spawned with separate_stderr=true: stderr is diagnostics only).
    // The argv, with the cmd.exe shim as
    // its host (Platform::CommandHost::windows_cmd_shim -- Windows:
    // `cmd.exe /d /s /c "codex app-server --listen stdio://"`, POSIX: the
    // program directly).
    [[nodiscard]] inline Platform::CommandSpec codex_app_server_command_spec()
    {
        Platform::CommandSpec spec;
        spec.program = "codex";
        spec.host = Platform::CommandHost::windows_cmd_shim;
        spec.args = {"app-server", "--listen", "stdio://"};
        return spec;
    }

    // The same line as one string for the string spawn paths (the agent
    // session registry, the model/list probe): byte-identical to the
    // hand-written per-OS literals it replaced (every word is sh-safe, so
    // POSIX stays `codex app-server --listen stdio://`).
    [[nodiscard]] inline std::string codex_app_server_command_line()
    {
        return Platform::native_command_line(codex_app_server_command_spec());
    }

    // Resolve once per process start/resume. Empty components omit the
    // app-server field, preserving Codex's own base/developer defaults.
    inline void set_codex_launch_instructions(CodexThreadOptions& options, InstructionMode mode,
                                              std::string_view endpoint_base, std::string_view role,
                                              std::string_view launch_context = {})
    {
        const auto resolved = resolve_launch_instructions(mode, endpoint_base, role, launch_context);
        options.base_instructions = resolved.base.empty() ? std::nullopt : std::optional(resolved.base);
        options.developer_instructions =
            resolved.developer.empty() ? std::nullopt : std::optional(resolved.developer);
    }

    // Same mapping for a caller that already resolved the instructions (the
    // respawn paths re-resolve a row's persisted mode/context once and feed
    // both harnesses from the one result).
    inline void set_codex_launch_instructions(CodexThreadOptions& options, const ResolvedLaunchInstructions& resolved)
    {
        options.base_instructions = resolved.base.empty() ? std::nullopt : std::optional(resolved.base);
        options.developer_instructions =
            resolved.developer.empty() ? std::nullopt : std::optional(resolved.developer);
    }

    // The resume handle for a Codex thread/resume. A row's
    // external_session_id is a Codex thread id ONLY when the row was saved
    // under the codex harness; a Claude session id (legacy "claude-code",
    // "claude_code", empty = claude) is never reinterpreted as a thread, and
    // an empty id resumes nothing. std::nullopt = nothing to resume: callers
    // refuse the resume rather than silently starting a fresh thread.
    [[nodiscard]] inline std::optional<std::string> codex_resume_thread_id(
        std::string_view saved_harness, std::string_view external_session_id)
    {
        const auto normalized = normalize_harness_key(saved_harness);
        if (!normalized || *normalized != "codex" || external_session_id.empty())
        {
            return std::nullopt;
        }
        return std::string(external_session_id);
    }

    // The one place a route turns its already-resolved launch facts into
    // thread options. `cwd` is the process working directory (the daemon
    // proxy re-derives it from its own workingDir, never a second value off
    // the wire). Sandbox/approval come from `policy` (the configured
    // policy, CodexModels.hpp's precedence); a default-constructed policy is the
    // protocol core's safe default (read-only / never). Approval REQUEST
    // handling is still the bridge's, not this function's.
    [[nodiscard]] inline CodexThreadOptions make_codex_thread_options(std::string cwd, std::string client_version,
        std::string_view model, const ResolvedLaunchInstructions& instructions,
        std::optional<std::string> resume_thread_id = std::nullopt, const CodexLaunchPolicy& policy = CodexLaunchPolicy{},
        std::string_view effort = {})
    {
        CodexThreadOptions options;
        options.cwd = std::move(cwd);
        options.client_version = std::move(client_version);
        if (!model.empty())
        {
            options.model = std::string(model);
        }
        // A Kaarne effort with a Codex counterpart rides every
        // turn/start; anything else is omitted here (the validator refuses it
        // pre-spawn, so this is defence in depth, never a guess).
        if (!effort.empty())
        {
            // The model's advertised levels (the probe that resolved
            // `model` filled the cache), else the fixed fallback list.
            const auto advertised = codex_advertised_efforts(model);
            options.effort = codex_reasoning_effort(effort, advertised ? &*advertised : nullptr);
        }
        set_codex_launch_instructions(options, instructions);
        options.resume_thread_id = std::move(resume_thread_id);
        options.approval_policy = policy.approval_policy;
        options.sandbox = policy.sandbox;
        // Every production launch asks the app-server once, after Ready,
        // whether the managed `kaarne` MCP server is loaded (best-effort, see CodexThreadOptions).
        options.request_mcp_status = true;
        return options;
    }
} // namespace kaarne::Orchestrator
