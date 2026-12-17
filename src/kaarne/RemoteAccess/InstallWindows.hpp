// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include <chrono>
#include <condition_variable>
#include <expected>
#include <filesystem>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "kaarne/RemoteAccess/Detect.hpp"
#include "kaarne/RemoteAccess/Record.hpp"
#include "kaarne/RemoteAccess/Wizard.hpp"

// The Administrator step.
// Windows only, POC:
//
//   Kaarne writes the UNMASKED PC config to <LOCALAPPDATA>\Kaarne\tmp\kaarne.conf (no other file there is
//   ever touched), readable by the current user ONLY, and
//   OPENS the WireGuard app (ShellExecute of wireguard.exe, NO arguments). The user imports the file there ("Import
//   tunnel(s) from file", UAC once handled by WireGuard itself) and presses WireGuard's "delete the file". Kaarne starts
//   NO elevated child process and never runs /installtunnelservice (option B is deliberately not implemented).
//
// The file is removed by POST .../install/cleanup, by a 10-minute timer, on a new install (one file only) and when the
// manager is destroyed. present() is the truth the route reports as tempFile{present}.
//
// Remove renders text only (remove_plan): `wireguard.exe /uninstalltunnelservice <matched tunnel>` and the netsh delete-rule line
// for the user's Administrator prompt; nothing elevated is ever run by Kaarne. Linux renders the wg-quick / systemd
// lines (linux_install_lines / remove_plan) and installs nothing.
//
// HERMETIC: the three things the host would be asked are seams -- the user-only write (the ACL), the app launch (the
// exec) and the clock -- so a test drives everything from fakes. The real ones (windows_seams) are never used by a
// test; the real exec is the one place wireguard.exe is started, and no test or CI step reaches it.
//
// NO KEY IN ANY LOG: this module logs through Options::log, one word and a path per line, never the config text.
namespace kaarne::RemoteAccess
{
    // The install file is named after the tunnel the wizard creates --
    // WireGuard for Windows turns the file stem into the tunnel (and the service WireGuardTunnel$<stem>) -- so
    // "<kDefaultTunnelName>.conf" = "kaarne.conf". The per-user folder it is written to is <LOCALAPPDATA>\Kaarne\tmp.
    [[nodiscard]] std::string install_file_name();
    inline constexpr std::string_view kInstallTempFolder = "Kaarne";
    // <local_app_data>\Kaarne\tmp; an empty root -> an empty path (the manager reports temp_dir_unavailable).
    [[nodiscard]] std::filesystem::path install_temp_dir(const std::filesystem::path& local_app_data);
    inline constexpr std::chrono::seconds kInstallFileLifetime{10 * 60};

    // The exec seam: what is launched. `program` is wireguard.exe, `args` is EMPTY for option A. started=false: it
    // could not be launched (error says why).
    struct LaunchResult
    {
        bool started = false;
        std::string error;
    };
    using LaunchFn = std::function<LaunchResult(const std::filesystem::path& program, const std::vector<std::string>& args)>;

    // The ACL seam: create `path` (it must not exist; a stale one was removed first) with exactly `content`, readable and
    // writable by the CURRENT USER ONLY (Windows: a protected DACL with one allow entry for the user's SID, applied at
    // creation so there is no window with the inherited ACL). The error never echoes `content`.
    using PrivateWriteFn = std::function<std::expected<void, std::string>(const std::filesystem::path& path, std::string_view content)>;

    using WallTimePoint = std::chrono::system_clock::time_point;
    using SteadyTimePoint = std::chrono::steady_clock::time_point;
    using WallClockFn = std::function<WallTimePoint()>;
    using SteadyClockFn = std::function<SteadyTimePoint()>;
    using LogFn = std::function<void(const std::string& line)>;
    // <LOCALAPPDATA>\Kaarne\tmp (the manager appends install_file_name()).
    using TempDirFn = std::function<std::filesystem::path()>;

    struct InstallSeams
    {
        TempDirFn temp_dir;
        PrivateWriteFn write_private;
        LaunchFn launch;
    };

    struct InstallResult
    {
        std::filesystem::path path;
        std::string expires_at; // ISO-8601 UTC, "2026-10-26T08:00:00Z"
    };

    struct InstallError
    {
        int status = 500;
        std::string code; // "not_supported" | "temp_dir_unavailable" | "write_failed" | "launch_failed"
        std::string message;
    };

    class InstallManager
    {
    public:
        struct Options
        {
            InstallSeams seams;
            WallClockFn wall_now;      // default system_clock::now (only for the expiresAt text)
            SteadyClockFn steady_now;  // default steady_clock::now (the expiry decision)
            std::chrono::seconds lifetime = kInstallFileLifetime;
            LogFn log;                 // default: none
            // Start the real timer thread that deletes the file when it is due. A test sets false and drives expire_due()
            // with a fake steady clock.
            bool run_timer_thread = true;
        };

        explicit InstallManager(Options options);
        ~InstallManager();
        InstallManager(const InstallManager&) = delete;
        InstallManager& operator=(const InstallManager&) = delete;

        // Writes `config` (the unmasked PC config; the caller wipes its copy afterwards), then launches `wireguard_exe`
        // with no arguments. A launch failure deletes the file again before the error is returned.
        [[nodiscard]] std::expected<InstallResult, InstallError> install(std::string_view config, const std::filesystem::path& wireguard_exe);

        // Deletes the file. True when a file was deleted now; false when none was there.
        bool cleanup();

        // True while the file is on disk (a stale entry, e.g. WireGuard's "delete the file" button, reads false).
        [[nodiscard]] bool present();

        // Deletes the file if its lifetime is over (what the timer thread calls). True when it deleted one.
        bool expire_due();

        [[nodiscard]] std::filesystem::path file_path();

    private:
        struct Armed
        {
            std::filesystem::path path;
            std::chrono::steady_clock::time_point due;
        };

        [[nodiscard]] std::chrono::steady_clock::time_point steady_now() const;
        [[nodiscard]] std::chrono::system_clock::time_point wall_now() const;
        bool remove_locked(const char* why);
        void timer_loop();

        Options options_;
        std::mutex mutex_;
        std::condition_variable wake_;
        std::optional<Armed> armed_;
        bool stopping_ = false;
        std::thread timer_;
    };

    // The pieces a route needs.
    // The real seams for THIS machine. Windows: %LOCALAPPDATA%\Kaarne\tmp, a CreateFile with a one-user DACL, and
    // ShellExecuteW "open". Elsewhere: every seam answers "not supported". Never called from a test.
    [[nodiscard]] InstallSeams windows_seams();

    // The daemon's one manager (real seams, 10 minutes, timer thread), created on first use; `log` is only read on that
    // first call. set_install_manager_for_test swaps it (nullptr restores the real one on the next call).
    [[nodiscard]] InstallManager& install_manager(const LogFn& log = {});
    void set_install_manager_for_test(InstallManager* manager);

    // The public record for a finished install: tunnel name, subnet, port, endpoint host and each phone's label /
    // tunnel address / PUBLIC key. A summary carries no private key, so none can reach remote-access.json.
    // `tunnel_name` is the tunnel detection MATCHED (the install route passes it); the default is the wizard's name.
    [[nodiscard]] Record record_from_summary(const WizardSummary& summary, std::string_view created_by, std::string_view created_at_iso,
        std::string_view tunnel_name = kDefaultTunnelName);

    // "2026-10-26T08:00:00Z".
    [[nodiscard]] std::string format_iso_utc(std::chrono::system_clock::time_point at);

    // ---- the text Remove / Linux render (nothing here is ever run by Kaarne) -------------------------------------------

    struct RemovePlan
    {
        std::string os;                 // "windows" | "linux"
        std::vector<std::string> lines; // for the user's Administrator / root prompt
        std::string note;
    };
    // Windows: `wireguard.exe /uninstalltunnelservice <tunnel>` and one netsh_delete_rule_command(<rule>) per rule in
    // `rule_names` (the rules FOUND, firewall_rules_to_delete; none found -> no delete line). Linux: the systemd
    // lines (rule_names unused). `tunnel_name` is the tunnel detection matched -- the caller never passes the default.
    [[nodiscard]] RemovePlan remove_plan(bool windows, std::string_view tunnel_name, const std::vector<std::string>& rule_names);
    // Linux install lines (root): install the file 0600, enable wg-quick@<tunnel>. Empty tunnel names are refused with {}.
    [[nodiscard]] std::vector<std::string> linux_install_lines(std::string_view tunnel_name);
} // namespace kaarne::RemoteAccess
