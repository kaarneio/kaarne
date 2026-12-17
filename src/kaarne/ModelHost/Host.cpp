// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Brand.hpp"
#include "kaarne/ModelHost/Host.hpp"

#include "kaarne/DaemonControl.hpp"
#include "kaarne/Env.hpp"
#include "kaarne/ModelHost/DeletionReaper.hpp"
#include "kaarne/ModelHost/DeviceSampler.hpp"
#include "kaarne/ModelHost/ModelHostClient.hpp"
#include "kaarne/ModelHost/ModelHostProcess.hpp"
#include "kaarne/ModelHost/OllamaAdmin.hpp"
#include "kaarne/ModelHost/Pull.hpp"
#include "kaarne/ModelHost/ServerKey.hpp"
#include "kaarne/ModelHost/Store.hpp"
#include "kaarne/Orchestrator/RootsConfig.hpp"
#include "kaarne/Platform/Paths.hpp"
#include "kaarne/Platform/ProcessTable.hpp"
#include "kaarne/Platform/Terminal.hpp"
#include "kaarne/Platform/Time.hpp"
#include "kaarne/Utf8Path.hpp"

#include <nlohmann/json.hpp>

#include <ctime>
#include <iostream>
#include <memory>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <stop_token>
#include <system_error>
#include <thread>

// See Host.hpp and
// ModelHostProcess.hpp.
namespace kaarne::ModelHost
{
    namespace
    {
        namespace Dc = kaarne::DaemonControl;

        std::stop_token g_process_stop_token; // set once by main.cpp before any thread exists

        const std::string kRunUsage = "usage: " + Brand::brand_command("model-host run [--config <path>] [--detach]");

        [[nodiscard]] std::string utc_now_text()
        {
            const std::time_t now = std::time(nullptr);
            std::tm utc{};
            char stamp[32] = "";
            if (Platform::utc_tm(now, utc))
            {
                std::strftime(stamp, sizeof(stamp), "%Y-%m-%dT%H:%M:%SZ", &utc);
            }
            return stamp;
        }

        [[nodiscard]] std::optional<std::string> read_text(const std::filesystem::path& path)
        {
            std::ifstream in(path, std::ios::binary);
            if (!in)
            {
                return std::nullopt;
            }
            return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        }

        struct Paths
        {
            std::filesystem::path home;
            std::filesystem::path record;
            std::filesystem::path stdout_log;
            std::filesystem::path status;
            Dc::ControlTarget target;
        };

        [[nodiscard]] Paths paths_for_this_home()
        {
            Paths paths;
            paths.home = Orchestrator::kaarne_home_dir();
            paths.record = Dc::record_path(Dc::ProcessKind::model_host, paths.home);
            paths.stdout_log = Dc::stdout_log_path(Dc::ProcessKind::model_host, paths.home);
            paths.status = paths.home / kStatusFileName;
            paths.target = Dc::model_host_target(paths.home);
            return paths;
        }
    } // namespace

    void set_process_stop_token(std::stop_token token)
    {
        g_process_stop_token = std::move(token);
    }

    int run_host(const std::vector<std::string>& args, std::ostream& out, std::ostream& err)
    {
        std::optional<std::filesystem::path> config_arg;
        bool detach = false;
        bool detached_child = false;
        for (std::size_t i = 0; i < args.size(); ++i)
        {
            const std::string& arg = args[i];
            if (arg == "--config" && i + 1 < args.size() && !args[i + 1].empty())
            {
                config_arg = path_from_utf8(args[++i]);
            }
            else if (arg == Dc::kDetachFlag)
            {
                detach = true;
            }
            else if (arg == kDetachedChildFlag)
            {
                detached_child = true;
            }
            else
            {
                err << Brand::brand_command("model-host run: unexpected argument \"") << arg << "\"\n" << kRunUsage << "\n";
                return Dc::kExitUsage;
            }
        }
        if (detach && detached_child)
        {
            err << Brand::brand_command("model-host run: --detach and ") << kDetachedChildFlag << " together\n" << kRunUsage << "\n";
            return Dc::kExitUsage;
        }

        const Paths paths = paths_for_this_home();
        std::filesystem::path config_path = config_arg ? *config_arg : paths.home / kConfigFileName;
        {
            std::error_code ec;
            const auto absolute = std::filesystem::absolute(config_path, ec);
            if (!ec)
            {
                config_path = absolute;
            }
        }

        if (detach)
        {
            Dc::DetachRequest request;
            request.target = paths.target;
            request.child_args = {"model-host", "run", kDetachedChildFlag, "--config", utf8_string(config_path)};
            request.record = paths.record;
            request.stdout_log = paths.stdout_log;
            request.label = Brand::brand_command("model-host run --detach");
            request.what = "model host";
            request.stop_hint = Brand::brand_command("model-host stop");
            return Dc::detach_process(request, out, err).exit_code;
        }

        // One model host per KAARNE_HOME, decided before anything is touched.
        Dc::PortSingleton singleton;
        std::string singleton_error;
        switch (singleton.acquire(paths.target, singleton_error))
        {
        case Dc::PortSingleton::State::acquired:
            break;
        case Dc::PortSingleton::State::held_elsewhere:
        {
            const auto record = Dc::read_daemon_record(paths.record);
            const bool live = record && Dc::record_process_is_live(*record);
            err << "model-host-singleton: another model host owns KAARNE_HOME " << utf8_string(paths.home) << " (pid "
                << (live ? std::to_string(record->pid) : std::string("unknown")) << ") -- exiting" << std::endl;
            return Dc::kExitSingleton;
        }
        case Dc::PortSingleton::State::error:
            err << Brand::brand_command("model-host run: warning -- no singleton (") << singleton_error << "); make sure only one model host runs for "
                << utf8_string(paths.home) << std::endl;
            break;
        }

        // A predecessor killed hard left its children running: its status
        // file names them. Ours by (pid, start token) only.
        const long long self = Platform::current_pid();
        const RecoveryResult recovery = recover_recorded_children(paths.status, self);
        for (const auto& line : recovery.lines)
        {
            out << line << std::endl;
        }

        HostOptions options;
        options.config_path = config_path;
        options.status_path = paths.status;
        options.log_dir = paths.home / kServerLogDirName;
        options.recovered = recovery.lines;
        options.generated_key = [home = paths.home](const std::string& name) { return ensure_server_key(home, name); }; // R2: generateKey entries
        options.post_ready = make_post_ready_hook(); // R-2: derived Ollama model / llama-server /props read-back
        install_device_facts(options, config_path);  // F-1: the sampled device block + the per-server fit estimate
        // S-2: pendingDownloads[] / downloads[] / markedForDeletion[] in the status (a cache the tick refreshes) and the
        // store's DeletionReaper (this process holds the store: the only one that deletes from it).
        const auto store_in_force = [config_path, home = paths.home] {
            return resolve_model_store_for(config_path, home / "config.json", [](const std::string& name) { return getenv_string(name.c_str()); });
        };
        auto activity = std::make_shared<StoreActivity>(StoreActivity::Options{paths.home, store_in_force, std::chrono::milliseconds{2000}});
        DeletionReaperOptions reaper_options;
        reaper_options.store = store_in_force;
        reaper_options.config_path = config_path;
        reaper_options.log = [&out](const std::string& line) { out << line << std::endl; };
        auto reaper = std::make_shared<DeletionReaper>(std::move(reaper_options));
        options.status_extras = [activity] { return activity->text(); };
        options.on_tick = [activity, reaper] {
            (void)reaper->tick();
            activity->refresh();
        };
        auto host = ModelHostProcess::create(std::move(options));

        std::stop_source stop;
        Dc::StopCommandListener listener;
        std::string note;
        const std::string listen_error = listener.start(
            paths.target, paths.home, [&stop] { stop.request_stop(); }, note, [&out](const std::string& line) { out << line << std::endl; });
        if (!listen_error.empty())
        {
            err << Brand::brand_command("model-host run: warning -- `") + Brand::brand_command("model-host stop` cannot reach this process (") << listen_error << ")" << std::endl;
        }
        std::stop_callback on_process_stop(g_process_stop_token, [&stop] { stop.request_stop(); });

        // Written once the stop listener runs: a record means "stoppable".
        Dc::DaemonRecord record;
        record.pid = static_cast<std::uint32_t>(self);
        record.port = 0;
        record.creation_time = Dc::current_process_creation_time();
        record.exe = utf8_string(Platform::self_exe());
        record.stdout_log = detached_child ? utf8_string(paths.stdout_log) : std::string{};
        record.detached = detached_child;
        record.started_at = utc_now_text();
        if (!Dc::write_daemon_record(paths.record, record))
        {
            err << Brand::brand_command("model-host run: warning -- could not write ") << utf8_string(paths.record) << std::endl;
        }
        out << Brand::brand_command("model-host: running pid=") << self << " home=" << utf8_string(paths.home) << " config=" << utf8_string(config_path)
            << " status=" << utf8_string(paths.status) << (note.empty() ? std::string{} : " (" + note + ")") << std::endl;

        // Registered with a Kaarne server -> the control client
        // polls it on its own thread (it reaches `host` only through
        // post_control/set_control_status and files; see ModelHostClient.hpp).
        // Declared after `host`, so it is joined before `host` is destroyed.
        std::unique_ptr<ModelHostClient> client;
        std::jthread client_thread;
        if (const auto registration = load_registration(paths.home); !registration)
        {
            err << Brand::brand_command("model-host run: not connecting to a Kaarne server -- ") << registration.error() << std::endl;
            host->set_control_status(ControlStatus{.server = {}, .state = "not_registered", .last_error = registration.error(), .last_command_id = {}});
        }
        else if (*registration)
        {
            ClientOptions client_options;
            client_options.server_url = (*registration)->server_url;
            client_options.token = (*registration)->token;
            client_options.config_path = config_path;
            client_options.status_path = paths.status;
            client_options.applied_path = paths.home / kAppliedCommandsFileName;
            client_options.log = [&out](const std::string& line) { out << line << std::endl; };
            client = std::make_unique<ModelHostClient>(std::move(client_options), *host);
            client_thread = std::jthread([&client, &stop](std::stop_token own) {
                std::stop_source both;
                std::stop_callback on_own(own, [&both] { both.request_stop(); });
                std::stop_callback on_host(stop.get_token(), [&both] { both.request_stop(); });
                client->run(both.get_token());
            });
        }

        host->run(stop.get_token()); // returns after every server stopped and the status says so
        if (client_thread.joinable())
        {
            client_thread.request_stop();
            client_thread.join(); // at most one in-flight request's timeout
        }
        out << Brand::brand_command("model-host: servers stopped; exiting") << std::endl;
        listener.stop();
        (void)Dc::remove_daemon_record_if_owned(paths.record, record.pid, record.creation_time);
        singleton.release();
        return 0;
    }

    int run_register(const std::vector<std::string>& args, std::ostream& out, std::ostream& err)
    {
        return run_register_in(
            Orchestrator::kaarne_home_dir(), args, [](const std::string& name) { return getenv_string(name.c_str()); }, out, err);
    }

    int run_key(const std::vector<std::string>& args, std::ostream& out, std::ostream& err)
    {
        return run_key_in(Orchestrator::kaarne_home_dir(), args, out, err);
    }

    int run_pull(const std::vector<std::string>& args, std::ostream& out, std::ostream& err)
    {
        PullCliEnv env;
        env.home = Orchestrator::kaarne_home_dir();
        env.in = &std::cin;
        env.in_is_terminal = Platform::stdin_is_terminal();
        env.stop = g_process_stop_token;
        return run_pull_cli(args, env, out, err);
    }

    int run_serve(const std::vector<std::string>& args, std::ostream& out, std::ostream& err)
    {
        return run_serve_cli(args, StoreCliEnv{Orchestrator::kaarne_home_dir(), brand_env("MODEL_STORE"), {}, {}}, out, err);
    }

    int run_rm(const std::vector<std::string>& args, std::ostream& out, std::ostream& err)
    {
        return run_rm_cli(args, StoreCliEnv{Orchestrator::kaarne_home_dir(), brand_env("MODEL_STORE"), {}, {}}, out, err);
    }

    int run_status(const std::vector<std::string>& args, std::ostream& out, std::ostream& err)
    {
        if (!args.empty())
        {
            err << Brand::brand_command("model-host status: unexpected argument \"") << args.front() << "\"\nusage: " + Brand::brand_command("model-host status\n");
            return Dc::kExitUsage;
        }
        const Paths paths = paths_for_this_home();
        const auto text = read_text(paths.status);
        if (!text)
        {
            out << Brand::brand_command("model-host status: no status file at ") << utf8_string(paths.status) << " (the model host has not run in this KAARNE_HOME)"
                << std::endl;
            return Dc::kExitAlreadyRunningOrNothingToStop;
        }
        out << *text;
        if (!text->empty() && text->back() != '\n')
        {
            out << "\n";
        }
        const auto doc = nlohmann::json::parse(*text, nullptr, false);
        if (doc.is_object() && doc.value("state", std::string{}) != "stopped")
        {
            const auto pid = doc.find("pid");
            const auto token = doc.find("startToken");
            if (pid != doc.end() && pid->is_number_integer() && token != doc.end() && token->is_number_unsigned()
                && !Platform::is_same_process_alive(pid->get<long long>(), token->get<unsigned long long>()))
            {
                out << "note: the model host that wrote this (pid " << pid->get<long long>()
                    << ") is not running; the next `" + Brand::brand_command("model-host run` stops any server it left behind") << std::endl;
            }
        }
        if (doc.is_object())
        {
            const auto control = doc.find("control");
            if (control != doc.end() && control->is_object() && control->value("state", std::string{}) == "unauthorised")
            {
                out << "note: unauthorised -- the Kaarne server refused this model host's token (401); it no longer polls for commands "
                       "(the model servers keep running). Register again, then restart the model host."
                    << std::endl;
            }
        }
        return 0;
    }

    int run_stop(const std::vector<std::string>& args, std::ostream& out, std::ostream& err)
    {
        if (!args.empty())
        {
            err << Brand::brand_command("model-host stop: unexpected argument \"") << args.front() << "\"\nusage: " + Brand::brand_command("model-host stop\n");
            return Dc::kExitUsage;
        }
        const Paths paths = paths_for_this_home();
        Dc::StopRequest request;
        request.target = paths.target;
        request.home = paths.home;
        request.record = paths.record;
        request.label = Brand::brand_command("model-host stop");
        request.what = "model host";
        const int code = Dc::stop_process(request, out, err);
        if (code == 0)
        {
            if (const auto text = read_text(paths.status))
            {
                const auto doc = nlohmann::json::parse(*text, nullptr, false);
                if (doc.is_object())
                {
                    out << Brand::brand_command("model-host stop: status ") << doc.value("state", std::string("unknown")) << " ("
                        << utf8_string(paths.status) << ")" << std::endl;
                }
            }
        }
        return code;
    }
} // namespace kaarne::ModelHost
