// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/RemoteAccess/Render.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <set>

namespace kaarne::RemoteAccess
{
    namespace
    {
        [[nodiscard]] bool is_alnum(char c)
        {
            return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
        }

        [[nodiscard]] std::string lower(std::string_view text)
        {
            std::string out(text);
            std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            return out;
        }

        [[nodiscard]] bool in_block(std::uint32_t address, std::uint32_t network, int prefix)
        {
            const std::uint32_t mask = prefix == 0 ? 0U : (0xFFFFFFFFU << (32 - prefix));
            return (address & mask) == (network & mask);
        }
    } // namespace

    bool valid_label(std::string_view label)
    {
        if (label.empty() || label.size() > kMaxLabelLength)
        {
            return false;
        }
        return std::all_of(label.begin(), label.end(), [](char c) { return is_alnum(c) || c == '.' || c == '_' || c == '-'; });
    }

    bool valid_endpoint_host(std::string_view host)
    {
        if (host.empty() || host.size() > kMaxHostLength)
        {
            return false;
        }
        if (host.front() == '.' || host.front() == '-' || host.back() == '.' || host.back() == '-')
        {
            return false;
        }
        if (host.find("..") != std::string_view::npos)
        {
            return false;
        }
        return std::all_of(host.begin(), host.end(), [](char c) { return is_alnum(c) || c == '.' || c == '-'; });
    }

    std::optional<std::uint32_t> parse_ipv4(std::string_view text)
    {
        std::uint32_t address = 0;
        for (int octet = 0; octet < 4; ++octet)
        {
            const std::size_t dot = text.find('.');
            const std::string_view part = octet < 3 ? text.substr(0, dot) : text;
            if (octet < 3 && dot == std::string_view::npos)
            {
                return std::nullopt;
            }
            if (part.empty() || part.size() > 3 || !std::all_of(part.begin(), part.end(), [](char c) { return c >= '0' && c <= '9'; }))
            {
                return std::nullopt;
            }
            unsigned value = 0;
            const auto [end, ec] = std::from_chars(part.data(), part.data() + part.size(), value);
            if (ec != std::errc{} || end != part.data() + part.size() || value > 255)
            {
                return std::nullopt;
            }
            address = (address << 8) | value;
            if (octet < 3)
            {
                text.remove_prefix(dot + 1);
            }
        }
        return address;
    }

    std::string format_ipv4(std::uint32_t address)
    {
        return std::to_string((address >> 24) & 0xFF) + "." + std::to_string((address >> 16) & 0xFF) + "." + std::to_string((address >> 8) & 0xFF)
            + "." + std::to_string(address & 0xFF);
    }

    std::expected<Subnet, std::string> parse_subnet(std::string_view text)
    {
        const std::size_t slash = text.find('/');
        if (slash == std::string_view::npos)
        {
            return std::unexpected("subnet \"" + std::string(text) + "\" must be an IPv4 network in CIDR form, like 10.77.0.0/24");
        }
        const auto network = parse_ipv4(text.substr(0, slash));
        const std::string_view prefix_text = text.substr(slash + 1);
        int prefix = -1;
        const auto [end, ec] = std::from_chars(prefix_text.data(), prefix_text.data() + prefix_text.size(), prefix);
        if (!network || prefix_text.empty() || ec != std::errc{} || end != prefix_text.data() + prefix_text.size())
        {
            return std::unexpected("subnet \"" + std::string(text) + "\" must be an IPv4 network in CIDR form, like 10.77.0.0/24");
        }
        if (prefix < 16 || prefix > 30)
        {
            return std::unexpected("subnet prefix /" + std::string(prefix_text) + " is outside /16../30");
        }
        const std::uint32_t mask = 0xFFFFFFFFU << (32 - prefix);
        if ((*network & ~mask) != 0)
        {
            return std::unexpected("subnet \"" + std::string(text) + "\" has host bits set; did you mean " + format_ipv4(*network & mask) + "/"
                + std::to_string(prefix) + "?");
        }
        return Subnet{*network, prefix};
    }

    std::string format_subnet(const Subnet& subnet)
    {
        return format_ipv4(subnet.network) + "/" + std::to_string(subnet.prefix);
    }

    std::expected<TunnelPlan, std::string> plan_tunnel(
        const std::vector<std::string>& phones, std::string_view subnet_text, int port, std::string_view endpoint_host)
    {
        const auto subnet = parse_subnet(subnet_text);
        if (!subnet)
        {
            return std::unexpected(subnet.error());
        }
        if (port < 1 || port > 65535)
        {
            return std::unexpected("port " + std::to_string(port) + " is outside 1..65535");
        }
        if (!valid_endpoint_host(endpoint_host))
        {
            return std::unexpected(std::string(
                "endpointHost must be a DNS name or an IPv4 address (letters, digits, '.' and '-'), the name or address phones dial from outside"));
        }
        if (phones.empty())
        {
            return std::unexpected(std::string("at least one phone label is needed"));
        }
        if (phones.size() > kMaxPhones)
        {
            return std::unexpected("at most " + std::to_string(kMaxPhones) + " phones per tunnel");
        }
        // Hosts in the subnet, minus the network and broadcast addresses; the PC takes the first.
        const std::uint64_t hosts = (std::uint64_t{1} << (32 - subnet->prefix)) - 2;
        if (phones.size() + 1 > hosts)
        {
            return std::unexpected("subnet " + format_subnet(*subnet) + " has room for " + std::to_string(hosts - 1) + " phones");
        }
        std::set<std::string> seen;
        TunnelPlan plan;
        plan.subnet = format_subnet(*subnet);
        plan.port = port;
        plan.endpoint_host = std::string(endpoint_host);
        plan.pc_address = format_ipv4(subnet->network + 1) + "/" + std::to_string(subnet->prefix);
        for (std::size_t i = 0; i < phones.size(); ++i)
        {
            const std::string& label = phones[i];
            if (!valid_label(label))
            {
                return std::unexpected("phone " + std::to_string(i + 1) + ": a label is 1-32 characters of A-Z a-z 0-9 . _ -");
            }
            if (!seen.insert(lower(label)).second)
            {
                return std::unexpected("phone label \"" + label + "\" is used twice");
            }
            plan.peers.push_back({label, format_ipv4(subnet->network + 2 + static_cast<std::uint32_t>(i)) + "/32"});
        }
        return plan;
    }

    std::string render_pc_config(const TunnelPlan& plan, std::string_view pc_private_key, const std::vector<std::string>& peer_public_keys)
    {
        std::string text;
        // Reserved up front: a reallocation after the private key is in would leave a copy in freed memory.
        text.reserve(256 + plan.peers.size() * 256);
        text += "[Interface]\n";
        text += "PrivateKey = ";
        text += pc_private_key;
        text += "\nAddress = " + plan.pc_address + "\n";
        text += "ListenPort = " + std::to_string(plan.port) + "\n";
        for (std::size_t i = 0; i < plan.peers.size(); ++i)
        {
            text += "\n[Peer]\n";
            text += "# " + plan.peers[i].label + "\n";
            text += "PublicKey = " + (i < peer_public_keys.size() ? peer_public_keys[i] : std::string()) + "\n";
            text += "AllowedIPs = " + plan.peers[i].address + "\n";
        }
        return text;
    }

    std::string render_phone_config(const TunnelPlan& plan, std::size_t peer_index, std::string_view phone_private_key, std::string_view pc_public_key)
    {
        std::string text;
        text.reserve(512 + plan.endpoint_host.size()); // no reallocation once the key is in
        text += "[Interface]\n";
        text += "PrivateKey = ";
        text += phone_private_key;
        text += "\nAddress = " + (peer_index < plan.peers.size() ? plan.peers[peer_index].address : std::string()) + "\n";
        text += "\n[Peer]\n";
        text += "PublicKey = ";
        text += pc_public_key;
        text += "\nEndpoint = " + plan.endpoint_host + ":" + std::to_string(plan.port) + "\n";
        text += "AllowedIPs = " + plan.subnet + "\n";
        text += "PersistentKeepalive = " + std::to_string(kPersistentKeepalive) + "\n";
        return text;
    }

    WanClass classify_wan(std::string_view address)
    {
        while (!address.empty() && (address.front() == ' ' || address.front() == '\t'))
        {
            address.remove_prefix(1);
        }
        while (!address.empty() && (address.back() == ' ' || address.back() == '\t' || address.back() == '\r' || address.back() == '\n'))
        {
            address.remove_suffix(1);
        }
        const auto ip = parse_ipv4(address);
        if (!ip)
        {
            return WanClass::Invalid;
        }
        const auto block = [&](const char* network, int prefix) { return in_block(*ip, *parse_ipv4(network), prefix); };
        if (block("0.0.0.0", 8) || block("127.0.0.0", 8) || block("169.254.0.0", 16) || block("224.0.0.0", 3))
        {
            return WanClass::Invalid; // not an address a router's WAN side carries
        }
        if (block("100.64.0.0", 10))
        {
            return WanClass::Cgnat;
        }
        if (block("10.0.0.0", 8) || block("172.16.0.0", 12) || block("192.168.0.0", 16))
        {
            return WanClass::Private;
        }
        return WanClass::Public;
    }

    std::string_view wan_class_name(WanClass value)
    {
        switch (value)
        {
            case WanClass::Public:
                return "public";
            case WanClass::Cgnat:
                return "cgnat";
            case WanClass::Private:
                return "private";
            case WanClass::Invalid:
                return "invalid";
        }
        return "invalid";
    }
} // namespace kaarne::RemoteAccess
