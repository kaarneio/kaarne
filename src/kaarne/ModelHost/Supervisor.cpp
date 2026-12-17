// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/ModelHost/Supervisor.hpp"

#include "kaarne/Orchestrator/ProcessSupervisor.hpp"
#include "kaarne/Platform/ProcessTable.hpp"
#include "kaarne/Providers/LlamaServerClient.hpp"
#include "kaarne/Providers/OllamaClient.hpp"

#include <algorithm>
#include <system_error>
#include <utility>

// See Supervisor.hpp for the state machine, the lock order and
// the destruction rule. Portable: every OS-specific step goes through
// AgentProcess (spawn, kill of its own tree) or Platform::ProcessTable (the
// start token).
namespace kaarne::ModelHost
{
    namespace
    {
        using Orchestrator::Clock::TimePoint;

        // Both clients word a transport failure as "<label> request failed: ..."
        // or "<label> request threw: ..." with code 0; everything else means a
        // server answered.
        [[nodiscard]] HealthReading classify_error(const Error& error)
        {
            if (error.code == 0 &&
                (error.message.find(" request failed: ") != std::string::npos ||
                    error.message.find(" request threw: ") != std::string::npos))
            {
                return HealthReading::unreachable;
            }
            return HealthReading::other;
        }

        constexpr const char* kMismatchNote = " (child identity mismatch: pid reused, nothing killed)";

        [[nodiscard]] std::string ms_text(std::chrono::milliseconds ms) { return std::to_string(ms.count()) + "ms"; }
    } // namespace

    std::string_view supervisor_state_name(SupervisorState state)
    {
        switch (state)
        {
        case SupervisorState::stopped:
            return "stopped";
        case SupervisorState::starting:
            return "starting";
        case SupervisorState::loading:
            return "loading";
        case SupervisorState::ready:
            return "ready";
        case SupervisorState::backoff:
            return "backoff";
        case SupervisorState::failed:
            return "failed";
        }
        return "unknown";
    }

    HealthReading default_health_probe(const ProbeTarget& target)
    {
        if (target.kind == ServerKind::llama_server)
        {
            auto client = Providers::LlamaServerClient::create(
                {.base_url = target.base_url, .token = target.api_key, .allow_remote = true});
            if (!client)
            {
                return HealthReading::other;
            }
            const auto health = client->health();
            if (!health)
            {
                return classify_error(health.error());
            }
            return *health == Providers::LlamaServerClient::HealthState::Ok ? HealthReading::ready : HealthReading::loading;
        }
        auto client = Providers::OllamaClient::create({.base_url = target.base_url, .token = target.api_key, .allow_remote = true});
        if (!client)
        {
            return HealthReading::other;
        }
        const auto version = client->version();
        return version ? HealthReading::ready : classify_error(version.error());
    }

    bool identity_allows_kill(unsigned long long recorded_token, std::optional<unsigned long long> current_token)
    {
        // recorded 0: the token was unreadable at spawn; the AgentProcess's own
        // handle is then the only identity, and kill() acts through it.
        if (recorded_token == 0 || !current_token)
        {
            return true;
        }
        return *current_token == recorded_token;
    }

    std::expected<std::unique_ptr<ModelServerSupervisor>, Error> ModelServerSupervisor::create(SupervisorOptions options)
    {
        auto recipe = build_recipe(options.desired);
        if (!recipe)
        {
            return std::unexpected(recipe.error());
        }
        return std::unique_ptr<ModelServerSupervisor>(new ModelServerSupervisor(std::move(options), std::move(*recipe)));
    }

    ModelServerSupervisor::ModelServerSupervisor(SupervisorOptions options, Recipe recipe)
        : options_(std::move(options)), recipe_(std::move(recipe)), probe_(options_.probe ? options_.probe : HealthProbe(&default_health_probe))
    {
        std::lock_guard<std::mutex> lock(op_mutex_);
        reason_ = "not started";
        publish_locked();
    }

    ModelServerSupervisor::~ModelServerSupervisor() { stop(); }

    void ModelServerSupervisor::start()
    {
        std::lock_guard<std::mutex> lock(op_mutex_);
        if (desired_running_)
        {
            return;
        }
        desired_running_ = true;
        ++generation_;
        probe_in_flight_ = false;
        consecutive_failures_ = 0;
        unhealthy_streak_ = 0;
        foreign_ = false;
        failure_restart_ = false;
        spawn_due_ = true;
        next_attempt_at_ = Orchestrator::Clock::now();
        set_state_locked(SupervisorState::starting, "start requested; checking the port");
    }

    void ModelServerSupervisor::stop()
    {
        std::lock_guard<std::mutex> lock(op_mutex_);
        const bool had_child = child_ != nullptr;
        const bool was_stopped = !desired_running_ && state_ == SupervisorState::stopped;
        desired_running_ = false;
        ++generation_; // any probe in flight is now stale: its result is dropped
        probe_in_flight_ = false;
        spawn_due_ = false;
        failure_restart_ = false;
        const bool killed = kill_child_locked();
        foreign_ = false;
        if (!was_stopped || had_child)
        {
            set_state_locked(SupervisorState::stopped,
                !had_child ? "stopped by request"
                           : (killed ? "stopped by request (own child terminated)"
                                     : "stopped by request (child identity mismatch: pid reused, nothing killed)"));
        }
    }

    void ModelServerSupervisor::tick()
    {
        Plan plan;
        {
            std::lock_guard<std::mutex> lock(op_mutex_);
            plan = plan_locked(Orchestrator::Clock::now());
        }
        if (plan.kind == PlanKind::none)
        {
            return;
        }

        // No lock held: a probe can block for its HTTP timeout, and stop()
        // must never wait behind it.
        HealthReading reading = HealthReading::other;
        try
        {
            reading = probe_(ProbeTarget{
                .kind = options_.desired.kind, .base_url = recipe_.health_base_url, .api_key = options_.desired.api_key});
        }
        catch (...)
        {
            // Unknown: for a port check this keeps us from spawning onto a port
            // something may hold; for health it is "not ready".
            reading = HealthReading::other;
        }

        std::lock_guard<std::mutex> lock(op_mutex_);
        if (plan.generation != generation_)
        {
            return; // stop()/start() ran meanwhile: this result belongs to a past life
        }
        probe_in_flight_ = false;
        const TimePoint now = Orchestrator::Clock::now();
        if (plan.kind == PlanKind::port_check)
        {
            apply_port_check_locked(reading, now);
        }
        else
        {
            apply_health_locked(reading, now);
        }
    }

    SupervisorStatus ModelServerSupervisor::status() const
    {
        std::lock_guard<std::mutex> lock(status_mutex_);
        return published_;
    }

    ModelServerSupervisor::Plan ModelServerSupervisor::plan_locked(TimePoint now)
    {
        if (!desired_running_ || probe_in_flight_)
        {
            return {};
        }
        if (child_)
        {
            drain_output_locked(false);
            // has_root_exited() too: on Windows status() stays Running while a
            // grandchild the server started still holds the inherited stdout
            // pipe, so "root gone" alone is the exit signal.
            if (child_->has_root_exited() || child_->status() != Orchestrator::ProcessStatus::Running)
            {
                last_exit_code_ = child_->wait(0);
                if (child_->status() == Orchestrator::ProcessStatus::Running)
                {
                    // The root is gone but something it started keeps the pipe:
                    // end what is left of OUR tree (own handle/job, identity-
                    // checked) instead of leaving it holding the port.
                    (void)kill_child_locked();
                }
                else
                {
                    drain_output_locked(true);
                    child_.reset();
                    child_pid_.reset();
                    child_token_ = 0;
                }
                failure_locked(last_exit_code_ ? "server exited with code " + std::to_string(*last_exit_code_) : std::string{"server exited"}, now);
                return {};
            }
            if ((state_ == SupervisorState::starting || state_ == SupervisorState::loading) &&
                now - child_started_at_ >= options_.startup_timeout)
            {
                const bool killed = kill_child_locked();
                failure_locked("not ready within " + ms_text(options_.startup_timeout) + (killed ? "" : kMismatchNote), now);
                return {};
            }
            if (state_ == SupervisorState::ready && consecutive_failures_ > 0 && now - ready_since_ >= options_.stable_after)
            {
                consecutive_failures_ = 0;
                publish_locked();
            }
            if (now < next_probe_at_)
            {
                return {};
            }
            probe_in_flight_ = true;
            return Plan{.kind = PlanKind::health, .generation = generation_};
        }
        if (spawn_due_ && now >= next_attempt_at_)
        {
            probe_in_flight_ = true;
            return Plan{.kind = PlanKind::port_check, .generation = generation_};
        }
        return {};
    }

    void ModelServerSupervisor::apply_port_check_locked(HealthReading reading, TimePoint now)
    {
        if (child_ || !spawn_due_)
        {
            return;
        }
        if (reading != HealthReading::unreachable)
        {
            // Something we did not start already serves this port: report it,
            // never spawn a second server onto it, never stop it.
            spawn_due_ = false;
            desired_running_ = false;
            failure_restart_ = false;
            foreign_ = true;
            set_state_locked(SupervisorState::failed,
                "foreign server: " + recipe_.health_base_url +
                    " already answers and was not started by this model host; not spawning, not stopping it");
            return;
        }
        spawn_locked(now);
    }

    void ModelServerSupervisor::apply_health_locked(HealthReading reading, TimePoint now)
    {
        if (!child_)
        {
            return;
        }
        next_probe_at_ = now + options_.health_interval;
        if (state_ == SupervisorState::starting || state_ == SupervisorState::loading)
        {
            if (reading == HealthReading::ready)
            {
                ready_since_ = now;
                unhealthy_streak_ = 0;
                set_state_locked(SupervisorState::ready, "healthy");
            }
            else if (reading == HealthReading::loading && state_ != SupervisorState::loading)
            {
                set_state_locked(SupervisorState::loading, "server up, model loading");
            }
            return;
        }
        if (state_ != SupervisorState::ready)
        {
            return;
        }
        if (reading == HealthReading::ready)
        {
            unhealthy_streak_ = 0;
            return;
        }
        ++unhealthy_streak_;
        if (unhealthy_streak_ >= std::max(1, options_.unhealthy_threshold))
        {
            const int streak = unhealthy_streak_;
            const bool killed = kill_child_locked();
            failure_locked(
                "unhealthy: " + std::to_string(streak) + " health probes in a row did not answer ready" + (killed ? "" : kMismatchNote), now);
        }
    }

    void ModelServerSupervisor::spawn_locked(TimePoint now)
    {
        spawn_due_ = false;
        Platform::CommandSpec spec = recipe_.command;
        spec.cwd = options_.working_dir;
        auto spawned = Orchestrator::AgentProcess::spawn(spec, "model-host");
        if (!spawned)
        {
            failure_locked("spawn failed: " + spawned.error().message, now);
            return;
        }
        child_ = std::move(*spawned);
        child_pid_ = child_->pid();
        child_token_ = child_pid_ ? Platform::start_token_of_any(*child_pid_).value_or(0) : 0;
        ++spawns_;
        if (failure_restart_)
        {
            ++restarts_;
        }
        failure_restart_ = false;
        child_started_at_ = now;
        next_probe_at_ = now;
        unhealthy_streak_ = 0;
        set_state_locked(SupervisorState::starting, "spawned; waiting for the server to answer");
    }

    void ModelServerSupervisor::failure_locked(const std::string& why, TimePoint now)
    {
        ++consecutive_failures_;
        const int limit = std::max(1, options_.max_consecutive_failures);
        if (consecutive_failures_ >= limit)
        {
            spawn_due_ = false;
            desired_running_ = false;
            failure_restart_ = false;
            set_state_locked(SupervisorState::failed,
                "gave up after " + std::to_string(consecutive_failures_) + " consecutive failures: " + why);
            return;
        }
        std::chrono::milliseconds delay = std::max(std::chrono::milliseconds(0), options_.backoff_initial);
        for (int i = 1; i < consecutive_failures_ && delay < options_.backoff_max; ++i)
        {
            delay *= 2;
        }
        delay = std::min(delay, std::max(options_.backoff_max, std::chrono::milliseconds(0)));
        next_attempt_at_ = now + delay;
        spawn_due_ = true;
        failure_restart_ = true;
        set_state_locked(SupervisorState::backoff,
            why + "; restarting in " + ms_text(delay) + " (failure " + std::to_string(consecutive_failures_) + " of " +
                std::to_string(limit) + ")");
    }

    bool ModelServerSupervisor::kill_child_locked()
    {
        if (!child_)
        {
            return true;
        }
        bool allowed = true;
        if (child_pid_)
        {
            allowed = identity_allows_kill(child_token_, Platform::start_token_of_any(*child_pid_));
        }
        if (allowed)
        {
            child_->kill();
            const auto code = child_->wait(static_cast<int>(options_.stop_wait.count()));
            if (code)
            {
                last_exit_code_ = code;
            }
        }
        drain_output_locked(true);
        child_.reset();
        child_pid_.reset();
        child_token_ = 0;
        // false: the pid now names another process (our child is gone, the pid
        // was reused) -- nothing was killed.
        return allowed;
    }

    void ModelServerSupervisor::drain_output_locked(bool final_flush)
    {
        std::string chunk = child_ ? child_->read_output() : std::string{};
        const std::string& key = options_.desired.api_key;
        std::string buffer = std::move(log_carry_);
        log_carry_.clear();
        buffer += chunk;
        if (buffer.empty())
        {
            return;
        }
        if (key.empty())
        {
            write_log_locked(buffer);
            return;
        }
        // Hold back key.size()-1 bytes: they may be the start of a key whose
        // rest arrives in the next read.
        const std::size_t hold = final_flush ? 0 : key.size() - 1;
        const std::size_t emit_upto = buffer.size() > hold ? buffer.size() - hold : 0;
        std::string out;
        std::size_t pos = 0;
        while (true)
        {
            const std::size_t hit = buffer.find(key, pos);
            if (hit == std::string::npos || hit >= emit_upto)
            {
                break;
            }
            out.append(buffer, pos, hit - pos);
            out.append(kRedacted);
            pos = hit + key.size();
        }
        if (pos < emit_upto)
        {
            out.append(buffer, pos, emit_upto - pos);
            log_carry_ = buffer.substr(emit_upto);
        }
        else
        {
            log_carry_ = buffer.substr(pos);
        }
        write_log_locked(out);
    }

    void ModelServerSupervisor::write_log_locked(std::string_view bytes)
    {
        if (options_.log_path.empty() || bytes.empty())
        {
            return;
        }
        const std::uint64_t cap = std::max<std::uint64_t>(options_.log_cap_bytes, 1);
        if (!log_.is_open())
        {
            std::error_code ec;
            if (options_.log_path.has_parent_path())
            {
                std::filesystem::create_directories(options_.log_path.parent_path(), ec);
            }
            const auto existing = std::filesystem::file_size(options_.log_path, ec);
            log_bytes_ = ec ? 0 : existing;
            log_.open(options_.log_path, std::ios::binary | std::ios::app);
            if (!log_.is_open())
            {
                return;
            }
        }
        if (bytes.size() > cap)
        {
            bytes = bytes.substr(bytes.size() - static_cast<std::size_t>(cap));
        }
        if (log_bytes_ + bytes.size() > cap)
        {
            log_.close();
            std::filesystem::path rotated = options_.log_path;
            rotated += ".1";
            std::error_code ec;
            std::filesystem::remove(rotated, ec);
            std::filesystem::rename(options_.log_path, rotated, ec);
            log_.clear();
            log_.open(options_.log_path, std::ios::binary | std::ios::trunc);
            log_bytes_ = 0;
            if (!log_.is_open())
            {
                return;
            }
        }
        log_.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        log_.flush();
        log_bytes_ += bytes.size();
    }

    void ModelServerSupervisor::set_state_locked(SupervisorState state, std::string reason)
    {
        state_ = state;
        reason_ = std::move(reason);
        publish_locked();
    }

    void ModelServerSupervisor::publish_locked()
    {
        SupervisorStatus snapshot;
        snapshot.state = state_;
        snapshot.reason = redact_secret(reason_, options_.desired.api_key);
        snapshot.foreign = foreign_;
        snapshot.pid = child_pid_;
        snapshot.start_token = child_token_;
        snapshot.spawns = spawns_;
        snapshot.restarts = restarts_;
        snapshot.consecutive_failures = consecutive_failures_;
        snapshot.last_exit_code = last_exit_code_;
        snapshot.command_line = recipe_.display_command_line;
        snapshot.health_base_url = recipe_.health_base_url;
        std::lock_guard<std::mutex> lock(status_mutex_);
        published_ = std::move(snapshot);
    }
} // namespace kaarne::ModelHost
