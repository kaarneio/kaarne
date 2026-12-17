// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/RemoteAccess/InstallWindows.hpp"

#include "kaarne/Env.hpp"
#include "kaarne/Platform/UserFile.hpp"
#include "kaarne/RemoteAccess/Detect.hpp"
#include "kaarne/RemoteAccess/Status.hpp"
#include "kaarne/Utf8Path.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <memory>
#include <system_error>

namespace kaarne::RemoteAccess
{
    namespace
    {
        namespace fs = std::filesystem;

        [[nodiscard]] bool valid_tunnel_name(std::string_view name)
        {
            if (name.empty() || name.size() > 32)
            {
                return false;
            }
            return std::all_of(name.begin(), name.end(), [](char c) {
                const auto u = static_cast<unsigned char>(c);
                return std::isalnum(u) != 0 || c == '_' || c == '-';
            });
        }

        InstallManager* g_test_manager = nullptr;
        std::mutex g_manager_mutex;

    } // namespace

    // ---- the install file's name and folder --------------------------------------------------------------

    std::string install_file_name()
    {
        return std::string(kDefaultTunnelName) + ".conf";
    }

    fs::path install_temp_dir(const fs::path& local_app_data)
    {
        if (local_app_data.empty())
        {
            return {};
        }
        return local_app_data / std::string(kInstallTempFolder) / "tmp";
    }

    // ---- the real seams ---------------------------------------------------------------------------------------------

    InstallSeams windows_seams()
    {
        InstallSeams seams;
        // %LOCALAPPDATA%\Kaarne\tmp; unset elsewhere, which the manager reports as temp_dir_unavailable. The old
        // per-user folder of the earlier name is not read, and a leftover file there is not touched.
        seams.temp_dir = []() -> fs::path {
            const auto base = kaarne::getenv_string("LOCALAPPDATA");
            if (!base || base->empty())
            {
                return {};
            }
            return install_temp_dir(kaarne::path_from_utf8(*base));
        };
        seams.write_private = Platform::write_user_only_file;
        seams.launch = [](const fs::path& program, const std::vector<std::string>& args) -> LaunchResult {
            if (!args.empty())
            {
                return {false, "the WireGuard app is opened without arguments"};
            }
            const Platform::OpenApplicationResult opened = Platform::open_application(program);
            return {opened.started, opened.error};
        };
        return seams;
    }

    // ---- the manager ------------------------------------------------------------------------------------------------

    InstallManager::InstallManager(Options options) : options_(std::move(options))
    {
        if (options_.run_timer_thread)
        {
            timer_ = std::thread([this] { timer_loop(); });
        }
    }

    InstallManager::~InstallManager()
    {
        {
            std::lock_guard lock(mutex_);
            stopping_ = true;
        }
        wake_.notify_all();
        if (timer_.joinable())
        {
            timer_.join();
        }
        std::lock_guard lock(mutex_);
        remove_locked("shutdown");
    }

    std::chrono::steady_clock::time_point InstallManager::steady_now() const
    {
        return options_.steady_now ? options_.steady_now() : std::chrono::steady_clock::now();
    }

    std::chrono::system_clock::time_point InstallManager::wall_now() const
    {
        return options_.wall_now ? options_.wall_now() : std::chrono::system_clock::now();
    }

    bool InstallManager::remove_locked(const char* why)
    {
        if (!armed_)
        {
            return false;
        }
        std::error_code ec;
        const bool removed = fs::remove(armed_->path, ec);
        if (options_.log)
        {
            options_.log(std::string("remote-access-install-file-removed why=") + why + (ec ? " error=" + ec.message() : std::string()));
        }
        armed_.reset();
        return removed;
    }

    void InstallManager::timer_loop()
    {
        std::unique_lock lock(mutex_);
        while (!stopping_)
        {
            if (!armed_)
            {
                wake_.wait(lock);
                continue;
            }
            // The remaining time is measured on the INJECTED clock and waited out relatively, so a frozen test clock
            // makes this a long idle wait (woken by the destructor), never a spin.
            const auto remaining = armed_->due - steady_now();
            if (remaining <= std::chrono::steady_clock::duration::zero())
            {
                remove_locked("timer");
                continue;
            }
            wake_.wait_for(lock, remaining);
        }
    }

    std::expected<InstallResult, InstallError> InstallManager::install(std::string_view config, const fs::path& wireguard_exe)
    {
        const InstallSeams& seams = options_.seams;
        if (!seams.temp_dir || !seams.write_private || !seams.launch)
        {
            return std::unexpected(InstallError{501, "not_supported", "The tunnel install is not available on this platform."});
        }
        std::lock_guard lock(mutex_);
        const fs::path dir = seams.temp_dir();
        if (dir.empty())
        {
            return std::unexpected(InstallError{500, "temp_dir_unavailable", "The per-user temporary folder (%LOCALAPPDATA%\\" + std::string(kInstallTempFolder) + "\\tmp) could not be determined."});
        }
        std::error_code ec;
        fs::create_directories(dir, ec);
        if (ec)
        {
            return std::unexpected(InstallError{500, "temp_dir_unavailable", "The temporary folder could not be created: " + ec.message()});
        }
        // One file only: a stale one (an earlier run, a file the timer has not reached yet) goes first.
        remove_locked("replaced");
        const fs::path path = dir / install_file_name();
        fs::remove(path, ec);

        if (auto written = seams.write_private(path, config); !written)
        {
            fs::remove(path, ec); // a partial file must not stay behind
            return std::unexpected(InstallError{500, "write_failed", "The temporary tunnel file could not be written: " + written.error()});
        }
        armed_ = Armed{path, steady_now() + options_.lifetime};
        if (options_.log)
        {
            options_.log("remote-access-install-file-written path=" + kaarne::utf8_string(path));
        }
        if (auto launched = seams.launch(wireguard_exe, {}); !launched.started)
        {
            remove_locked("launch-failed");
            return std::unexpected(InstallError{502, "launch_failed", "The WireGuard app could not be opened: " + launched.error});
        }
        wake_.notify_all(); // the timer thread re-reads the due time
        return InstallResult{path, format_iso_utc(wall_now() + options_.lifetime)};
    }

    bool InstallManager::cleanup()
    {
        std::lock_guard lock(mutex_);
        return remove_locked("cleanup");
    }

    bool InstallManager::expire_due()
    {
        std::lock_guard lock(mutex_);
        if (armed_ && steady_now() >= armed_->due)
        {
            return remove_locked("timer");
        }
        return false;
    }

    bool InstallManager::present()
    {
        std::lock_guard lock(mutex_);
        if (!armed_)
        {
            return false;
        }
        if (steady_now() >= armed_->due)
        {
            remove_locked("timer");
            return false;
        }
        std::error_code ec;
        if (!fs::exists(armed_->path, ec))
        {
            armed_.reset(); // the user pressed WireGuard's "delete the file"
            return false;
        }
        return true;
    }

    fs::path InstallManager::file_path()
    {
        std::lock_guard lock(mutex_);
        return armed_ ? armed_->path : fs::path{};
    }

    // ---- the daemon's manager ---------------------------------------------------------------------------------------

    InstallManager& install_manager(const LogFn& log)
    {
        std::lock_guard lock(g_manager_mutex);
        if (g_test_manager != nullptr)
        {
            return *g_test_manager;
        }
        static InstallManager real([&] {
            InstallManager::Options options;
            options.seams = windows_seams();
            options.log = log;
            return options;
        }());
        return real;
    }

    void set_install_manager_for_test(InstallManager* manager)
    {
        std::lock_guard lock(g_manager_mutex);
        g_test_manager = manager;
    }

    Record record_from_summary(const WizardSummary& summary, std::string_view created_by, std::string_view created_at_iso, std::string_view tunnel_name)
    {
        Record record;
        record.tunnel_name = std::string(tunnel_name.empty() ? kDefaultTunnelName : tunnel_name);
        record.subnet = summary.plan.subnet;
        record.port = summary.plan.port;
        record.endpoint_host = summary.plan.endpoint_host;
        record.created_at = std::string(created_at_iso);
        record.created_by = std::string(created_by);
        for (const auto& peer : summary.peers)
        {
            record.peers.push_back({peer.label, peer.address, peer.public_key, std::string(created_at_iso)});
        }
        return record;
    }

    std::string format_iso_utc(std::chrono::system_clock::time_point at)
    {
        // Pure calendar arithmetic (no gmtime): portable and free of any OS call.
        const auto seconds = std::chrono::floor<std::chrono::seconds>(at);
        const auto days = std::chrono::floor<std::chrono::days>(seconds);
        const std::chrono::year_month_day date{days};
        const std::chrono::hh_mm_ss<std::chrono::seconds> time_of_day{seconds - days};
        char buffer[40] = {};
        std::snprintf(buffer, sizeof(buffer), "%04d-%02u-%02uT%02d:%02d:%02dZ", static_cast<int>(date.year()),
            static_cast<unsigned>(date.month()), static_cast<unsigned>(date.day()), static_cast<int>(time_of_day.hours().count()),
            static_cast<int>(time_of_day.minutes().count()), static_cast<int>(time_of_day.seconds().count()));
        return buffer;
    }

    // ---- rendered text ----------------------------------------------------------------------------------------------

    RemovePlan remove_plan(bool windows, std::string_view tunnel_name, const std::vector<std::string>& rule_names)
    {
        RemovePlan plan;
        plan.os = windows ? "windows" : "linux";
        if (!valid_tunnel_name(tunnel_name))
        {
            plan.note = "The tunnel name is not a plain name; nothing is rendered.";
            return plan;
        }
        const std::string name(tunnel_name);
        if (windows)
        {
            plan.lines = {"wireguard.exe /uninstalltunnelservice " + name};
            for (const auto& rule_name : rule_names)
            {
                plan.lines.push_back(netsh_delete_rule_command(rule_name));
            }
            plan.note = "Run these in an Administrator prompt. Kaarne runs nothing elevated; DELETE the record afterwards to turn remote access off in Kaarne.";
        }
        else
        {
            plan.lines = {"sudo systemctl disable --now wg-quick@" + name, "sudo rm /etc/wireguard/" + name + ".conf"};
            plan.note = "Run these as root. Kaarne runs nothing; DELETE the record afterwards to turn remote access off in Kaarne.";
        }
        return plan;
    }

    std::vector<std::string> linux_install_lines(std::string_view tunnel_name)
    {
        if (!valid_tunnel_name(tunnel_name))
        {
            return {};
        }
        const std::string name(tunnel_name);
        return {"sudo install -m 600 " + name + ".conf /etc/wireguard/" + name + ".conf", "sudo systemctl enable --now wg-quick@" + name};
    }
} // namespace kaarne::RemoteAccess
