// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// Platform::NetworkInfo -- two unprivileged, read-only look-ups remote-access detection needs:
//
//   list_services()          Windows: every Win32 service the service control manager lists, with its current state,
//                            through a handle opened for ENUMERATION only (no start/stop/control right). POSIX: none
//                            (no service manager is read; the caller reads links and files instead) -- empty.
//   list_network_adapters()  Windows: GetAdaptersAddresses (IPv4 unicast addresses as "10.77.0.1/24").
//                            POSIX: getifaddrs, same address form.
//
// Neither call elevates, starts anything, or writes. No OS type crosses this header (Platform/README.md).

#include <string>
#include <vector>

namespace kaarne::Platform
{
    struct ServiceEntry
    {
        std::string name;  // the full service name ("WireGuardTunnel$kaarne")
        std::string state; // "running" | "stopped" | "start_pending" | "stop_pending" | "paused" | "pause_pending" | "continue_pending" | "unknown"
    };

    struct NetworkAdapter
    {
        std::string name;                   // Windows: the friendly name ("kaarne"); POSIX: the interface name
        std::vector<std::string> addresses; // IPv4 unicast addresses with prefix length, "10.77.0.1/24"
    };

    [[nodiscard]] std::vector<ServiceEntry> list_services();
    [[nodiscard]] std::vector<NetworkAdapter> list_network_adapters();
} // namespace kaarne::Platform
