// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// The WireGuard config texts. Pure: no
// process, no file, no clock -- text in, text out (OS-agnostic; the same text serves wg-quick on Linux).
//
// PC (one [Interface] + one [Peer] per phone, AllowedIPs /32 so phones reach the PC and nothing else):
//   [Interface]
//   PrivateKey = <pc>
//   Address = 10.77.0.1/24
//   ListenPort = 51820
//
//   [Peer]
//   # Pixel
//   PublicKey = <pixel>
//   AllowedIPs = 10.77.0.2/32
//
// Phone (split tunnel: only the tunnel subnet enters it):
//   [Interface]
//   PrivateKey = <phone>
//   Address = 10.77.0.2/32
//
//   [Peer]
//   PublicKey = <pc>
//   Endpoint = home.example.net:51820
//   AllowedIPs = 10.77.0.0/24
//   PersistentKeepalive = 25
//
// Every value that reaches the text is validated by plan_tunnel first (labels, host, subnet, port), so a request can
// never inject a line or a section into a config.
namespace kaarne::RemoteAccess
{
    inline constexpr std::string_view kDefaultSubnet = "10.77.0.0/24";
    inline constexpr int kDefaultListenPort = 51820;
    inline constexpr int kPersistentKeepalive = 25;
    inline constexpr std::size_t kMaxPhones = 16;
    inline constexpr std::size_t kMaxLabelLength = 32;
    inline constexpr std::size_t kMaxHostLength = 253;
    // What the masked PC config shows in place of the private key (same length as a key; reveals nothing).
    inline constexpr std::string_view kMaskedKey = "*******************************************=";

    // 1-32 characters of A-Z a-z 0-9 . _ -  (a label is a config comment, a URL path segment and a log word).
    [[nodiscard]] bool valid_label(std::string_view label);
    // A DNS name or a dotted IPv4: 1-253 characters of A-Z a-z 0-9 . -, not starting or ending with '.' or '-'.
    [[nodiscard]] bool valid_endpoint_host(std::string_view host);

    // "a.b.c.d" -> host-order uint32; nullopt unless exactly four decimal octets 0-255 (no leading '+', no spaces).
    [[nodiscard]] std::optional<std::uint32_t> parse_ipv4(std::string_view text);
    [[nodiscard]] std::string format_ipv4(std::uint32_t address);

    struct Subnet
    {
        std::uint32_t network = 0; // host order, host bits zero
        int prefix = 24;
    };
    // "10.77.0.0/24": prefix 16-30, host bits zero (a typo like 10.77.0.5/24 is refused, not silently masked).
    [[nodiscard]] std::expected<Subnet, std::string> parse_subnet(std::string_view text);
    [[nodiscard]] std::string format_subnet(const Subnet& subnet);

    struct PeerPlan
    {
        std::string label;
        std::string address; // "10.77.0.2/32"
    };

    struct TunnelPlan
    {
        std::string subnet;        // "10.77.0.0/24"
        int port = kDefaultListenPort;
        std::string endpoint_host; // the phones dial <endpoint_host>:<port>
        std::string pc_address;    // "10.77.0.1/24" (first host, the subnet's prefix)
        std::vector<PeerPlan> peers; // phones in request order, .2, .3, ...
    };

    // Validates everything and assigns addresses: the PC gets the first host, phone i the (i+2)th as /32. Labels must
    // be unique (case-insensitive), 1..kMaxPhones of them, and fit in the subnet. The error is a sentence a person can act
    // on and names the bad field.
    [[nodiscard]] std::expected<TunnelPlan, std::string> plan_tunnel(
        const std::vector<std::string>& phones, std::string_view subnet, int port, std::string_view endpoint_host);

    // `peer_public_keys[i]` belongs to plan.peers[i]. Pass kMaskedKey as `pc_private_key` for the masked text.
    [[nodiscard]] std::string render_pc_config(
        const TunnelPlan& plan, std::string_view pc_private_key, const std::vector<std::string>& peer_public_keys);
    [[nodiscard]] std::string render_phone_config(
        const TunnelPlan& plan, std::size_t peer_index, std::string_view phone_private_key, std::string_view pc_public_key);

    // The router's WAN address, as the user copied it from the router's status page, classified offline (no network
    // call): 100.64.0.0/10 = cgnat (no port can be forwarded; WireGuard-at-home cannot work), 10/8, 172.16/12,
    // 192.168/16 = private (a second router in front), any other valid unicast IPv4 = public, else invalid (not IPv4,
    // or 0/8, loopback 127/8, link-local 169.254/16, multicast/reserved 224/3 and up).
    enum class WanClass
    {
        Public,
        Cgnat,
        Private,
        Invalid,
    };
    [[nodiscard]] WanClass classify_wan(std::string_view address);
    [[nodiscard]] std::string_view wan_class_name(WanClass value); // "public" | "cgnat" | "private" | "invalid"
} // namespace kaarne::RemoteAccess
