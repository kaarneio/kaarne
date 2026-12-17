// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include <string>
#include <string_view>

namespace kaarne
{
    // This exact four-way loopback comparison used
    // to be implemented independently in main.cpp (the HTTP bind-address
    // foot-gun check) and Embedding/HttpProvider.cpp (the allow_remote
    // gate) — same literals, same semantics, two copies. `[::1]` covers a
    // bracketed IPv6 literal as it would appear in a URL host component or
    // a raw bind-address string; both callers pass already-unbracketed or
    // pre-bracketed input depending on their own source, so both forms are
    // checked here rather than each caller normalizing first.
    [[nodiscard]] inline bool is_loopback_address(std::string_view address)
    {
        return address == "127.0.0.1" || address == "localhost" || address == "::1" || address == "[::1]";
    }

    // A PEER address as httplib reports it in
    // Request::remote_addr -- the whole 127.0.0.0/8 block, ::1, and an
    // IPv4-mapped loopback (::ffff:127.x.x.x, what a dual-stack listener
    // reports for a 127.0.0.1 client). Never "localhost": a socket peer is
    // always a numeric address.
    [[nodiscard]] inline bool is_loopback_peer(std::string_view address)
    {
        if (address.starts_with("::ffff:") || address.starts_with("::FFFF:"))
        {
            address.remove_prefix(7);
        }
        return address.starts_with("127.") || address == "::1";
    }

    // A listener bound to a wildcard accepts on
    // every interface, but the wildcard itself is not an address a client
    // can connect to -- on Windows a connect to 0.0.0.0 fails at once
    // (WSAEADDRNOTAVAIL; curl: "Address not available"). Same set
    // DaemonControl.cpp's probe_host and main.cpp's identity self-check
    // already treat as wildcard.
    [[nodiscard]] inline bool is_wildcard_bind_address(std::string_view bind)
    {
        return bind.empty() || bind == "0.0.0.0" || bind == "::" || bind == "[::]";
    }

    // The host a LOCAL client (a nested session's kaarne.exe, the guard
    // hook's curl, the --detach probe) uses to reach a daemon bound to
    // `bind`: loopback for a wildcard, the bind address itself otherwise.
    [[nodiscard]] inline std::string local_client_host_for_bind(std::string_view bind)
    {
        return is_wildcard_bind_address(bind) ? std::string("127.0.0.1") : std::string(bind);
    }

    // Extracts the host component from a base_url like
    // "http://localhost:11434" or "https://example.com/api". Deliberately
    // minimal, not a general URL parser — only enough to feed
    // is_loopback_address above with something meaningful. Same dedup
    // reasoning as is_loopback_address itself:
    // Embedding/HttpProvider.cpp and Providers/OllamaClient.cpp both need
    // the exact same "is this base_url loopback" check on top of it.
    [[nodiscard]] inline std::string extract_host_from_base_url(std::string_view base_url)
    {
        std::string_view rest = base_url;
        if (const auto scheme_end = rest.find("://"); scheme_end != std::string_view::npos)
        {
            rest = rest.substr(scheme_end + 3);
        }
        if (const auto path_start = rest.find('/'); path_start != std::string_view::npos)
        {
            rest = rest.substr(0, path_start);
        }
        // IPv6 literals like [::1]:11434 contain colons inside the
        // brackets too; only trust the last ':' as a port separator when
        // the host part isn't bracketed.
        if (rest.find('[') == std::string_view::npos)
        {
            if (const auto port_start = rest.rfind(':'); port_start != std::string_view::npos)
            {
                rest = rest.substr(0, port_start);
            }
        }
        return std::string{rest};
    }
} // namespace kaarne
