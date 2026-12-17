// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include <chrono>
#include <filesystem>
#include <functional>
#include <optional>
#include <ostream>
#include <string>
#include <string_view>
#include <vector>

#include "kaarne/Brand.hpp"
#include "kaarne/Platform/NetworkInfo.hpp"
#include "kaarne/Platform/PlatformName.hpp"
#include "kaarne/RemoteAccess/Record.hpp"

#include <nlohmann/json.hpp>

// `kaarne remote-access detect [--json]` and GET /api/instance/remote-access.
//
// One READ-ONLY, UNPRIVILEGED probe of "is WireGuard here, is there a Kaarne tunnel, is it up":
//   Windows: %ProgramFiles%\WireGuard\wireguard.exe + wg.exe (then PATH); the `WireGuardTunnel$*` services
//            (the service control manager, enumerate-only); the adapter named like the tunnel and its address
//            (GetAdaptersAddresses).
//   Linux:   `wg` on PATH; /etc/wireguard exists (existence only -- the directory is root-only); the links
//            `ip -d link show type wireguard` lists, their addresses from getifaddrs.
// The ONLY process Kaarne runs is `wg --version` (plus `ip -d link show type wireguard` on Linux). It never
// elevates, never reads a key, never runs `wg show` (that needs Administrator), never writes anything.
//
// HERMETIC: everything the host would be asked is a field of DetectOptions (directories, the service query, the
// adapter list, the process run), so a test drives either OS branch from fakes. environment_options() is the one
// place that fills them from this machine.
namespace kaarne::RemoteAccess
{
    inline constexpr std::string_view kCommandWord = "remote-access";
    // The tunnel name: what the wizard creates, the install file
    // <default>.conf, a record written by the install. Detection looks for the record's tunnelName first, then this one.
    inline constexpr std::string_view kTunnelName = Brand::kProductName;
    inline constexpr std::string_view kDefaultTunnelName = kTunnelName;
    inline constexpr std::string_view kServicePrefix = "WireGuardTunnel$";

    enum class State
    {
        NotInstalled,
        InstalledNoTunnel,
        TunnelDown,
        TunnelUp,
    };

    // "not_installed" | "installed_no_tunnel" | "tunnel_down" | "tunnel_up".
    [[nodiscard]] std::string_view state_name(State state);

    // One finished run of a child process. started=false: it could not be started (error says why).
    struct RunResult
    {
        bool started = false;
        bool timed_out = false;
        int exit_code = -1;
        std::string output;
        std::string error;
    };
    using RunFn = std::function<RunResult(
        const std::filesystem::path& program, const std::vector<std::string>& args, std::chrono::milliseconds timeout)>;

    // R2: a child run that writes `input` to the child's stdin and then closes it -- how `wg pubkey` is fed a private
    // key (never on a command line). Keys.hpp's generate_key_pair uses it, so a test answers `genkey` / `pubkey` with
    // fakes and can assert the key never appeared in `args`.
    using RunInputFn = std::function<RunResult(const std::filesystem::path& program, const std::vector<std::string>& args,
        std::string_view input, std::chrono::milliseconds timeout)>;

    // A Windows service as the service control manager shows it: the full name ("WireGuardTunnel$kaarne") and its
    // state word ("running", "stopped", "start_pending", "stop_pending", "paused", ...).
    using ServiceEntry = Platform::ServiceEntry;
    using ServiceQueryFn = std::function<std::vector<ServiceEntry>()>;

    // A network adapter: its name ("kaarne") and its IPv4 addresses as "10.77.0.1/24".
    using AdapterEntry = Platform::NetworkAdapter;
    using AdapterListFn = std::function<std::vector<AdapterEntry>()>;

    // What the running daemon listens on. Known to the route (it IS the daemon); the CLI derives it from the
    // environment a daemon started from this shell would read, or leaves it out.
    struct DaemonInfo
    {
        std::string bind;      // "0.0.0.0", "127.0.0.1", ...
        int port = 0;
        std::string lan_scope; // "full" | "mobile"
    };

    struct DetectOptions
    {
        // Which branch to run. Defaults to the host's own; a test sets it to drive the other one from fakes.
        bool windows = std::string_view(Platform::platform_name()) == "windows";

        // Windows: the folders searched first for wireguard.exe / wg.exe (<ProgramFiles>/WireGuard), then path_dirs.
        std::vector<std::filesystem::path> program_files_dirs;
        // The PATH entries (Linux: plus the sbin folders `ip` lives in). Empty entries are skipped: the current
        // directory is never searched.
        std::vector<std::filesystem::path> path_dirs;
        // Linux: existence of this directory is all that is read (it is root-only); <dir>/<tunnel>.conf is stat'd.
        std::filesystem::path etc_wireguard_dir = "/etc/wireguard";

        // The tunnel Kaarne's wizard creates (R2/R3). Compared case-insensitively. Only a NON-default value
        // (a test) is a candidate of its own, ahead of the record's name; see tunnel_name_candidates.
        std::string tunnel_name = std::string(kDefaultTunnelName);
        // The bound on `wg --version` / `ip ...`.
        std::chrono::milliseconds run_timeout{8000};

        // The seams. An unset function behaves as "nothing found" / "could not run".
        ServiceQueryFn query_services;
        AdapterListFn list_adapters;
        RunFn run;
        // R2: the stdin-fed run key generation uses (`wg genkey`, `wg pubkey`). Unset: keys cannot be generated.
        RunInputFn run_input;

        // R2: the public record (<KAARNE_HOME>/remote-access.json). Empty: not read (the report's record is null).
        std::filesystem::path record_path;

        std::optional<DaemonInfo> daemon;
    };

    struct WireguardReport
    {
        bool found = false;
        std::string version;           // the dotted version token from `wg --version`; empty when none was read
        std::string path;              // wireguard.exe (Windows) / wg (Linux); wg.exe's path when wireguard.exe is absent
        std::string wg_path;           // wg / wg.exe; empty when absent
        std::string version_text;      // the first line `wg --version` printed (bounded)
        std::string error;             // why the version could not be read; empty when it was
        std::optional<bool> config_dir_exists; // Linux: /etc/wireguard exists; nullopt on Windows
    };

    struct TunnelReport
    {
        std::string name;          // "kaarne" (the service name without its WireGuardTunnel$ prefix / the link name)
        std::string service_state; // Windows: the service state word; Linux: "up" | "down" (link) | "configured" (conf only)
        bool is_kaarne = false;
    };

    struct AdapterReport
    {
        bool present = false;
        std::string address; // first IPv4 of the Kaarne adapter ("10.77.0.1/24"); empty when none
    };

    struct DetectReport
    {
        State state = State::NotInstalled;
        std::string os; // "windows" | "linux"
        WireguardReport wireguard;
        std::vector<TunnelReport> tunnels;
        AdapterReport adapter;
        std::optional<DaemonInfo> daemon;
        std::optional<Record> record; // R2: nullopt when the file is absent, unreadable or invalid
        std::string record_error;     // why an existing record could not be read; empty otherwise

        // The names looked for, in order (tunnel_name_candidates); the first one present won (its tunnels[] entry
        // is_kaarne).
        std::vector<std::string> tunnel_candidates;
    };

    // The tunnel names detection looks for, in order: options.tunnel_name when it is not the default (a test),
    // the record's tunnelName, kTunnelName -- de-duplicated case-insensitively (the first spelling stays). Pure.
    [[nodiscard]] std::vector<std::string> tunnel_name_candidates(const DetectOptions& options, const std::optional<Record>& record);

    // The name of the tunnel detection matched (the is_kaarne entry of tunnels[]); empty when none did.
    [[nodiscard]] std::string matched_tunnel_name(const DetectReport& report);

    // Test seam (production never calls it): while set, environment_options() returns `options` instead of reading
    // this machine -- how the route and CLI-word cases run without touching the real WireGuard install. Process-wide,
    // so only a case that needs it sets it, and it resets it (nullopt) before it ends.
    void set_environment_options_for_test(std::optional<DetectOptions> options);

    // The options for THIS machine: PATH and ProgramFiles from the environment, the real service query, the real
    // adapter list, the real process run (and, R2, the stdin-fed run and <KAARNE_HOME>/remote-access.json), and the
    // daemon section from KAARNE_HTTP_BIND/PORT + KAARNE_LAN_SCOPE when KAARNE_HTTP_PORT is set.
    [[nodiscard]] DetectOptions environment_options();

    // The real process run (AgentProcess, bounded; killed at the bound). environment_options() installs it.
    [[nodiscard]] RunResult run_process(
        const std::filesystem::path& program, const std::vector<std::string>& args, std::chrono::milliseconds timeout);

    // A daemon section from Server::http_listen_url() ("http://0.0.0.0:8779") and the lan scope word; nullopt when
    // the URL carries no port (the daemon has not bound yet).
    [[nodiscard]] std::optional<DaemonInfo> daemon_from_listen_url(std::string_view listen_url, std::string_view lan_scope);

    // `ip -d link show type wireguard` -> the link names with their up flag. Pure; public for the tests.
    struct LinkEntry
    {
        std::string name;
        bool up = false;
    };
    [[nodiscard]] std::vector<LinkEntry> parse_ip_links(std::string_view text);

    [[nodiscard]] DetectReport detect(const DetectOptions& options);

    // {"schema":1,"state":...,"os":...,"wireguard":{found,version,path,wgPath,versionText,error,configDirExists},
    //  "tunnels":[{name,serviceState,isKaarne}],"tunnel":{...the matched tunnel or null},"adapter":{present,address},
    //  "record":{tunnelName,subnet,port,endpointHost,createdAt,createdBy,peers[{label,address,publicKey,createdAt}]}|null,
    //  "recordError":string|null,"firewallRule":null,"daemon":{bind,port,lanScope}|null,"handshakes":"not_read"}.
    // record is the public record (R2; null when the file is absent or unreadable -- recordError says why for the
    // latter); firewallRule is null here -- GET /api/instance/remote-access overlays R4's Status onto it (R4c:
    // firewallRule{...}, peers[], peersSeen, wgShowCommand, and the daemon's reachableOverTunnel + note).
    [[nodiscard]] nlohmann::json to_json(const DetectReport& report);
    [[nodiscard]] std::string to_text(const DetectReport& report);

    // `kaarne remote-access <detect|help>`: args are everything after "remote-access". Returns the exit code: no verb
    // -> usage on err, 2; help -> usage on out, 0; unknown verb -> 2; `detect [--json]` prints the report and
    // returns 0 whether or not WireGuard is installed (2 on a bad argument).
    [[nodiscard]] const std::string& usage();
    [[nodiscard]] int run(const std::vector<std::string>& args, std::ostream& out, std::ostream& err, const DetectOptions& options);
    [[nodiscard]] int run(const std::vector<std::string>& args, std::ostream& out, std::ostream& err);
} // namespace kaarne::RemoteAccess
