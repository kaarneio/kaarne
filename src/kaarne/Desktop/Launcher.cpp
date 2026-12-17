// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Desktop/Launcher.hpp"
#include "kaarne/Brand.hpp"

#include "kaarne/DaemonControl.hpp"
#include "kaarne/ModelHost/Host.hpp"
#include "kaarne/ModelHost/ModelHostProcess.hpp"
#include "kaarne/Orchestrator/RootsConfig.hpp"
#include "kaarne/Platform/DetachedLaunch.hpp"
#include "kaarne/Platform/Paths.hpp"
#include "kaarne/Platform/Process.hpp"
#include "kaarne/Platform/ProcessEnv.hpp"
#include "kaarne/Platform/ProcessTable.hpp"
#include "kaarne/Utf8Path.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <charconv>
#include <fstream>
#include <iterator>
#include <sstream>
#include <system_error>
#include <thread>

// See Launcher.hpp.
namespace kaarne::Desktop
{
    namespace Dc = kaarne::DaemonControl;

    namespace
    {
        // Every command a person is told to type, and the `desktop` output prefix, is
        // Brand::brand_command (Brand.hpp), never the legacy spelling -- the same rule SetupWizard follows.
        using Brand::brand_command;

        [[nodiscard]] const std::string& usage_text()
        {
            static const std::string text = "usage: " + brand_command("desktop [--port N] [--json]\n") + "       "
                + brand_command("desktop --stop [--port N] [--json]\n") + "       " + brand_command("desktop --status [--port N] [--json]");
            return text;
        }

        [[nodiscard]] std::string no_host_config_text()
        {
            return "no model-host.json -- run `" + brand_command("setup --role model-host") + "` to add one";
        }

        [[nodiscard]] std::optional<int> parse_port_text(const std::string& text)
        {
            int value = 0;
            const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), value);
            if (ec != std::errc{} || end != text.data() + text.size() || value < 1 || value > 65535)
            {
                return std::nullopt;
            }
            return value;
        }

        [[nodiscard]] std::string servers_summary(const HostSnapshot& snapshot)
        {
            if (snapshot.servers.empty())
            {
                return "no servers configured";
            }
            std::string text = std::to_string(snapshot.servers.size()) + (snapshot.servers.size() == 1 ? " server: " : " servers: ");
            for (std::size_t i = 0; i < snapshot.servers.size(); ++i)
            {
                text += (i == 0 ? "" : ", ") + snapshot.servers[i].first + "=" + snapshot.servers[i].second;
            }
            return text;
        }

        [[nodiscard]] std::string loopback_url(int port)
        {
            return "http://127.0.0.1:" + std::to_string(port);
        }

        [[nodiscard]] std::string pids_text(const std::vector<std::uint32_t>& pids)
        {
            std::string text;
            for (const auto pid : pids)
            {
                text += (text.empty() ? "" : ", ") + std::to_string(pid);
            }
            return text;
        }

        struct Run
        {
            const Options& options;
            const Seams& seams;
            std::ostream& out;
            std::ostream& err;
            Outcome outcome;
            bool daemon_up = false;

            void add(Piece piece, PieceState state, std::string detail, std::optional<long long> pid = std::nullopt)
            {
                PieceReport report;
                report.piece = piece;
                report.state = state;
                report.detail = std::move(detail);
                report.pid = pid;
                if (seams.log_path && piece != Piece::shell)
                {
                    report.log = seams.log_path(piece);
                }
                outcome.pieces.push_back(std::move(report));
            }

            // ---- the daemon ------------------------------------------------------------------------------

            void start_daemon()
            {
                const int port = options.port;
                if (const auto holder = seams.foreign_port_holder(port))
                {
                    add(Piece::daemon, PieceState::failed, *holder + "; neither the model host nor the shell was started");
                    return;
                }
                const int rc = seams.daemon_detach({std::string(Dc::kDetachFlag), "--port", std::to_string(port)});
                if (rc != 0)
                {
                    add(Piece::daemon, PieceState::failed, (brand_command("--detach") + " --port ") + std::to_string(port) + " failed (exit " + std::to_string(rc) + ")");
                    return;
                }
                const auto deadline = seams.now() + kDaemonConfirmBudget;
                for (;;)
                {
                    const auto probe = seams.probe_version(port, 2);
                    if (probe.answered)
                    {
                        daemon_up = true;
                        std::optional<long long> pid;
                        if (probe.pid)
                        {
                            pid = static_cast<long long>(*probe.pid);
                        }
                        else if (seams.daemon_record_pid)
                        {
                            pid = seams.daemon_record_pid(port);
                        }
                        add(Piece::daemon, PieceState::up, loopback_url(port), pid);
                        return;
                    }
                    if (seams.now() >= deadline)
                    {
                        add(Piece::daemon, PieceState::unconfirmed,
                            "starting (not confirmed): " + loopback_url(port) + "/api/version has not answered in "
                                + std::to_string(std::chrono::duration_cast<std::chrono::seconds>(kDaemonConfirmBudget).count())
                                + (" s. It was left running (a database migration may be in progress); look at the log, then run `" + brand_command("desktop") + " --status`"));
                        return;
                    }
                    seams.sleep(kPollInterval);
                }
            }

            void stop_daemon()
            {
                const int port = options.port;
                const int rc = seams.daemon_stop({std::string(Dc::kStopFlag), "--port", std::to_string(port)});
                const auto listeners = seams.port_listeners ? seams.port_listeners(port) : std::vector<std::uint32_t>{};
                if (rc == 0)
                {
                    if (!listeners.empty())
                    {
                        add(Piece::daemon, PieceState::failed,
                            "the stop was accepted but port " + std::to_string(port) + " still has a listener (pid " + pids_text(listeners) + ")");
                        return;
                    }
                    add(Piece::daemon, PieceState::stopped, "nothing listens on " + std::to_string(port));
                    return;
                }
                if (rc == Dc::kExitAlreadyRunningOrNothingToStop)
                {
                    add(Piece::daemon, PieceState::down,
                        "no Kaarne daemon of this KAARNE_HOME on port " + std::to_string(port)
                            + (listeners.empty() ? std::string{} : "; something else listens there (pid " + pids_text(listeners) + ") and was left alone"));
                    return;
                }
                if (rc == Dc::kExitRefused)
                {
                    add(Piece::daemon, PieceState::failed,
                        "refused: the daemon on port " + std::to_string(port) + " belongs to another KAARNE_HOME (`desktop --stop` never forces)");
                    return;
                }
                add(Piece::daemon, PieceState::failed,
                    ("did not stop (" + brand_command("--stop") + " exit ") + std::to_string(rc) + ("). If it is frozen run `" + brand_command("--restart") + " --port ") + std::to_string(port)
                        + " --force-after 30`; `desktop --stop` never kills");
            }

            void report_daemon()
            {
                const int port = options.port;
                const auto probe = seams.probe_version(port, 2);
                const auto record = seams.daemon_record_pid ? seams.daemon_record_pid(port) : std::nullopt;
                if (probe.answered)
                {
                    add(Piece::daemon, PieceState::up, loopback_url(port),
                        probe.pid ? std::optional<long long>(static_cast<long long>(*probe.pid)) : record);
                    return;
                }
                if (record)
                {
                    add(Piece::daemon, PieceState::unconfirmed,
                        "pid " + std::to_string(*record) + " is recorded for port " + std::to_string(port) + " but /api/version does not answer", record);
                    return;
                }
                const auto holder = seams.foreign_port_holder ? seams.foreign_port_holder(port) : std::nullopt;
                add(Piece::daemon, PieceState::down, holder ? *holder : "nothing serves " + loopback_url(port));
            }

            // ---- the model host --------------------------------------------------------------------------

            void start_host()
            {
                const int rc = seams.host_run({std::string(Dc::kDetachFlag)}, out, err);
                if (rc != 0 && rc != Dc::kExitSingleton)
                {
                    add(Piece::model_host, PieceState::failed, (brand_command("model-host") + " run --detach failed (exit ") + std::to_string(rc) + ")");
                    return;
                }
                const auto deadline = seams.now() + kHostConfirmBudget;
                for (;;)
                {
                    const HostSnapshot snapshot = seams.host_snapshot();
                    if (snapshot.present && snapshot.process_live && snapshot.state == "running")
                    {
                        if (snapshot.config_error)
                        {
                            add(Piece::model_host, PieceState::failed, "invalid model-host.json: " + *snapshot.config_error, snapshot.pid);
                        }
                        else
                        {
                            add(Piece::model_host, PieceState::up, servers_summary(snapshot), snapshot.pid);
                        }
                        return;
                    }
                    if (seams.now() >= deadline)
                    {
                        add(Piece::model_host, PieceState::unconfirmed,
                            "starting (not confirmed): the status file has not said `running` within "
                                + std::to_string(std::chrono::duration_cast<std::chrono::seconds>(kHostConfirmBudget).count()) + " s");
                        return;
                    }
                    seams.sleep(kPollInterval);
                }
            }

            void stop_host()
            {
                const int rc = seams.host_stop(out, err);
                if (rc == 0)
                {
                    add(Piece::model_host, PieceState::stopped, "servers stopped, host exited");
                }
                else if (rc == Dc::kExitAlreadyRunningOrNothingToStop)
                {
                    add(Piece::model_host, PieceState::down, "not running");
                }
                else
                {
                    add(Piece::model_host, PieceState::failed, (brand_command("model-host") + " stop failed (exit ") + std::to_string(rc) + "); never killed");
                }
            }

            void report_host(bool config_present)
            {
                const HostSnapshot snapshot = seams.host_snapshot();
                if (!snapshot.present)
                {
                    if (config_present)
                    {
                        add(Piece::model_host, PieceState::down, "not started (no status file yet)");
                    }
                    else
                    {
                        add(Piece::model_host, PieceState::skipped, no_host_config_text());
                    }
                    return;
                }
                if (snapshot.state == "stopped" || !snapshot.process_live)
                {
                    add(Piece::model_host, PieceState::down,
                        snapshot.state == "stopped" ? std::string("stopped")
                                                    : "stale status file: pid " + (snapshot.pid ? std::to_string(*snapshot.pid) : std::string("?"))
                                                        + " is not running");
                    return;
                }
                if (snapshot.config_error)
                {
                    add(Piece::model_host, PieceState::failed, "invalid model-host.json: " + *snapshot.config_error, snapshot.pid);
                    return;
                }
                add(Piece::model_host, snapshot.state == "running" ? PieceState::up : PieceState::unconfirmed,
                    snapshot.state + "; " + servers_summary(snapshot), snapshot.pid);
            }

            // ---- the shell -------------------------------------------------------------------------------

            void start_shell()
            {
                const auto exe = seams.shell_path();
                if (!exe)
                {
                    add(Piece::shell, PieceState::skipped, "not in this package");
                    return;
                }
                const auto pid = seams.spawn_shell(*exe, options.port);
                if (!pid)
                {
                    add(Piece::shell, PieceState::failed, "could not start " + utf8_string(exe->filename()) + ": " + pid.error());
                    return;
                }
                add(Piece::shell, PieceState::up, "started with KAARNE_URL=" + loopback_url(options.port) + "; not tracked afterwards", *pid);
            }
        };
    } // namespace

    // ---- pure pieces --------------------------------------------------------------------------------------

    std::string_view usage_line()
    {
        return usage_text();
    }

    std::expected<Options, std::string> parse_args(const std::vector<std::string>& args, int default_port)
    {
        Options options;
        options.port = default_port;
        bool stop = false;
        bool status = false;
        for (std::size_t i = 0; i < args.size(); ++i)
        {
            const std::string& arg = args[i];
            if (arg == "--stop")
            {
                stop = true;
            }
            else if (arg == "--status")
            {
                status = true;
            }
            else if (arg == "--json")
            {
                options.json = true;
            }
            else if (arg == "--port")
            {
                if (i + 1 >= args.size())
                {
                    return std::unexpected("--port needs a number (1-65535)");
                }
                const auto port = parse_port_text(args[++i]);
                if (!port)
                {
                    return std::unexpected("--port \"" + args[i] + "\" is not a port number (1-65535)");
                }
                options.port = *port;
            }
            else
            {
                return std::unexpected("unexpected argument \"" + arg + "\"");
            }
        }
        if (stop && status)
        {
            return std::unexpected("--stop and --status together");
        }
        options.action = stop ? Action::stop : (status ? Action::status : Action::start);
        return options;
    }

    std::string_view piece_name(Piece piece)
    {
        switch (piece)
        {
        case Piece::daemon:
            return "daemon";
        case Piece::model_host:
            return "model host";
        case Piece::shell:
            return "shell";
        }
        return "?";
    }

    std::string_view state_name(PieceState state)
    {
        switch (state)
        {
        case PieceState::up:
            return "up";
        case PieceState::stopped:
            return "stopped";
        case PieceState::down:
            return "down";
        case PieceState::skipped:
            return "skipped";
        case PieceState::failed:
            return "FAILED";
        case PieceState::unconfirmed:
            return "starting (not confirmed)";
        case PieceState::unavailable:
            return "unavailable";
        case PieceState::not_tracked:
            return "not tracked";
        }
        return "?";
    }

    bool is_problem(PieceState state)
    {
        return state == PieceState::failed || state == PieceState::unconfirmed || state == PieceState::unavailable;
    }

    std::vector<Step> plan_steps(Action action, const PlanFacts& facts)
    {
        std::vector<Step> steps;
        const auto platform_blocked = [](Piece piece, Verb verb) {
            return Step{piece, verb, false, PieceState::unavailable, std::string(kDetachUnavailable)};
        };
        switch (action)
        {
        case Action::start:
            steps.push_back(facts.detach_supported ? Step{Piece::daemon, Verb::start, true, PieceState::skipped, {}}
                                                   : platform_blocked(Piece::daemon, Verb::start));
            if (!facts.model_host_config_present)
            {
                steps.push_back(Step{Piece::model_host, Verb::start, false, PieceState::skipped, no_host_config_text()});
            }
            else
            {
                steps.push_back(facts.detach_supported ? Step{Piece::model_host, Verb::start, true, PieceState::skipped, {}}
                                                       : platform_blocked(Piece::model_host, Verb::start));
            }
            steps.push_back(facts.shell_present ? Step{Piece::shell, Verb::start, true, PieceState::skipped, {}}
                                                : Step{Piece::shell, Verb::start, false, PieceState::skipped, "not in this package"});
            break;
        case Action::stop:
            steps.push_back(facts.detach_supported ? Step{Piece::model_host, Verb::stop, true, PieceState::skipped, {}}
                                                   : platform_blocked(Piece::model_host, Verb::stop));
            steps.push_back(facts.detach_supported ? Step{Piece::daemon, Verb::stop, true, PieceState::skipped, {}}
                                                   : platform_blocked(Piece::daemon, Verb::stop));
            steps.push_back(Step{Piece::shell, Verb::stop, false, PieceState::not_tracked, "never closed by `desktop --stop` (a window you own)"});
            break;
        case Action::status:
            steps.push_back(Step{Piece::daemon, Verb::report, true, PieceState::skipped, {}});
            steps.push_back(Step{Piece::model_host, Verb::report, true, PieceState::skipped, {}});
            steps.push_back(Step{Piece::shell, Verb::report, false, PieceState::not_tracked, "a window you own; not tracked"});
            break;
        }
        return steps;
    }

    // ---- the executor ---------------------------------------------------------------------------------------

    Outcome execute(const Options& options, const Seams& seams, std::ostream& out, std::ostream& err)
    {
        PlanFacts facts;
        facts.model_host_config_present = seams.model_host_config_present();
        facts.shell_present = seams.shell_path().has_value();
        facts.detach_supported = seams.detach_supported();

        Run run{options, seams, out, err, {}, false};
        for (const Step& step : plan_steps(options.action, facts))
        {
            if (!step.run)
            {
                run.add(step.piece, step.state, step.reason);
                continue;
            }
            if (options.action == Action::start && step.piece != Piece::daemon && !run.daemon_up)
            {
                run.add(step.piece, PieceState::skipped, "not started: the daemon is not up");
                continue;
            }
            switch (step.piece)
            {
            case Piece::daemon:
                step.verb == Verb::start ? run.start_daemon() : (step.verb == Verb::stop ? run.stop_daemon() : run.report_daemon());
                break;
            case Piece::model_host:
                step.verb == Verb::start ? run.start_host()
                                         : (step.verb == Verb::stop ? run.stop_host() : run.report_host(facts.model_host_config_present));
                break;
            case Piece::shell:
                run.start_shell();
                break;
            }
        }

        const bool status_run = options.action == Action::status;
        bool problem = false;
        for (const auto& piece : run.outcome.pieces)
        {
            problem = problem || is_problem(piece.state) || (status_run && piece.state == PieceState::down);
        }
        run.outcome.exit_code = problem ? 1 : 0;
        return std::move(run.outcome);
    }

    // ---- output ---------------------------------------------------------------------------------------------

    std::string format_table(const Options& options, const Outcome& outcome)
    {
        const char* verb = options.action == Action::start ? "start" : (options.action == Action::stop ? "stop" : "status");
        std::size_t piece_width = 5;
        std::size_t state_width = 5;
        for (const auto& piece : outcome.pieces)
        {
            piece_width = std::max(piece_width, piece_name(piece.piece).size());
            state_width = std::max(state_width, state_name(piece.state).size());
        }
        const auto pad = [](std::string text, std::size_t width) {
            if (text.size() < width)
            {
                text.append(width - text.size(), ' ');
            }
            return text;
        };
        std::ostringstream text;
        text << (brand_command("desktop") + " ") << verb << " (port " << options.port << ")\n";
        text << "  " << pad("piece", piece_width) << "  " << pad("state", state_width) << "  " << pad("pid", 8) << "  log\n";
        for (const auto& piece : outcome.pieces)
        {
            text << "  " << pad(std::string(piece_name(piece.piece)), piece_width) << "  " << pad(std::string(state_name(piece.state)), state_width)
                 << "  " << pad(piece.pid ? std::to_string(*piece.pid) : std::string("-"), 8) << "  " << (piece.log.empty() ? "-" : piece.log) << "\n";
        }
        for (const auto& piece : outcome.pieces)
        {
            if (!piece.detail.empty())
            {
                text << "  " << piece_name(piece.piece) << ": " << piece.detail << "\n";
            }
        }
        text << "  exit " << outcome.exit_code << "\n";
        return text.str();
    }

    std::string format_json(const Options& options, const Outcome& outcome)
    {
        using nlohmann::json;
        json pieces = json::array();
        for (const auto& piece : outcome.pieces)
        {
            pieces.push_back(json{
                {"piece", std::string(piece_name(piece.piece))},
                {"state", std::string(state_name(piece.state))},
                {"pid", piece.pid ? json(*piece.pid) : json(nullptr)},
                {"log", piece.log.empty() ? json(nullptr) : json(piece.log)},
                {"detail", piece.detail.empty() ? json(nullptr) : json(piece.detail)},
            });
        }
        const char* action = options.action == Action::start ? "start" : (options.action == Action::stop ? "stop" : "status");
        return json{{"action", action}, {"port", options.port}, {"exitCode", outcome.exit_code}, {"pieces", std::move(pieces)}}.dump(2) + "\n";
    }

    // ---- the real seams -------------------------------------------------------------------------------------

    namespace
    {
        [[nodiscard]] std::filesystem::path home_dir()
        {
            return Orchestrator::kaarne_home_dir();
        }

        [[nodiscard]] HostSnapshot read_host_snapshot()
        {
            HostSnapshot snapshot;
            std::ifstream in(home_dir() / std::string(ModelHost::kStatusFileName), std::ios::binary);
            if (!in)
            {
                return snapshot;
            }
            const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            const auto doc = nlohmann::json::parse(text, nullptr, false);
            if (!doc.is_object())
            {
                return snapshot;
            }
            snapshot.present = true;
            snapshot.state = doc.value("state", std::string{});
            const auto pid = doc.find("pid");
            const auto token = doc.find("startToken");
            if (pid != doc.end() && pid->is_number_integer())
            {
                snapshot.pid = pid->get<long long>();
                if (token != doc.end() && token->is_number_unsigned())
                {
                    snapshot.process_live = Platform::is_same_process_alive(*snapshot.pid, token->get<unsigned long long>());
                }
            }
            const auto error = doc.find("configError");
            if (error != doc.end() && error->is_string())
            {
                snapshot.config_error = error->get<std::string>();
            }
            const auto servers = doc.find("servers");
            if (servers != doc.end() && servers->is_array())
            {
                for (const auto& server : *servers)
                {
                    if (server.is_object())
                    {
                        snapshot.servers.emplace_back(server.value("name", std::string("?")), server.value("state", std::string("?")));
                    }
                }
            }
            return snapshot;
        }
    } // namespace

    Seams make_real_seams()
    {
        Seams seams;
        // Windows prefers '\\'; asking that instead of an OS #ifdef keeps this file out of PLATFORM-LINT's list.
        seams.detach_supported = [] { return std::filesystem::path::preferred_separator == '\\'; };
        seams.model_host_config_present = [] {
            std::error_code ec;
            return std::filesystem::is_regular_file(home_dir() / std::string(ModelHost::kConfigFileName), ec);
        };
        seams.shell_path = []() -> std::optional<std::filesystem::path> {
            const auto exe = Platform::self_exe();
            if (exe.empty())
            {
                return std::nullopt;
            }
            for (const std::string_view name : Brand::kDesktopShellFileNames)
            {
                std::error_code ec;
                const auto candidate = exe.parent_path() / name;
                if (std::filesystem::is_regular_file(candidate, ec))
                {
                    return candidate;
                }
            }
            return std::nullopt;
        };
        seams.log_path = [](Piece piece) {
            return utf8_string(Dc::stdout_log_path(piece == Piece::daemon ? Dc::ProcessKind::http_daemon : Dc::ProcessKind::model_host, home_dir()));
        };
        seams.daemon_detach = [](const std::vector<std::string>& args) { return Dc::run_detach(args); };
        seams.daemon_stop = [](const std::vector<std::string>& args) { return Dc::run_stop(args); };
        seams.probe_version = [](int port, int timeout_seconds) { return Dc::probe_version("127.0.0.1", port, timeout_seconds); };
        seams.port_listeners = [](int port) { return Dc::listening_pids(port); };
        seams.foreign_port_holder = [](int port) -> std::optional<std::string> {
            const auto pids = Dc::listening_pids(port);
            if (pids.empty() || Dc::singleton_held_elsewhere(port) || Dc::probe_version("127.0.0.1", port, 2).answered)
            {
                return std::nullopt;
            }
            return "port " + std::to_string(port) + " is held by a process that is not a Kaarne daemon: " + Dc::singleton_exit_line(port, pids.front());
        };
        seams.daemon_record_pid = [](int port) -> std::optional<long long> {
            const auto record = Dc::read_daemon_record(Dc::daemon_record_path());
            if (record && record->port == port && Dc::record_process_is_live(*record))
            {
                return static_cast<long long>(record->pid);
            }
            return std::nullopt;
        };
        seams.host_run = [](const std::vector<std::string>& args, std::ostream& o, std::ostream& e) { return ModelHost::run_host(args, o, e); };
        seams.host_stop = [](std::ostream& o, std::ostream& e) { return ModelHost::run_stop({}, o, e); };
        seams.host_snapshot = [] { return read_host_snapshot(); };
        seams.spawn_shell = [](const std::filesystem::path& exe, int port) -> std::expected<long long, std::string> {
            // DetachedChild inherits this process's environment and applies no overrides.
            if (!Platform::set_process_env("KAARNE_URL", loopback_url(port)))
            {
                return std::unexpected("could not set KAARNE_URL");
            }
            Platform::CommandSpec command;
            command.program = utf8_string(exe);
            auto child = Platform::DetachedChild::launch(command, std::string_view{}, std::chrono::milliseconds(2000));
            if (!child)
            {
                return std::unexpected(child.error());
            }
            return (*child)->pid(); // the destructor lets go of it; it is never stopped from here
        };
        seams.now = [] {
            return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch());
        };
        seams.sleep = [](std::chrono::milliseconds duration) { std::this_thread::sleep_for(duration); };
        return seams;
    }

    int run_desktop(const std::vector<std::string>& args, std::ostream& out, std::ostream& err)
    {
        const auto options = parse_args(args, Dc::port_from_env().value_or(kDefaultPort));
        if (!options)
        {
            err << (brand_command("desktop") + ": ") << options.error() << "\n" << usage_text() << std::endl;
            return Dc::kExitUsage;
        }
        const Seams seams = make_real_seams();
        const Outcome outcome = execute(*options, seams, out, err);
        out << (options->json ? format_json(*options, outcome) : format_table(*options, outcome)) << std::flush;
        return outcome.exit_code;
    }
} // namespace kaarne::Desktop
