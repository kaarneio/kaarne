// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/RemoteAccess/Status.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <filesystem>
#include <sstream>

namespace kaarne::RemoteAccess
{
    namespace
    {
        [[nodiscard]] std::string lower(std::string_view text)
        {
            std::string out(text);
            std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            return out;
        }

        [[nodiscard]] std::string trim(std::string_view text)
        {
            while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front())))
            {
                text.remove_prefix(1);
            }
            while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back())))
            {
                text.remove_suffix(1);
            }
            return std::string(text);
        }

        // "10.77.0.2/32" -> "10.77.0.2".
        [[nodiscard]] std::string bare_address(std::string_view address)
        {
            const auto slash = address.find('/');
            return trim(slash == std::string_view::npos ? address : address.substr(0, slash));
        }

        [[nodiscard]] bool is_dotted_quad(std::string_view text)
        {
            int parts = 1;
            int digits = 0;
            for (const char c : text)
            {
                if (c == '.')
                {
                    if (digits == 0 || ++parts > 4)
                    {
                        return false;
                    }
                    digits = 0;
                }
                else if (std::isdigit(static_cast<unsigned char>(c)) && ++digits <= 3)
                {
                    continue;
                }
                else
                {
                    return false;
                }
            }
            return parts == 4 && digits > 0;
        }

        [[nodiscard]] bool is_loopback_bind(std::string_view bind)
        {
            const std::string host = lower(bind);
            return host == "localhost" || host == "::1" || host == "[::1]" || host.rfind("127.", 0) == 0;
        }

        [[nodiscard]] std::filesystem::path netsh_program(std::string_view system_root)
        {
            return system_root.empty() ? std::filesystem::path("netsh") : std::filesystem::path(system_root) / "System32" / "netsh.exe";
        }

        [[nodiscard]] FirewallReport parse_netsh_answer(const RunResult& result, std::string_view rule_name);
    } // namespace

    std::string_view firewall_state_name(FirewallState state)
    {
        switch (state)
        {
        case FirewallState::Present: return "present";
        case FirewallState::Absent: return "absent";
        case FirewallState::Unavailable: return "unavailable";
        case FirewallState::NotApplicable: return "not_applicable";
        }
        return "unavailable";
    }

    std::vector<std::string> netsh_show_rule_args(std::string_view rule_name)
    {
        return {"advfirewall", "firewall", "show", "rule", "name=" + std::string(rule_name)};
    }

    FirewallReport parse_netsh_show_rule(const RunResult& result, std::string_view rule_name)
    {
        FirewallReport report = parse_netsh_answer(result, rule_name);
        report.name = std::string(rule_name);
        return report;
    }

    namespace
    {
    FirewallReport parse_netsh_answer(const RunResult& result, std::string_view rule_name)
    {
        FirewallReport report;
        if (!result.started)
        {
            report.state = FirewallState::Unavailable;
            report.reason = result.error.empty() ? "netsh could not be started" : "netsh could not be started: " + result.error;
            return report;
        }
        if (result.timed_out)
        {
            report.state = FirewallState::Unavailable;
            report.reason = "netsh did not answer in time";
            return report;
        }

        const std::string needle = lower(rule_name);
        bool named = false;
        bool ruler = false;
        std::istringstream lines(result.output);
        for (std::string line; std::getline(lines, line);)
        {
            const std::string text = trim(line);
            if (text.empty())
            {
                continue;
            }
            if (text.size() >= 10 && text.find_first_not_of('-') == std::string::npos)
            {
                ruler = true;
                continue;
            }
            const auto colon = text.find(':');
            if (colon == std::string::npos)
            {
                continue;
            }
            const std::string value = trim(std::string_view(text).substr(colon + 1));
            const std::string key = lower(trim(std::string_view(text).substr(0, colon)));
            if (lower(value) == needle)
            {
                named = true; // the "Rule Name:" row, in whatever language netsh printed it
            }
            else if (key == "enabled")
            {
                report.enabled = lower(value) == "yes";
            }
            else if (key == "remoteip")
            {
                report.remote_ip = value;
            }
            else if (key == "protocol")
            {
                report.protocol = value;
            }
            else if (key == "localport")
            {
                report.local_port = value;
            }
        }

        if (named && ruler)
        {
            report.state = FirewallState::Present;
            return report;
        }
        report = FirewallReport{};
        // netsh exits 1 and prints "No rules match the specified criteria." when no rule carries the name; a localized
        // Windows prints another sentence but still exits non-zero and names no rule.
        if (lower(result.output).find("no rules match") != std::string::npos || (result.exit_code != 0 && !named))
        {
            report.state = FirewallState::Absent;
            return report;
        }
        report.state = FirewallState::Unavailable;
        report.reason = "netsh answered, but not with the rule or a 'no rules match' line";
        return report;
    }
    } // namespace

    FirewallReport read_firewall_rule(bool windows, const RunFn& run, std::string_view system_root, std::chrono::milliseconds timeout)
    {
        if (!windows)
        {
            FirewallReport report;
            report.state = FirewallState::NotApplicable;
            report.reason = "no Windows Firewall rule to look for on this OS";
            return report;
        }
        if (!run)
        {
            FirewallReport report;
            report.state = FirewallState::Unavailable;
            report.reason = "netsh could not be run";
            return report;
        }
        const std::filesystem::path program = netsh_program(system_root);
        return parse_netsh_show_rule(run(program, netsh_show_rule_args(kFirewallRuleName), timeout), kFirewallRuleName);
    }

    std::vector<std::string> firewall_rules_to_delete(bool windows, const RunFn& run, std::string_view system_root, std::chrono::milliseconds timeout)
    {
        std::vector<std::string> names;
        if (!windows || !run)
        {
            return names;
        }
        const std::filesystem::path program = netsh_program(system_root);
        if (parse_netsh_show_rule(run(program, netsh_show_rule_args(kFirewallRuleName), timeout), kFirewallRuleName).state != FirewallState::Absent)
        {
            names.emplace_back(kFirewallRuleName);
        }
        return names;
    }

    std::string netsh_add_rule_command(int port, std::string_view subnet, bool single_line)
    {
        if (port < 1 || port > 65535)
        {
            return {};
        }
        // "a.b.c.d/n": nothing but a dotted quad and a prefix length reaches the command line.
        const auto slash = subnet.find('/');
        if (slash == std::string_view::npos || !is_dotted_quad(subnet.substr(0, slash)))
        {
            return {};
        }
        const std::string_view prefix = subnet.substr(slash + 1);
        int bits = -1;
        const auto parsed = std::from_chars(prefix.data(), prefix.data() + prefix.size(), bits);
        if (prefix.empty() || parsed.ec != std::errc{} || parsed.ptr != prefix.data() + prefix.size() || bits < 0 || bits > 32)
        {
            return {};
        }
        // The printed `add` names the NEW rule; the legacy one is only read (and deleted by hand).
        const std::string head = "netsh advfirewall firewall add rule name=\"" + std::string(kFirewallRuleName) + "\"";
        const std::string middle = "dir=in action=allow protocol=TCP localport=" + std::to_string(port);
        const std::string tail = "remoteip=" + std::string(subnet) + " profile=any";
        if (single_line)
        {
            return head + " " + middle + " " + tail;
        }
        return head + " ^\n  " + middle + " ^\n  " + tail;
    }

    std::string netsh_delete_rule_command(std::string_view rule_name)
    {
        return "netsh advfirewall firewall delete rule name=\"" + std::string(rule_name) + "\"";
    }

    DaemonReach daemon_reach(const DaemonInfo& daemon)
    {
        DaemonReach reach;
        const std::string where = daemon.bind + ":" + std::to_string(daemon.port);
        if (is_loopback_bind(daemon.bind))
        {
            reach.note = "daemon binds " + where + " (loopback only) -- a tunnel peer cannot reach it; set KAARNE_HTTP_BIND=0.0.0.0 and restart";
            return reach;
        }
        reach.reachable_over_tunnel = true;
        if (daemon.lan_scope == "mobile")
        {
            reach.note = "daemon binds " + where + ", KAARNE_LAN_SCOPE=mobile -> tunnel peers get the phone surface only";
        }
        else
        {
            reach.note = "daemon binds " + where + ", KAARNE_LAN_SCOPE=" + (daemon.lan_scope.empty() ? std::string("full") : daemon.lan_scope) +
                         " -> tunnel peers get everything a LAN peer may use; set KAARNE_LAN_SCOPE=mobile to narrow them";
        }
        return reach;
    }

    std::vector<PeerStatus> peer_status(const std::vector<StatusPeer>& peers, const std::vector<DeviceSeenRow>& devices)
    {
        std::vector<PeerStatus> out;
        out.reserve(peers.size());
        for (const auto& peer : peers)
        {
            PeerStatus status{.label = peer.label, .address = peer.address, .seen_over_tunnel = std::nullopt, .device_label = {}};
            const std::string address = bare_address(peer.address);
            if (!address.empty())
            {
                for (const auto& row : devices)
                {
                    if (row.last_used_at.empty() || row.last_remote_addr != address)
                    {
                        continue;
                    }
                    // "YYYY-MM-DD HH:MM:SS" sorts as text; the first of equal times stays.
                    if (!status.seen_over_tunnel || row.last_used_at > *status.seen_over_tunnel)
                    {
                        status.seen_over_tunnel = row.last_used_at;
                        status.device_label = row.label;
                    }
                }
            }
            out.push_back(std::move(status));
        }
        return out;
    }

    std::size_t peers_seen(const std::vector<PeerStatus>& peers)
    {
        return static_cast<std::size_t>(
            std::count_if(peers.begin(), peers.end(), [](const PeerStatus& peer) { return peer.seen_over_tunnel.has_value(); }));
    }

    std::string wg_show_command(std::string_view tunnel_name)
    {
        return "wg show " + std::string(tunnel_name);
    }

    nlohmann::json to_json(const StatusReport& report)
    {
        nlohmann::json firewall = nlohmann::json::object();
        firewall["name"] = report.firewall.name.empty() ? std::string(kFirewallRuleName) : report.firewall.name;
        firewall["state"] = std::string(firewall_state_name(report.firewall.state));
        if (!report.firewall.reason.empty())
        {
            firewall["reason"] = report.firewall.reason;
        }
        if (report.firewall.state == FirewallState::Present)
        {
            if (report.firewall.enabled)
            {
                firewall["enabled"] = *report.firewall.enabled;
            }
            if (!report.firewall.remote_ip.empty())
            {
                firewall["remoteIp"] = report.firewall.remote_ip;
            }
            if (!report.firewall.protocol.empty())
            {
                firewall["protocol"] = report.firewall.protocol;
            }
            if (!report.firewall.local_port.empty())
            {
                firewall["localPort"] = report.firewall.local_port;
            }
        }

        nlohmann::json daemon = nullptr;
        if (report.daemon)
        {
            const DaemonReach reach = daemon_reach(*report.daemon);
            daemon = nlohmann::json{{"bind", report.daemon->bind},
                {"port", report.daemon->port},
                {"lanScope", report.daemon->lan_scope},
                {"reachableOverTunnel", reach.reachable_over_tunnel},
                {"note", reach.note}};
        }

        nlohmann::json peers = nlohmann::json::array();
        for (const auto& peer : report.peers)
        {
            nlohmann::json item = {{"label", peer.label}, {"address", peer.address}, {"seenOverTunnel", nullptr}};
            if (peer.seen_over_tunnel)
            {
                item["seenOverTunnel"] = *peer.seen_over_tunnel;
                item["deviceLabel"] = peer.device_label;
            }
            peers.push_back(std::move(item));
        }

        return nlohmann::json{{"firewallRule", std::move(firewall)},
            {"daemon", std::move(daemon)},
            {"peers", std::move(peers)},
            {"peersSeen", peers_seen(report.peers)},
            {"handshakes", "not_read"},
            {"wgShowCommand", wg_show_command(report.tunnel_name)}};
    }

    StatusReport assemble_status(
        const DetectReport& detected, const DetectOptions& options, std::string_view system_root, const std::vector<DeviceSeenRow>& devices)
    {
        StatusReport status;
        // The tunnel that matched; else the record's; else the option (no tunnel and no record: nothing to show).
        const std::string matched = matched_tunnel_name(detected);
        status.tunnel_name = !matched.empty() ? matched : detected.record ? detected.record->tunnel_name : options.tunnel_name;
        status.firewall = read_firewall_rule(options.windows, options.run, system_root, options.run_timeout);
        status.daemon = detected.daemon;
        std::vector<StatusPeer> peers;
        if (detected.record)
        {
            peers.reserve(detected.record->peers.size());
            for (const auto& peer : detected.record->peers)
            {
                peers.push_back({peer.label, peer.address});
            }
        }
        status.peers = peer_status(peers, devices);
        return status;
    }

    void overlay_status(nlohmann::json& report, const StatusReport& status)
    {
        nlohmann::json shown = to_json(status);
        for (const char* key : {"firewallRule", "peers", "peersSeen", "wgShowCommand"})
        {
            report[key] = std::move(shown.at(key));
        }
        if (!shown.at("daemon").is_null())
        {
            report["daemon"] = std::move(shown.at("daemon"));
        }
    }
} // namespace kaarne::RemoteAccess
