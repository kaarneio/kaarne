// SPDX-License-Identifier: AGPL-3.0-or-later
// Platform::NetworkInfo, POSIX backend -- see NetworkInfo.hpp.
#include "kaarne/Platform/NetworkInfo.hpp"

#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>

#include <algorithm>
#include <cstdint>

namespace kaarne::Platform
{
    // No service manager is read on POSIX: the Linux branch of the caller reads `ip` output and files instead.
    std::vector<ServiceEntry> list_services()
    {
        return {};
    }

    std::vector<NetworkAdapter> list_network_adapters()
    {
        std::vector<NetworkAdapter> adapters;
        ifaddrs* list = nullptr;
        if (getifaddrs(&list) != 0)
        {
            return adapters;
        }
        for (const ifaddrs* item = list; item != nullptr; item = item->ifa_next)
        {
            if (item->ifa_name == nullptr || item->ifa_addr == nullptr || item->ifa_addr->sa_family != AF_INET)
            {
                continue;
            }
            const auto* address = reinterpret_cast<const sockaddr_in*>(item->ifa_addr);
            char text[INET_ADDRSTRLEN] = {};
            if (inet_ntop(AF_INET, &address->sin_addr, text, sizeof(text)) == nullptr)
            {
                continue;
            }
            int prefix = 0;
            if (item->ifa_netmask != nullptr)
            {
                const auto* mask = reinterpret_cast<const sockaddr_in*>(item->ifa_netmask);
                for (std::uint32_t bits = ntohl(mask->sin_addr.s_addr); bits != 0; bits <<= 1)
                {
                    ++prefix;
                }
            }
            auto existing = std::find_if(adapters.begin(), adapters.end(), [&](const NetworkAdapter& a) { return a.name == item->ifa_name; });
            if (existing == adapters.end())
            {
                adapters.push_back({item->ifa_name, {}});
                existing = adapters.end() - 1;
            }
            existing->addresses.push_back(std::string(text) + "/" + std::to_string(prefix));
        }
        freeifaddrs(list);
        return adapters;
    }
} // namespace kaarne::Platform
