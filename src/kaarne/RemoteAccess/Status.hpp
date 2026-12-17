// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include <chrono>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "kaarne/RemoteAccess/Detect.hpp"

#include <nlohmann/json.hpp>

// The facts the tunnel-status card and
// `kaarne doctor`'s remote_access check share:
//   - the Windows Firewall rule "Kaarne mobile over WireGuard", read by NAME with the unprivileged
//     `netsh advfirewall firewall show rule name=...` (Linux: skipped with a reason);
//   - the exact `netsh ... add rule` / `delete rule` lines the wizard's step 4 renders for the user to run;
//   - the daemon's bind / port / lan scope (the DaemonInfo the caller took from the running server) and what it means
//     for the tunnel;
//   - per peer, "seen over the tunnel": the newest device_token row whose last_remote_addr is the peer's tunnel
//     address -> its last_used_at (a read of the rows the caller already listed -- DeviceTokenStore, read only);
//   - the handshake answer: Kaarne does NOT read it -- `wg show` needs Administrator and Kaarne never
//     elevates -- so the report carries the command, `wg show kaarne`, for the user to run elevated.
//
// SELF-CONTAINED: peers arrive as already-parsed {label, address}; the netsh run is an injectable RunFn (the only
// process this module starts is the real `netsh ... show rule`, an unprivileged read). No key is ever read or printed.
namespace kaarne::RemoteAccess
{
    // The firewall rule's name. No code creates, renames or deletes a rule; the
    // printed `add` line names it.
    inline constexpr std::string_view kFirewallRuleName = "Kaarne mobile over WireGuard";

    // ---- the firewall rule ---------------------------------------------------------------------------------------

    enum class FirewallState
    {
        Present,
        Absent,
        Unavailable,   // Windows, but netsh could not be run / answered something unreadable (reason says why)
        NotApplicable, // not Windows: there is no netsh rule to look for (reason says so)
    };

    // "present" | "absent" | "unavailable" | "not_applicable".
    [[nodiscard]] std::string_view firewall_state_name(FirewallState state);

    struct FirewallReport
    {
        FirewallState state = FirewallState::NotApplicable;
        std::string name;           // The rule name FOUND (Present); the new name when absent; the name asked last otherwise
        std::string reason;         // set for Unavailable / NotApplicable
        std::optional<bool> enabled; // Present: the "Enabled:" row, when netsh printed it
        std::string remote_ip;      // Present: the "RemoteIP:" row as printed ("10.77.0.0/255.255.255.0")
        std::string protocol;       // "TCP"
        std::string local_port;     // "8779"
    };

    // netsh's answer to `show rule name=<rule_name>` -> a report (its `name` is rule_name). Pure; public for the tests.
    //   finished with rule_name on a "Rule Name:" row (and the dashed ruler) -> Present, with the rows read;
    //   "No rules match the specified criteria." (or any exit-1 answer that names no rule) -> Absent;
    //   not started / timed out / exit 0 without the rule -> Unavailable.
    [[nodiscard]] FirewallReport parse_netsh_show_rule(const RunResult& result, std::string_view rule_name);

    // Windows only. Runs <SystemRoot>\System32\netsh.exe (found via `system_root`, else "netsh" on PATH) through `run`;
    // `windows` false -> NotApplicable without running anything. Asks kFirewallRuleName (one netsh run).
    [[nodiscard]] FirewallReport read_firewall_rule(
        bool windows, const RunFn& run, std::string_view system_root, std::chrono::milliseconds timeout = std::chrono::milliseconds(8000));

    // For the remove plan: asks kFirewallRuleName (one netsh run on Windows, none elsewhere) and returns it when a `delete`
    // line should be printed for it -- netsh showed the rule, or its answer could not be read (it may exist). Empty when
    // not Windows or when netsh said "no rules match".
    [[nodiscard]] std::vector<std::string> firewall_rules_to_delete(
        bool windows, const RunFn& run, std::string_view system_root, std::chrono::milliseconds timeout = std::chrono::milliseconds(8000));

    // The arguments of the show call (exposed so a test can assert the exact, shell-free argument vector).
    [[nodiscard]] std::vector<std::string> netsh_show_rule_args(std::string_view rule_name);

    // The lines step 4 renders. `add` is the block:
    //   netsh advfirewall firewall add rule name="Kaarne mobile over WireGuard" ^
    //     dir=in action=allow protocol=TCP localport=8779 ^
    //     remoteip=10.77.0.0/24 profile=any
    // (single_line: the same on one line, for Copy). Empty when the port is out of 1..65535 or the subnet is not a
    // plain "a.b.c.d/n" -- nothing odd is ever put in a command line the user pastes into an Administrator prompt.
    [[nodiscard]] std::string netsh_add_rule_command(int port, std::string_view subnet, bool single_line = false);
    // (the add line names kFirewallRuleName.)
    // netsh advfirewall firewall delete rule name="<rule_name>" -- the rule that was FOUND.
    [[nodiscard]] std::string netsh_delete_rule_command(std::string_view rule_name);

    // ---- the daemon ----------------------------------------------------------------------------------------------

    struct DaemonReach
    {
        bool reachable_over_tunnel = false; // the bind is not loopback-only
        std::string note;                   // one line for the card / doctor
    };
    // 127.0.0.1 / ::1 / localhost bind: not reachable from a tunnel peer. Otherwise reachable, and the note says what
    // the lan scope means ("mobile": phone surface only; "full": every route a LAN peer may use).
    [[nodiscard]] DaemonReach daemon_reach(const DaemonInfo& daemon);

    // ---- peers: "seen over the tunnel" ---------------------------------------------------------------------------

    // A peer as the record holds it; only what status needs.
    struct StatusPeer
    {
        std::string label;
        std::string address; // "10.77.0.2" (a "/32" suffix is ignored)
    };

    struct PeerStatus
    {
        std::string label;
        std::string address;
        std::optional<std::string> seen_over_tunnel; // last_used_at of the newest matching device row; nullopt = never
        std::string device_label;                    // that row's label; empty when never seen
    };

    // The three device_token columns the join reads (DeviceTokenStore's DeviceTokenRecord carries them; the caller
    // copies them over, so this module needs no database headers).
    struct DeviceSeenRow
    {
        std::string label;
        std::string last_remote_addr; // empty = never used
        std::string last_used_at;     // "YYYY-MM-DD HH:MM:SS" UTC; empty = never used
    };

    // The newest (by last_used_at, ties: the first in `devices`) row with last_remote_addr == the peer's address and a
    // non-empty last_used_at. Rows are only read.
    [[nodiscard]] std::vector<PeerStatus> peer_status(const std::vector<StatusPeer>& peers, const std::vector<DeviceSeenRow>& devices);

    // ---- the whole report ----------------------------------------------------------------------------------------

    struct StatusReport
    {
        std::string tunnel_name = std::string(kDefaultTunnelName);
        FirewallReport firewall;
        std::optional<DaemonInfo> daemon;
        std::vector<PeerStatus> peers;
    };

    // "wg show kaarne" -- what the user runs in an Administrator prompt for the per-peer handshake ages.
    [[nodiscard]] std::string wg_show_command(std::string_view tunnel_name);

    // {"firewallRule":{"name","state","reason"?,"enabled"?,"remoteIp"?,"protocol"?,"localPort"?},
    //  "daemon":{"bind","port","lanScope","reachableOverTunnel","note"}|null,
    //  "peers":[{"label","address","seenOverTunnel":null|"<last_used_at>","deviceLabel"?}],
    //  "peersSeen":n,"handshakes":"not_read","wgShowCommand":"wg show <tunnel>"}. No key anywhere. firewallRule.name is the
    //  report's name (the rule found), kFirewallRuleName when the report carries none.
    [[nodiscard]] nlohmann::json to_json(const StatusReport& report);

    [[nodiscard]] std::size_t peers_seen(const std::vector<PeerStatus>& peers);

    // The status of one detection, for GET /api/instance/remote-access.
    //   tunnel:   the tunnel detection matched, else the record's tunnelName, else options.tunnel_name;
    //   firewall: read_firewall_rule(options.windows, options.run, system_root, options.run_timeout) -- one or two netsh
    //             runs, through the same seam `wg --version` uses (a fake in tests; nothing starts when not Windows);
    //   daemon:   the DaemonInfo the detection already carries;
    //   peers:    the record's peers (none when there is no record) joined with `devices` through peer_status.
    // `devices` is the caller's copy of the device rows (DeviceTokenStore stays out of this module); an unreadable
    // device list is passed empty, which reads as "never seen".
    [[nodiscard]] StatusReport assemble_status(
        const DetectReport& detected, const DetectOptions& options, std::string_view system_root, const std::vector<DeviceSeenRow>& devices);

    // Overlays to_json(status) onto the detection report: "firewallRule" replaces its null, "daemon" gains
    // reachableOverTunnel + note (same bind/port/lanScope, null stays null), and "peers", "peersSeen" and
    // "wgShowCommand" are added ("handshakes" is already "not_read").
    void overlay_status(nlohmann::json& report, const StatusReport& status);
} // namespace kaarne::RemoteAccess
