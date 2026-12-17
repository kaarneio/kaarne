// SPDX-License-Identifier: AGPL-3.0-or-later
// kaarne-agent-host -- one per agent session. It owns the harness child and its three pipes, spools the child's stdout to disk as
// raw bytes, and serves them -- plus stdin, interrupt, kill and status -- to one attached client over a
// same-user local pipe, so the daemon can die, restart or be redeployed without the conversation dying with it.
//
// Startup: ONE JSON launch spec on stdin (then EOF) -> create the pipe server FIRST (a taken name fails
// before anything else exists) -> create the spool -> spawn the child through Orchestrator::AgentProcess (the
// daemon's own spawn: CREATE_NO_WINDOW, the inherit-only handle list, the Job tracker, the descendant-tree kill)
// -> print ONE line on stdout, `READY pipe=... hostPid=... hostStartTime=... childPid=... childStartTime=...` or
// `FAIL <reason>` (exit 2) -> point stdin/stdout/stderr at the null device. After READY nothing is ever written
// to stdout again, and a dead launcher cannot reach this process through its old pipes.
//
// The child runs with supports_control_request_interrupt = false and no protocol adapter, so AgentProcess hands
// back its bytes untouched: the host never interprets them. The control-request
// interrupt stays the daemon's business; INTERRUPT here is the console-helper fallback only.
// INTERRUPT(fallback=0) runs kaarne-interrupt-helper from the spec's `interruptHelper` path
// against the child (Windows; POSIX keeps AgentProcess's SIGINT), waited at most kHelperWaitMs -- the ceiling the
// in-process run_interrupt_helper uses -- and answers INTERRUPT_RESULT 1 (helper exit 0), 2 (child already gone)
// or 3 with the reason text (helper missing, could not start, non-zero exit, timeout; fallback=1 refused).
//
// The token from the spec lives in memory only: never logged (token=<redacted>), never on disk, never on a
// command line. Lifecycle lines go to <spoolDir>/<sessionId>.host.log.

#include "kaarne/AgentHost/HostServer.hpp"
#include "kaarne/AgentHost/Spool.hpp"
#include "kaarne/Brand.hpp" // The helper's program name when the spec has no path
#include "kaarne/Orchestrator/ProcessSupervisor.hpp"
#include "kaarne/Platform/LocalPipe.hpp"
#include "kaarne/Platform/ProcessTable.hpp"
#include "kaarne/Platform/Paths.hpp"
#include "kaarne/Platform/PlatformName.hpp"
#include "kaarne/Platform/Signals.hpp"
#include "kaarne/Platform/Time.hpp"
#include "kaarne/Utf8Path.hpp" // The helper's file name in its texts
#include "kaarne/Version.hpp"

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>

namespace
{
    using namespace kaarne;
    using namespace kaarne::AgentHost;

    constexpr std::size_t kMaxSpecBytes = 4 * 1024 * 1024;
    // The interrupt helper's wait ceiling -- the in-process run_interrupt_helper's (ProcessSupervisor.cpp):
    // the console dance is microseconds, this only bounds a wedged helper. The daemon waits 10 s for the reply.
    constexpr int kHelperWaitMs = 5000;

    // The host log: one line per lifecycle event, UTC-stamped. Never carries the token.
    class HostLog
    {
    public:
        void open(const std::filesystem::path& path)
        {
            std::lock_guard<std::mutex> lock(mutex_);
            file_.open(path, std::ios::binary | std::ios::out | std::ios::app);
        }

        void line(const std::string& text)
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!file_.is_open())
            {
                return;
            }
            file_ << '[' << Platform::utc_iso8601_now() << " pid=" << Platform::current_pid() << "] " << text << '\n';
            file_.flush();
        }

    private:
        std::mutex mutex_;
        std::ofstream file_;
    };

    class AgentProcessChild final : public ChildPort
    {
    public:
        AgentProcessChild(std::unique_ptr<Orchestrator::AgentProcess> process, std::filesystem::path interrupt_helper, std::string session_id)
            : process_(std::move(process)), interrupt_helper_(std::move(interrupt_helper)), session_id_(std::move(session_id))
        {
            pid_ = static_cast<std::uint64_t>(process_->pid().value_or(0));
            start_ = pid_ != 0 ? Platform::start_token_of_any(static_cast<long long>(pid_)).value_or(0) : 0;
        }

        std::string read_output() override { return process_->read_output(std::nullopt); }
        std::string read_error() override { return process_->read_error(); }
        bool output_closed() override { return process_->output_closed(); }
        bool exited() override { return process_->status() != Orchestrator::ProcessStatus::Running; }
        std::optional<int> exit_code() override { return process_->wait(0); }

        std::expected<void, std::string> write_input(const std::string& bytes, std::uint64_t deadline_ms) override
        {
            const std::uint64_t now = Platform::monotonic_ms();
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(deadline_ms > now ? deadline_ms - now : 0);
            auto written = process_->write_input(bytes, deadline);
            if (written)
            {
                return {};
            }
            const std::string& message = written.error().message;
            if (message.find("deadline expired") != std::string::npos)
            {
                return std::unexpected(std::string("deadline"));
            }
            if (message.find("already exited") != std::string::npos)
            {
                return std::unexpected(std::string("child exited"));
            }
            return std::unexpected(std::string("stdin closed"));
        }

        std::expected<void, std::string> close_input() override
        {
            auto closed = process_->close_input();
            if (!closed)
            {
                return std::unexpected(closed.error().message);
            }
            return {};
        }

        void kill() override { process_->kill(); }

        std::pair<InterruptResultCode, std::string> interrupt(bool allow_console_helper) override
        {
            if (exited())
            {
                return {InterruptResultCode::already_exited, {}};
            }
            if (!allow_console_helper)
            {
                // The daemon never sends fallback=1 (InterruptFallback::None sends no frame at all); an old or
                // foreign client gets a plain refusal -- the control_request is the daemon's, not ours.
                return {InterruptResultCode::failed, "console helper not allowed (INTERRUPT fallback=1); the host has no control_request"};
            }
            if (std::string_view(Platform::platform_name()) != "windows")
            {
                // POSIX: AgentProcess delivers SIGINT itself (no helper binary there).
                auto outcome = process_->interrupt(Orchestrator::InterruptFallback::ConsoleHelper);
                if (!outcome)
                {
                    return {InterruptResultCode::failed, outcome.error().message};
                }
                return {outcome->mechanism == Orchestrator::InterruptMechanism::AlreadyExited ? InterruptResultCode::already_exited
                                                                                               : InterruptResultCode::console_helper,
                    {}};
            }
            return run_helper();
        }

        std::uint64_t pid() const override { return pid_; }
        std::uint64_t start_token() const override { return start_; }

        std::vector<ProcEntry> procs() override
        {
            std::vector<ProcEntry> out;
            for (const auto& member : process_->job_members())
            {
                out.push_back(ProcEntry{static_cast<std::uint64_t>(member.pid), member.start_time, member.image});
            }
            return out;
        }

    private:
        // `kaarne-interrupt-helper <childPid>` from the spec's path, spawned through the daemon's own spawn
        // (CREATE_NO_WINDOW: its own console, which the helper frees before attaching to the child's). The child's
        // pid cannot be reused meanwhile: process_ holds its handle open.
        // The texts name the file this host runs -- the spec's path,
        // which in a host started before the flip is still the old-named helper -- never a fixed word. No path in the spec:
        // the helper's own program name.
        [[nodiscard]] std::string helper_name() const
        {
            return interrupt_helper_.has_filename() ? utf8_string(interrupt_helper_.filename()) : std::string(Brand::kInterruptHelperBinaryName);
        }

        std::pair<InterruptResultCode, std::string> run_helper()
        {
            std::error_code ec;
            if (interrupt_helper_.empty() || !std::filesystem::is_regular_file(interrupt_helper_, ec))
            {
                return {InterruptResultCode::failed,
                    helper_name() + " not found at " + (interrupt_helper_.empty() ? std::string("<no interruptHelper in the launch spec>")
                                                                                   : interrupt_helper_.string())};
            }
            Platform::CommandSpec command;
            command.program = Platform::CommandArg(interrupt_helper_.string());
            command.args.emplace_back(std::to_string(pid_));
            command.cwd = interrupt_helper_.parent_path();
            auto helper = Orchestrator::AgentProcess::spawn(command, session_id_ + "-interrupt-helper", /*supports_control_request_interrupt=*/false, {});
            if (!helper)
            {
                return {InterruptResultCode::failed, helper_name() + " could not be started (" + interrupt_helper_.string() + "): "
                        + helper.error().message};
            }
            const std::optional<int> code = (*helper)->wait(kHelperWaitMs);
            if (!code)
            {
                (*helper)->kill(); // our own helper, by its handle
                (void)(*helper)->wait(2000);
                return {InterruptResultCode::failed, helper_name() + " did not finish within " + std::to_string(kHelperWaitMs) + " ms"};
            }
            if (*code != 0)
            {
                return {InterruptResultCode::failed, helper_name() + " exited " + std::to_string(*code) + " (target pid "
                        + std::to_string(pid_) + ": attach or CTRL_C_EVENT failed)"};
            }
            return {InterruptResultCode::console_helper, {}};
        }

        std::unique_ptr<Orchestrator::AgentProcess> process_;
        std::filesystem::path interrupt_helper_;
        std::string session_id_;
        std::uint64_t pid_ = 0;
        std::uint64_t start_ = 0;
    };

    // Prints the FAIL line and returns the exit code (2) for main to return, so destructors still run (the
    // listener's POSIX socket file is unlinked on the way out).
    [[nodiscard]] int fail(const std::string& reason, HostLog* log = nullptr)
    {
        if (log != nullptr)
        {
            log->line("FAIL " + reason);
        }
        std::cout << "FAIL " << reason << std::endl;
        return 2;
    }

    [[nodiscard]] std::string read_all_stdin()
    {
        std::string text;
        char buffer[8192];
        for (;;)
        {
            const std::size_t got = std::fread(buffer, 1, sizeof(buffer), stdin);
            if (got == 0)
            {
                break;
            }
            text.append(buffer, got);
            if (text.size() > kMaxSpecBytes)
            {
                std::exit(fail("bad-spec: launch spec larger than " + std::to_string(kMaxSpecBytes) + " bytes"));
            }
        }
        return text;
    }
} // namespace

int main(int argc, char** argv)
{
    // Before the launch spec is read from stdin (a smoke test has no spec to give); the same
    // one-source string as every packaged binary.
    if (argc >= 2 && std::string_view(argv[1]) == "--version")
    {
        std::cout << kaarne::kVersion << std::endl;
        return 0;
    }
    Platform::ignore_sigpipe(); // a launcher that died must never kill us through a write to its pipe

    const std::string text = read_all_stdin();
    auto parsed = parse_launch_spec(text);
    if (!parsed)
    {
        return fail("bad-spec: " + parsed.error());
    }
    LaunchSpec spec = std::move(*parsed);

    if (const std::error_code ec = Platform::ensure_private_dir(spec.spool_dir); ec)
    {
        return fail("spool-dir: " + ec.message());
    }

    // 1. The pipe server, before anything else exists: a squatted name fails here, with nothing spawned.
    auto listener = Platform::LocalPipeListener::listen(spec.pipe);
    if (!listener)
    {
        return fail(listener.error().name_in_use ? "pipe name in use" : "pipe: " + listener.error().message);
    }

    HostLog log;
    log.open(spec.spool_dir / (spec.session_id + ".host.log"));
    log.line("host start session=" + spec.session_id + " hostPid=" + std::to_string(Platform::current_pid()) + " pipe="
        + spec.pipe + " delimiterBytes=" + std::to_string(spec.delimiter.size()) + " capBytes=" + std::to_string(spec.spool_cap_bytes)
        + " idleTtlSeconds=" + std::to_string(spec.idle_ttl_seconds) + " token=<redacted>");

    // 2. The spool (never over an existing one).
    SpoolOptions out_options;
    out_options.dir = spec.spool_dir;
    out_options.session_id = spec.session_id;
    out_options.segment_ext = "out";
    out_options.index_file_name = spec.session_id + ".idx";
    out_options.segment_bytes = spec.segment_bytes;
    out_options.delimiter = spec.delimiter;
    auto out_spool = Spool::create(out_options);
    if (!out_spool)
    {
        return fail("spool: " + out_spool.error(), &log);
    }
    std::unique_ptr<Spool> err_spool;
    if (spec.command.separate_stderr)
    {
        SpoolOptions err_options = out_options;
        err_options.segment_ext = "err";
        err_options.index_file_name = spec.session_id + ".err.idx";
        auto created = Spool::create(err_options);
        if (!created)
        {
            (*out_spool)->remove_all();
            return fail("spool: " + created.error(), &log);
        }
        err_spool = std::move(*created);
    }

    // 3. The child, through the daemon's own spawn path.
    auto spawned = Orchestrator::AgentProcess::spawn(spec.command, spec.session_id, /*supports_control_request_interrupt=*/false, {});
    if (!spawned)
    {
        (*out_spool)->remove_all();
        if (err_spool)
        {
            err_spool->remove_all();
        }
        return fail("spawn: " + spawned.error().message, &log);
    }
    AgentProcessChild child(std::move(*spawned), spec.interrupt_helper, spec.session_id);
    const long long host_pid = Platform::current_pid();
    const unsigned long long host_start = Platform::current_start_token();
    log.line("child spawned childPid=" + std::to_string(child.pid()));

    // 4. READY, then never a byte on stdout again.
    std::cout << "READY pipe=" << spec.pipe << " hostPid=" << host_pid << " hostStartTime=" << host_start << " childPid=" << child.pid()
              << " childStartTime=" << child.start_token() << std::endl;
    Platform::detach_standard_streams();

    HostServerConfig config;
    config.session_id = spec.session_id;
    config.token = std::move(spec.token);
    spec.token.clear();
    config.spool_cap_bytes = spec.spool_cap_bytes;
    config.idle_ttl_ms = spec.idle_ttl_seconds * 1000;
    config.input_deadline_ms = spec.input_deadline_ms;
    config.host_pid = static_cast<std::uint64_t>(host_pid);
    config.host_start = host_start;
    config.log = [&log](const std::string& line) { log.line(line); };

    HostServer server(std::move(config), std::move(*out_spool), std::move(err_spool), child, Platform::monotonic_ms());
    HostRuntime runtime(**listener, server, child, [] { return Platform::monotonic_ms(); });
    const int code = runtime.run();
    log.line("host exit code=" + std::to_string(code));
    return code;
}
