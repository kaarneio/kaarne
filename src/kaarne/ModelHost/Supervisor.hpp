// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// ModelServerSupervisor: keeps ONE model-server child (ollama or llama-server)
// up with the desired context, watches its health, restarts it with a bounded
// backoff, and stops only the child it started.
//
// STATE MACHINE (State below; status().reason says why):
//
//   stopped --start()--> starting (no child yet: the next tick() checks the
//                        port first)
//   [no child, spawn due] port answers -> failed, foreign=true
//                        ("foreign server"): nothing spawned, nothing killed
//                        port free     -> spawn -> starting (spawn error =
//                                         a failure, below)
//   starting --health loading--> loading
//   starting|loading --health ready--> ready
//   starting|loading --no ready within startup_timeout--> kill own child,
//                        failure
//   ready --health not ready unhealthy_threshold times in a row--> kill own
//                        child, failure
//   ready for stable_after--> the consecutive-failure count resets to 0
//   any child state --child exited--> failure
//   failure: consecutive_failures += 1; >= max_consecutive_failures -> failed
//            ("gave up after N consecutive failures: <last>"), no further
//            spawn; else backoff until now + min(backoff_initial x
//            2^(failures-1), backoff_max), then the spawn path above
//            (restarts += 1)
//   any --stop()--> stopped (own child killed, see IDENTITY)
//   failed --start()--> as from stopped, counters reset
//
// THREAD MODEL. No thread of its own: the owner's loop calls tick() (one step
// of the machine; it may block for one health probe's HTTP timeout). start(),
// stop() and status() may be called from any other thread at any time.
//   op_mutex_     guards the lifecycle: the child handle, counters, the
//                 generation number. Held for spawn, reaping, draining output
//                 to the log, and kill + the bounded wait in stop() -- all
//                 bounded -- and NEVER across a health probe.
//   status_mutex_ guards the published Status snapshot only; status() takes
//                 nothing else. Order: op_mutex_ -> status_mutex_, never the
//                 reverse.
// A tick plans under op_mutex_ (marking a probe in flight and capturing the
// generation), runs the probe with no lock held, then applies the result under
// op_mutex_ ONLY if the generation is unchanged. start()/stop() bump the
// generation, so a probe result that lands after a stop (or a stop+start) is
// discarded: stop never waits on a probe and a late "ready" never revives a
// stopped supervisor.
//
// IDENTITY. The child is an Orchestrator::AgentProcess this object spawned
// (so the fake-process seam applies). At spawn its (pid, start token) is
// recorded (Platform::start_token_of_any); before kill() the token is read
// again and a positive mismatch (pid reuse) refuses the kill. kill() acts on
// AgentProcess's own handle and process tree (job/cgroup tracker); nothing is
// ever selected by image name, and a server this object did not start is only
// ever reported (foreign), never adopted or stopped.
//
// SECRETS. desired.api_key never appears in status(), a reason, the log file
// or the echoed command line: reasons and output pass through redact_secret;
// the log stream holds back key-length-1 bytes so a key split across two
// reads is still caught.
//
// LOG. Child stdout+stderr (merged) goes to options.log_path, size-capped:
// past log_cap_bytes the file is rotated to "<log_path>.1" (replacing the
// previous one), so at most 2 x log_cap_bytes are on disk.
//
// DESTRUCTION. ~ModelServerSupervisor() calls stop(), so a running child never
// outlives its supervisor. The owner must have stopped calling tick() (joined
// its loop thread) first -- the destructor does not wait for a concurrent
// tick.

#include "kaarne/Error.hpp"
#include "kaarne/ModelHost/ServerRecipe.hpp"
#include "kaarne/Orchestrator/ClockSeam.hpp"

#include <chrono>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>

namespace kaarne::Orchestrator
{
    class AgentProcess;
}

namespace kaarne::ModelHost
{
    enum class SupervisorState
    {
        stopped,
        starting,
        loading,
        ready,
        backoff,
        failed,
    };

    [[nodiscard]] std::string_view supervisor_state_name(SupervisorState state);

    // What one health probe saw.
    enum class HealthReading
    {
        unreachable, // nothing answered (connection refused / timed out)
        loading,     // a model server answered "loading"
        ready,       // a model server answered healthy
        other,       // something answered, but not a healthy model server (HTTP error, odd body)
    };

    struct ProbeTarget
    {
        ServerKind kind = ServerKind::llama_server;
        std::string base_url; // Recipe::health_base_url
        std::string api_key;  // sent as the bearer token; never logged
    };

    using HealthProbe = std::function<HealthReading(const ProbeTarget&)>;

    // The production probe: LlamaServerClient::health() for llama_server
    // (Ok -> ready, Loading -> loading), OllamaClient::version() for ollama
    // (an answer -> ready). A transport failure is `unreachable`; any other
    // error means something answered: `other`. allow_remote is set because the
    // target is this host's own bind address, never a third party.
    [[nodiscard]] HealthReading default_health_probe(const ProbeTarget& target);

    // Pure: whether a kill of recorded (pid, start token) is allowed given the
    // token the OS reports for that pid now (nullopt = no such process). Only a
    // positive mismatch refuses: a gone pid is a no-op kill of our own handle.
    [[nodiscard]] bool identity_allows_kill(unsigned long long recorded_token, std::optional<unsigned long long> current_token);

    struct SupervisorOptions
    {
        DesiredState desired;
        std::filesystem::path working_dir; // empty = this process's cwd
        std::filesystem::path log_path;    // empty = child output discarded
        std::uint64_t log_cap_bytes = 4ull * 1024 * 1024;
        std::chrono::milliseconds backoff_initial{1000};
        std::chrono::milliseconds backoff_max{60000};
        int max_consecutive_failures = 5;
        std::chrono::milliseconds startup_timeout{std::chrono::minutes(10)};
        std::chrono::milliseconds stable_after{std::chrono::minutes(5)};
        std::chrono::milliseconds health_interval{2000};
        int unhealthy_threshold = 3;
        std::chrono::milliseconds stop_wait{5000};
        HealthProbe probe; // empty = default_health_probe
    };

    struct SupervisorStatus
    {
        SupervisorState state = SupervisorState::stopped;
        std::string reason;          // redacted
        bool foreign = false;        // failed because the port is served by something we did not start
        std::optional<long long> pid; // the child we hold (nullopt: none, or a test fake)
        unsigned long long start_token = 0;
        int spawns = 0;               // children started since construction
        int restarts = 0;             // spawns after a failure (backoff path)
        int consecutive_failures = 0;
        std::optional<int> last_exit_code;
        std::string command_line;     // Recipe::display_command_line (redacted)
        std::string health_base_url;
    };

    class ModelServerSupervisor
    {
    public:
        // Fails only when the desired state does not render (build_recipe).
        [[nodiscard]] static std::expected<std::unique_ptr<ModelServerSupervisor>, Error> create(SupervisorOptions options);

        ~ModelServerSupervisor();
        ModelServerSupervisor(const ModelServerSupervisor&) = delete;
        ModelServerSupervisor& operator=(const ModelServerSupervisor&) = delete;

        // Desired = running. From stopped/failed: counters reset, state
        // starting, the next tick() checks the port and spawns. A no-op while
        // already running/backing off.
        void start();

        // Desired = stopped. Kills the own child (identity-checked) and waits
        // up to stop_wait for it; idempotent. Never waits on a health probe.
        void stop();

        // One step of the state machine at Clock::now(). See the file comment.
        void tick();

        [[nodiscard]] SupervisorStatus status() const;

    private:
        explicit ModelServerSupervisor(SupervisorOptions options, Recipe recipe);

        enum class PlanKind
        {
            none,
            port_check, // no child: probe the port, then spawn if free
            health,     // a child: probe its health
        };
        struct Plan
        {
            PlanKind kind = PlanKind::none;
            std::uint64_t generation = 0;
        };

        [[nodiscard]] Plan plan_locked(Orchestrator::Clock::TimePoint now);
        void apply_port_check_locked(HealthReading reading, Orchestrator::Clock::TimePoint now);
        void apply_health_locked(HealthReading reading, Orchestrator::Clock::TimePoint now);
        void spawn_locked(Orchestrator::Clock::TimePoint now);
        void failure_locked(const std::string& why, Orchestrator::Clock::TimePoint now);
        [[nodiscard]] bool kill_child_locked(); // false = identity mismatch, nothing killed
        void drain_output_locked(bool final_flush);
        void write_log_locked(std::string_view bytes);
        void set_state_locked(SupervisorState state, std::string reason);
        void publish_locked();

        const SupervisorOptions options_;
        const Recipe recipe_;
        const HealthProbe probe_;

        mutable std::mutex op_mutex_;
        bool desired_running_ = false;
        std::uint64_t generation_ = 0;
        bool probe_in_flight_ = false;
        std::unique_ptr<Orchestrator::AgentProcess> child_;
        std::optional<long long> child_pid_;
        unsigned long long child_token_ = 0;
        SupervisorState state_ = SupervisorState::stopped;
        std::string reason_;
        bool foreign_ = false;
        int spawns_ = 0;
        int restarts_ = 0;
        int consecutive_failures_ = 0;
        int unhealthy_streak_ = 0;
        std::optional<int> last_exit_code_;
        Orchestrator::Clock::TimePoint child_started_at_{};
        Orchestrator::Clock::TimePoint ready_since_{};
        Orchestrator::Clock::TimePoint next_attempt_at_{};
        Orchestrator::Clock::TimePoint next_probe_at_{};
        bool spawn_due_ = false; // no child and a spawn (after a port check) is wanted at next_attempt_at_
        bool failure_restart_ = false;
        std::string log_carry_;
        std::ofstream log_;
        std::uint64_t log_bytes_ = 0;

        mutable std::mutex status_mutex_;
        SupervisorStatus published_;
    };
} // namespace kaarne::ModelHost
