// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Brand.hpp"
#include "kaarne/RemoteAccess/Detect.hpp"

#include "kaarne/Env.hpp"
#include "kaarne/Orchestrator/ProcessSupervisor.hpp"
#include "kaarne/Platform/NetworkInfo.hpp"
#include "kaarne/Platform/PlatformName.hpp"
#include "kaarne/Platform/Paths.hpp"
#include "kaarne/Platform/Process.hpp"
#include "kaarne/RemoteAccess/Keys.hpp"
#include "kaarne/Utf8Path.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstdint>
#include <mutex>
#include <sstream>
#include <system_error>

namespace kaarne::RemoteAccess
{
    namespace
    {
        namespace fs = std::filesystem;

        constexpr std::size_t kVersionTextBound = 200;

        [[nodiscard]] std::string lower(std::string_view text)
        {
            std::string out(text);
            std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            return out;
        }

        [[nodiscard]] bool iequals(std::string_view a, std::string_view b)
        {
            return lower(a) == lower(b);
        }

        [[nodiscard]] bool is_runnable_file(const fs::path& path)
        {
            std::error_code ec;
            const auto status = fs::status(path, ec);
            if (ec || !fs::is_regular_file(status))
            {
                return false;
            }
            if (std::string_view(Platform::platform_name()) == "windows")
            {
                return true; // NTFS has no execute bit; the suffix is the rule
            }
            constexpr auto any_exec = fs::perms::owner_exec | fs::perms::group_exec | fs::perms::others_exec;
            return (status.permissions() & any_exec) != fs::perms::none;
        }

        // `file_name` exactly as given (the caller appends ".exe" on the Windows branch): first directory holding it wins.
        [[nodiscard]] std::optional<fs::path> find_file(const std::vector<fs::path>& dirs, const std::string& file_name)
        {
            for (const auto& dir : dirs)
            {
                if (dir.empty())
                {
                    continue;
                }
                const fs::path candidate = dir / file_name;
                if (is_runnable_file(candidate))
                {
                    return candidate;
                }
            }
            return std::nullopt;
        }

        [[nodiscard]] std::vector<fs::path> concat(std::vector<fs::path> first, const std::vector<fs::path>& second)
        {
            first.insert(first.end(), second.begin(), second.end());
            return first;
        }

        // First dotted number ("1.0.20210914" out of "wireguard-tools v1.0.20210914 - https://..."); empty when none.
        [[nodiscard]] std::string extract_dotted_version(const std::string& text)
        {
            const auto is_digit = [](char c) { return std::isdigit(static_cast<unsigned char>(c)) != 0; };
            for (std::size_t i = 0; i < text.size(); ++i)
            {
                if (!is_digit(text[i]) || (i > 0 && (is_digit(text[i - 1]) || text[i - 1] == '.')))
                {
                    continue;
                }
                std::size_t end = i;
                int groups = 1;
                while (end < text.size() && is_digit(text[end]))
                {
                    ++end;
                }
                while (end + 1 < text.size() && text[end] == '.' && is_digit(text[end + 1]))
                {
                    ++groups;
                    ++end;
                    while (end < text.size() && is_digit(text[end]))
                    {
                        ++end;
                    }
                }
                if (groups >= 2)
                {
                    return text.substr(i, end - i);
                }
            }
            return {};
        }

        [[nodiscard]] std::string first_line(const std::string& text)
        {
            std::istringstream lines(text);
            std::string line;
            while (std::getline(lines, line))
            {
                while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t'))
                {
                    line.pop_back();
                }
                if (!line.empty())
                {
                    if (line.size() > kVersionTextBound)
                    {
                        line.resize(kVersionTextBound);
                    }
                    return line;
                }
            }
            return {};
        }

        [[nodiscard]] RunResult run_via(const DetectOptions& options, const fs::path& program, const std::vector<std::string>& args)
        {
            if (!options.run)
            {
                RunResult result;
                result.error = "no process runner configured";
                return result;
            }
            return options.run(program, args, options.run_timeout);
        }

        void read_version(const DetectOptions& options, WireguardReport& wireguard)
        {
            if (wireguard.wg_path.empty())
            {
                wireguard.error = "wg was not found, so the version could not be read";
                return;
            }
            const RunResult result = run_via(options, fs::path(wireguard.wg_path), {"--version"});
            if (!result.started)
            {
                wireguard.error = "could not start: " + result.error;
                return;
            }
            if (result.timed_out)
            {
                wireguard.error = "--version did not exit within " + std::to_string(options.run_timeout.count()) + " ms; killed";
                return;
            }
            wireguard.version = extract_dotted_version(result.output);
            wireguard.version_text = first_line(result.output);
            if (result.exit_code != 0)
            {
                wireguard.error = "--version exited " + std::to_string(result.exit_code);
            }
        }

        [[nodiscard]] std::string first_ipv4(const AdapterEntry& adapter)
        {
            return adapter.addresses.empty() ? std::string() : adapter.addresses.front();
        }

        [[nodiscard]] const AdapterEntry* find_adapter(const std::vector<AdapterEntry>& adapters, const std::string& name)
        {
            for (const auto& adapter : adapters)
            {
                if (iequals(adapter.name, name))
                {
                    return &adapter;
                }
            }
            return nullptr;
        }

        [[nodiscard]] nlohmann::json text_or_null(const std::string& text)
        {
            return text.empty() ? nlohmann::json(nullptr) : nlohmann::json(text);
        }

        [[nodiscard]] nlohmann::json daemon_json(const std::optional<DaemonInfo>& daemon)
        {
            if (!daemon)
            {
                return nullptr;
            }
            return {{"bind", daemon->bind}, {"port", daemon->port}, {"lanScope", daemon->lan_scope}};
        }

        [[nodiscard]] const TunnelReport* kaarne_tunnel(const DetectReport& report)
        {
            for (const auto& tunnel : report.tunnels)
            {
                if (tunnel.is_kaarne)
                {
                    return &tunnel;
                }
            }
            return nullptr;
        }

        [[nodiscard]] std::vector<std::string> split_path_list(const std::string& value)
        {
            std::vector<std::string> parts;
            std::string_view rest = value;
            const char separator = Platform::path_list_separator();
            while (!rest.empty())
            {
                const std::size_t cut = rest.find(separator);
                const std::string_view part = rest.substr(0, cut);
                if (!part.empty())
                {
                    parts.emplace_back(part);
                }
                if (cut == std::string_view::npos)
                {
                    break;
                }
                rest.remove_prefix(cut + 1);
            }
            return parts;
        }

    } // namespace

    std::string_view state_name(State state)
    {
        switch (state)
        {
            case State::NotInstalled:
                return "not_installed";
            case State::InstalledNoTunnel:
                return "installed_no_tunnel";
            case State::TunnelDown:
                return "tunnel_down";
            case State::TunnelUp:
                return "tunnel_up";
        }
        return "not_installed";
    }

    RunResult run_process(const fs::path& program, const std::vector<std::string>& args, std::chrono::milliseconds timeout)
    {
        RunResult result;
        Platform::CommandSpec command;
        command.program = Platform::CommandArg(kaarne::utf8_string(program));
        for (const auto& arg : args)
        {
            command.args.emplace_back(arg);
        }
        auto process = Orchestrator::AgentProcess::spawn(command, "remote-access-detect");
        if (!process)
        {
            result.error = process.error().message;
            return result;
        }
        result.started = true;
        const auto bound_ms = static_cast<int>(std::max<std::chrono::milliseconds::rep>(1, timeout.count()));
        const std::optional<int> exit_code = (*process)->wait(bound_ms);
        if (!exit_code)
        {
            (*process)->kill();
            result.timed_out = true;
            return result;
        }
        result.exit_code = *exit_code;
        result.output = (*process)->read_output();
        return result;
    }

    std::optional<DaemonInfo> daemon_from_listen_url(std::string_view listen_url, std::string_view lan_scope)
    {
        std::string_view rest = listen_url;
        if (const auto scheme = rest.find("://"); scheme != std::string_view::npos)
        {
            rest.remove_prefix(scheme + 3);
        }
        if (const auto slash = rest.find('/'); slash != std::string_view::npos)
        {
            rest = rest.substr(0, slash);
        }
        const auto colon = rest.rfind(':');
        if (colon == std::string_view::npos || colon + 1 >= rest.size())
        {
            return std::nullopt;
        }
        if (const auto bracket = rest.find(']'); bracket != std::string_view::npos && bracket > colon)
        {
            return std::nullopt; // the last ':' sits inside an IPv6 literal: no port
        }
        const std::string_view port_text = rest.substr(colon + 1);
        int port = 0;
        const auto [end, ec] = std::from_chars(port_text.data(), port_text.data() + port_text.size(), port);
        if (ec != std::errc{} || end != port_text.data() + port_text.size() || port < 1 || port > 65535)
        {
            return std::nullopt;
        }
        return DaemonInfo{std::string(rest.substr(0, colon)), port, std::string(lan_scope)};
    }

    std::vector<LinkEntry> parse_ip_links(std::string_view text)
    {
        // `ip -d link show type wireguard` prints, per link, a header line "7: kaarne: <POINTOPOINT,NOARP,UP,LOWER_UP> mtu ..."
        // followed by indented detail lines ("    link/none ...", "    wireguard ...").
        std::vector<LinkEntry> links;
        std::istringstream lines{std::string(text)};
        std::string line;
        while (std::getline(lines, line))
        {
            if (line.empty() || !std::isdigit(static_cast<unsigned char>(line.front())))
            {
                continue;
            }
            const std::size_t first_colon = line.find(':');
            if (first_colon == std::string::npos || first_colon + 1 >= line.size())
            {
                continue;
            }
            std::size_t name_begin = first_colon + 1;
            while (name_begin < line.size() && line[name_begin] == ' ')
            {
                ++name_begin;
            }
            const std::size_t name_end = line.find(':', name_begin);
            if (name_end == std::string::npos || name_end == name_begin)
            {
                continue;
            }
            std::string name = line.substr(name_begin, name_end - name_begin);
            if (const auto at = name.find('@'); at != std::string::npos)
            {
                name.resize(at);
            }
            LinkEntry entry;
            entry.name = std::move(name);
            const std::size_t open = line.find('<', name_end);
            const std::size_t close = open == std::string::npos ? std::string::npos : line.find('>', open);
            if (open != std::string::npos && close != std::string::npos)
            {
                std::istringstream flags(line.substr(open + 1, close - open - 1));
                std::string flag;
                while (std::getline(flags, flag, ','))
                {
                    if (flag == "UP")
                    {
                        entry.up = true;
                    }
                }
            }
            links.push_back(std::move(entry));
        }
        return links;
    }

    namespace
    {
        std::mutex g_test_options_mutex;
        std::optional<DetectOptions> g_test_options;
    } // namespace

    void set_environment_options_for_test(std::optional<DetectOptions> options)
    {
        std::lock_guard lock(g_test_options_mutex);
        g_test_options = std::move(options);
    }

    DetectOptions environment_options()
    {
        {
            std::lock_guard lock(g_test_options_mutex);
            if (g_test_options)
            {
                return *g_test_options;
            }
        }
        DetectOptions options;
        options.run = run_process;
        options.run_input = run_process_with_input;
        options.record_path = default_record_path();
        options.query_services = Platform::list_services;
        options.list_adapters = Platform::list_network_adapters;
        const auto env = [](const char* name) { return kaarne::getenv_string(name).value_or(std::string()); };

        for (const auto& part : split_path_list(env("PATH")))
        {
            options.path_dirs.emplace_back(part);
        }
        if (options.windows)
        {
            for (const char* variable : {"ProgramFiles", "ProgramW6432"})
            {
                const std::string root = env(variable);
                if (!root.empty())
                {
                    const fs::path dir = fs::path(root) / "WireGuard";
                    if (std::find(options.program_files_dirs.begin(), options.program_files_dirs.end(), dir) == options.program_files_dirs.end())
                    {
                        options.program_files_dirs.push_back(dir);
                    }
                }
            }
        }
        else
        {
            // `ip` lives in the sbin folders, which an ordinary user's PATH often lacks.
            for (const char* dir : {"/usr/sbin", "/sbin"})
            {
                options.path_dirs.emplace_back(dir);
            }
        }

        if (const auto port_text = kaarne::brand_env("HTTP_PORT"))
        {
            int port = 0;
            const auto [end, ec] = std::from_chars(port_text->data(), port_text->data() + port_text->size(), port);
            if (ec == std::errc{} && end == port_text->data() + port_text->size() && port >= 1 && port <= 65535)
            {
                const std::string scope = lower(env("KAARNE_LAN_SCOPE"));
                options.daemon = DaemonInfo{kaarne::brand_env("HTTP_BIND").value_or("127.0.0.1"), port, scope.empty() ? "full" : scope};
            }
        }
        return options;
    }

    std::vector<std::string> tunnel_name_candidates(const DetectOptions& options, const std::optional<Record>& record)
    {
        std::vector<std::string> names;
        const auto add = [&names](std::string_view name) {
            if (name.empty())
            {
                return;
            }
            for (const auto& known : names)
            {
                if (iequals(known, name))
                {
                    return;
                }
            }
            names.emplace_back(name);
        };
        if (!iequals(options.tunnel_name, kDefaultTunnelName))
        {
            add(options.tunnel_name);
        }
        if (record)
        {
            add(record->tunnel_name);
        }
        add(kTunnelName);
        return names;
    }

    std::string matched_tunnel_name(const DetectReport& report)
    {
        const TunnelReport* ours = kaarne_tunnel(report);
        return ours == nullptr ? std::string() : ours->name;
    }

    DetectReport detect(const DetectOptions& options)
    {
        DetectReport report;
        report.os = options.windows ? "windows" : "linux";
        report.daemon = options.daemon;

        // The record is read FIRST -- its tunnelName is a candidate ahead of the default name.
        if (!options.record_path.empty())
        {
            auto record = read_record(options.record_path);
            if (record)
            {
                report.record = std::move(*record);
            }
            else
            {
                report.record_error = record.error();
            }
        }
        report.tunnel_candidates = tunnel_name_candidates(options, report.record);
        // The first candidate with a tunnels[] entry wins: that entry becomes Kaarne's. Empty when none matched.
        const auto claim_first_candidate = [&report]() -> std::string {
            for (const auto& candidate : report.tunnel_candidates)
            {
                for (auto& tunnel : report.tunnels)
                {
                    if (iequals(tunnel.name, candidate))
                    {
                        tunnel.is_kaarne = true;
                        return tunnel.name;
                    }
                }
            }
            return {};
        };

        const std::vector<fs::path> search_dirs = concat(options.program_files_dirs, options.path_dirs);
        const std::vector<AdapterEntry> adapters = options.list_adapters ? options.list_adapters() : std::vector<AdapterEntry>{};
        bool service_running = false; // Windows: the Kaarne tunnel's service state
        bool link_up = false;         // Linux: the Kaarne link carries the UP flag
        bool adapter_listed = false;

        if (options.windows)
        {
            const auto wireguard_exe = find_file(search_dirs, "wireguard.exe");
            const auto wg_exe = find_file(search_dirs, "wg.exe");
            report.wireguard.found = wireguard_exe.has_value() || wg_exe.has_value();
            if (wireguard_exe)
            {
                report.wireguard.path = kaarne::utf8_string(*wireguard_exe);
            }
            if (wg_exe)
            {
                report.wireguard.wg_path = kaarne::utf8_string(*wg_exe);
                if (!wireguard_exe)
                {
                    report.wireguard.path = report.wireguard.wg_path;
                }
            }
            if (report.wireguard.found)
            {
                read_version(options, report.wireguard);
            }
            // The tunnels are services whether or not the tools were found: a leftover service with the UI gone
            // is still worth showing, but the state stays not_installed (the install is what the user must fix).
            if (options.query_services)
            {
                for (const auto& service : options.query_services())
                {
                    if (service.name.size() <= kServicePrefix.size() || !iequals(service.name.substr(0, kServicePrefix.size()), kServicePrefix))
                    {
                        continue;
                    }
                    TunnelReport tunnel;
                    tunnel.name = service.name.substr(kServicePrefix.size());
                    tunnel.service_state = service.state;
                    report.tunnels.push_back(std::move(tunnel));
                }
            }
            // The first candidate with a WireGuardTunnel$<name> service wins; its adapter is looked up by that name.
            const std::string matched = claim_first_candidate();
            if (!matched.empty())
            {
                service_running = kaarne_tunnel(report)->service_state == "running";
                if (const AdapterEntry* adapter = find_adapter(adapters, matched))
                {
                    adapter_listed = true;
                    report.adapter.address = first_ipv4(*adapter);
                }
            }
        }
        else
        {
            const auto wg = find_file(options.path_dirs, "wg");
            report.wireguard.found = wg.has_value();
            if (wg)
            {
                report.wireguard.path = kaarne::utf8_string(*wg);
                report.wireguard.wg_path = report.wireguard.path;
                read_version(options, report.wireguard);
            }
            std::error_code ec;
            report.wireguard.config_dir_exists = fs::is_directory(options.etc_wireguard_dir, ec) && !ec;

            // `ip -d link show type wireguard` -- unprivileged; its absence is "no links known", not an error.
            if (report.wireguard.found)
            {
                if (const auto ip = find_file(options.path_dirs, "ip"))
                {
                    const RunResult links = run_via(options, *ip, {"-d", "link", "show", "type", "wireguard"});
                    if (links.started && !links.timed_out && links.exit_code == 0)
                    {
                        for (const auto& link : parse_ip_links(links.output))
                        {
                            TunnelReport tunnel;
                            tunnel.name = link.name;
                            tunnel.service_state = link.up ? "up" : "down";
                            report.tunnels.push_back(std::move(tunnel));
                        }
                    }
                }
                // A link ranks above a bare .conf. First pass: the first candidate,
                // in order, with a link (up or down -- the kernel interface exists, as a Windows service does whatever its
                // state). Only when no candidate has a link: the first with <dir>/<name>.conf (root-only directory, so a
                // failed stat is "unknown", never an error). So a bare .conf never beats a live link of a later candidate.
                std::string matched;
                for (const auto& candidate : report.tunnel_candidates)
                {
                    const auto link = std::find_if(
                        report.tunnels.begin(), report.tunnels.end(), [&candidate](const TunnelReport& t) { return iequals(t.name, candidate); });
                    if (link != report.tunnels.end())
                    {
                        link->is_kaarne = true;
                        matched = link->name;
                        link_up = link->service_state == "up";
                        adapter_listed = true;
                        break;
                    }
                }
                if (matched.empty())
                {
                    for (const auto& candidate : report.tunnel_candidates)
                    {
                        std::error_code stat_ec;
                        if (fs::is_regular_file(options.etc_wireguard_dir / (candidate + ".conf"), stat_ec) && !stat_ec)
                        {
                            report.tunnels.push_back({candidate, "configured", true});
                            matched = candidate;
                            break;
                        }
                    }
                }
                if (adapter_listed)
                {
                    if (const AdapterEntry* adapter = find_adapter(adapters, matched))
                    {
                        report.adapter.address = first_ipv4(*adapter);
                    }
                }
            }
        }
        report.adapter.present = adapter_listed;

        if (!report.wireguard.found)
        {
            report.state = State::NotInstalled;
        }
        else if (kaarne_tunnel(report) == nullptr)
        {
            report.state = State::InstalledNoTunnel;
        }
        else
        {
            const bool carrying = options.windows ? service_running : link_up;
            report.state = (carrying && report.adapter.present && !report.adapter.address.empty()) ? State::TunnelUp : State::TunnelDown;
        }
        return report;
    }

    nlohmann::json to_json(const DetectReport& report)
    {
        nlohmann::json tunnels = nlohmann::json::array();
        for (const auto& tunnel : report.tunnels)
        {
            tunnels.push_back({{"name", tunnel.name}, {"serviceState", tunnel.service_state}, {"isKaarne", tunnel.is_kaarne}});
        }
        const TunnelReport* ours = kaarne_tunnel(report);
        return {{"schema", 1},
            {"state", std::string(state_name(report.state))},
            {"os", report.os},
            {"wireguard",
                {{"found", report.wireguard.found},
                    {"version", text_or_null(report.wireguard.version)},
                    {"path", text_or_null(report.wireguard.path)},
                    {"wgPath", text_or_null(report.wireguard.wg_path)},
                    {"versionText", text_or_null(report.wireguard.version_text)},
                    {"error", text_or_null(report.wireguard.error)},
                    {"configDirExists", report.wireguard.config_dir_exists ? nlohmann::json(*report.wireguard.config_dir_exists) : nlohmann::json(nullptr)}}},
            {"tunnels", std::move(tunnels)},
            {"tunnel", ours == nullptr ? nlohmann::json(nullptr) : nlohmann::json{{"name", ours->name}, {"serviceState", ours->service_state}}},
            {"adapter", {{"present", report.adapter.present}, {"address", text_or_null(report.adapter.address)}}},
            {"record", report.record ? record_to_json(*report.record) : nlohmann::json(nullptr)}, // R2: <KAARNE_HOME>/remote-access.json
            {"recordError", text_or_null(report.record_error)},
            {"firewallRule", nullptr}, // R4c: the route overlays Status (overlay_status) -- this report starts no netsh
            {"daemon", daemon_json(report.daemon)},
            {"handshakes", "not_read"}};
    }

    std::string to_text(const DetectReport& report)
    {
        std::ostringstream text;
        const auto& wireguard = report.wireguard;
        if (!wireguard.found)
        {
            text << "wireguard: not found\n";
        }
        else
        {
            text << "wireguard: found " << (wireguard.version.empty() ? "(version unknown)" : wireguard.version) << " at " << wireguard.path;
            if (!wireguard.wg_path.empty() && wireguard.wg_path != wireguard.path)
            {
                text << " (wg at " << wireguard.wg_path << ")";
            }
            text << "\n";
            if (!wireguard.error.empty())
            {
                text << "  version check: " << wireguard.error << "\n";
            }
        }
        if (wireguard.config_dir_exists)
        {
            text << "config dir: /etc/wireguard " << (*wireguard.config_dir_exists ? "exists" : "does not exist") << "\n";
        }
        if (report.tunnels.empty())
        {
            text << "tunnels: none\n";
        }
        else
        {
            text << "tunnels:";
            bool first = true;
            for (const auto& tunnel : report.tunnels)
            {
                text << (first ? " " : ", ") << (report.os == "windows" ? std::string(kServicePrefix) : std::string()) << tunnel.name << " ("
                     << tunnel.service_state << (tunnel.is_kaarne ? ", Kaarne's" : ", not Kaarne's") << ")";
                first = false;
            }
            text << "\n";
        }
        // Every line names the tunnel that MATCHED; with none, the names that were looked for.
        const std::string matched = matched_tunnel_name(report);
        std::string looked_for;
        for (const auto& candidate : report.tunnel_candidates)
        {
            looked_for += (looked_for.empty() ? "" : " or ") + candidate;
        }
        text << "adapter " << (matched.empty() ? (looked_for.empty() ? std::string(kTunnelName) : looked_for) : matched) << ": "
             << (report.adapter.present ? (report.adapter.address.empty() ? std::string("present, no address") : report.adapter.address + " present")
                                        : std::string("absent"))
             << "\n";
        if (report.record)
        {
            text << "kaarne record: " << report.record->tunnel_name << " " << report.record->subnet << ", endpoint " << report.record->endpoint_host << ":"
                 << report.record->port << ", peers:";
            if (report.record->peers.empty())
            {
                text << " none";
            }
            for (const auto& peer : report.record->peers)
            {
                text << " " << peer.label << " (" << peer.address << ")";
            }
            text << "\n";
        }
        else if (!report.record_error.empty())
        {
            text << "kaarne record: unreadable: " << report.record_error << "\n";
        }
        else
        {
            text << "kaarne record: none\n";
        }
        if (report.daemon)
        {
            text << "daemon: " << report.daemon->bind << ":" << report.daemon->port << ", lan scope " << report.daemon->lan_scope << "\n";
        }
        else
        {
            text << "daemon: not known from this shell (KAARNE_HTTP_PORT is not set)\n";
        }
        text << "handshakes: not read (wg show needs Administrator; run `wg show" << (matched.empty() ? std::string() : " " + matched) << "` elevated to see them)\n";
        text << "state: " << state_name(report.state) << "\n";
        return text.str();
    }

    const std::string& usage()
    {
        static const std::string text = "usage: " + Brand::brand_command("remote-access detect [--json]\n"
               "  detect   report whether WireGuard is installed, whether a Kaarne tunnel exists and whether it is up\n"
               "           (read-only; runs only `wg --version`; needs no elevation)\n");
        return text;
    }

    int run(const std::vector<std::string>& args, std::ostream& out, std::ostream& err, const DetectOptions& options)
    {
        if (args.empty())
        {
            err << usage();
            return 2;
        }
        const std::string& word = args.front();
        if (word == "help" || word == "--help" || word == "-h")
        {
            out << usage();
            return 0;
        }
        if (word != "detect")
        {
            err << Brand::brand_command("remote-access: unknown verb \"") << word << "\"\n" << usage();
            return 2;
        }
        bool json = false;
        for (std::size_t i = 1; i < args.size(); ++i)
        {
            if (args[i] == "--json")
            {
                json = true;
            }
            else
            {
                err << Brand::brand_command("remote-access detect: unknown argument \"") << args[i] << "\"\n" << usage();
                return 2;
            }
        }
        const DetectReport report = detect(options);
        if (json)
        {
            out << to_json(report).dump(2, ' ', false, nlohmann::json::error_handler_t::replace) << "\n";
        }
        else
        {
            out << to_text(report);
        }
        return 0;
    }

    int run(const std::vector<std::string>& args, std::ostream& out, std::ostream& err)
    {
        return run(args, out, err, environment_options());
    }
} // namespace kaarne::RemoteAccess
