// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The FakeProcess seam behind AgentProcess::spawn.
//
// Every spawn in the orchestrator/session layer goes through
// AgentProcess::spawn (AgentSessionRegistry start/restart, the build tool's
// job spawn, Worktree's run_git / cache_stats / sccache server checks), and
// every consumer (ApiRoutes, ToolsOrchestrator, the drain/reap tick) talks to
// the resulting AgentProcess. So the seam sits at exactly one place: when a
// TEST has installed a spawn hook, AgentProcess::spawn asks it first. The
// hook either
//   - returns std::nullopt: not mine -- the real spawn runs unchanged
//     (a test that fakes the harness but runs real git in a scratch repo);
//   - returns a ProcessBackend: the AgentProcess handed back delegates
//     read_output / read_error / output_closed / write_input / close_input /
//     status / has_root_exited / kill / interrupt / wait to it, never creates a process, pipe, job
//     object or reader thread, and reports pid() == nullopt (so no fake can
//     ever be recorded as agent_session.os_pid and reach a pid-based kill);
//   - returns an Error: spawn() fails with it (a scripted spawn failure).
// With no hook installed (production, and every test that does not opt in)
// spawn() is unchanged: the only cost is one relaxed atomic load.
//
// The test-side implementation (FakeProcess, the fail-closed RAII
// FakeProcessSpawner) lives in tests/support/FakeProcess.hpp. The raw
// CreateProcessW sites outside AgentProcess (DaemonControl --detach,
// Terminal, HarnessProbe, GitDiscovery) are deliberately not
// behind this seam.

#include "kaarne/Error.hpp"
#include "kaarne/Orchestrator/ProcessSupervisor.hpp"

#include <chrono>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace kaarne::Orchestrator
{
    class SessionHarness;

    // AgentProcess::spawn's arguments, as the hook sees them.
    struct SpawnRequest
    {
        std::string command_line;
        std::filesystem::path working_dir;
        std::vector<std::pair<std::string, std::string>> env_overrides;
        std::string session_id_for_log;
        bool supports_control_request_interrupt = false;
        std::vector<std::string> env_removals;
        // Stderr drained separately into
        // read_error() instead of merged into read_output().
        bool separate_stderr = false;
        // An explicit protocol adapter (SessionHarness.hpp) for
        // interrupt correlation; empty = the legacy flag above decides. A
        // backend that honours it writes begin_interrupt()'s frame and feeds
        // its stdout through observe_control_output().
        std::shared_ptr<SessionHarness> control_harness;
        // The priority the child
        // is created at (Platform::CommandSpec::priority) -- what a test
        // asserts a browser-scope webtest launch asked for.
        Platform::ProcessPriority priority = Platform::ProcessPriority::normal;
        // The commit limit the child's
        // tree was asked to run under (Platform::CommandSpec::memory_limit) --
        // what a test asserts a web test step asked for, and that every other
        // spawn (agent harness, C++ build, kaarne_tests) asked for none.
        Platform::ProcessMemoryLimit memory_limit;
    };

    // One fake child, standing behind an AgentProcess. Same contracts as the
    // AgentProcess methods of the same name (ProcessSupervisor.hpp); called
    // from any thread, so an implementation synchronizes itself.
    class ProcessBackend
    {
    public:
        virtual ~ProcessBackend() = default;
        [[nodiscard]] virtual std::string read_output(std::optional<std::size_t> max_bytes) = 0;
        // Stderr captured under separate_stderr
        // (empty otherwise), and stdout transport EOF -- true once no more
        // stdout bytes can arrive, even while the child is still alive.
        [[nodiscard]] virtual std::string read_error() = 0;
        [[nodiscard]] virtual bool output_closed() = 0;
        // One whole frame at a time; contending callers wait.
        // `deadline` (steady_clock, the Clock seam's TimePoint) bounds the
        // wait AND the write; expiry closes stdin permanently and fails
        // every waiter -- a partial frame is never followed by another.
        [[nodiscard]] virtual std::expected<void, Error> write_input(
            const std::string& text, std::optional<std::chrono::steady_clock::time_point> deadline) = 0;
        [[nodiscard]] virtual std::expected<void, Error> close_input() = 0;
        [[nodiscard]] virtual ProcessStatus status() = 0;
        [[nodiscard]] virtual bool has_root_exited() = 0;
        virtual void kill() = 0;
        [[nodiscard]] virtual std::expected<InterruptOutcome, Error> interrupt(InterruptFallback fallback) = 0;
        [[nodiscard]] virtual std::optional<int> wait(std::optional<int> timeout_ms) = 0;
        // The replay cursor of a backend
        // with a spool behind it (the agent host): the absolute offset just
        // after the last byte read_output() has returned, and the "bytes
        // below this are persisted elsewhere" acknowledgement. Defaulted, so
        // every fake compiles unchanged: no cursor, and ack is a no-op.
        [[nodiscard]] virtual std::optional<std::uint64_t> delivered_offset() { return std::nullopt; }
        virtual void ack(std::uint64_t offset) { (void)offset; }
        // The fake's own job memory record (peaks, limit,
        // hits) for AgentProcess::memory_usage(). Defaulted: a fake that does
        // not script one reports an unsupported (unmeasured) tree.
        [[nodiscard]] virtual JobMemoryUsage memory_usage() { return {}; }
    };

    using SpawnHookResult = std::optional<std::expected<std::shared_ptr<ProcessBackend>, Error>>;
    using ProcessSpawnHook = std::function<SpawnHookResult(const SpawnRequest&)>;

    // Installs `hook` (an empty function = no hook) and returns the one it
    // replaced, so an RAII owner can restore it. Test-only: no production
    // caller.
    ProcessSpawnHook exchange_process_spawn_hook_for_test(ProcessSpawnHook hook);

    namespace detail
    {
        // AgentProcess::spawn's own call: std::nullopt when no hook is
        // installed or the hook passed on this request.
        [[nodiscard]] SpawnHookResult try_spawn_via_hook(const SpawnRequest& request);
    } // namespace detail
} // namespace kaarne::Orchestrator
