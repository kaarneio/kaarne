// SPDX-License-Identifier: AGPL-3.0-or-later
// Platform::NetworkInfo, Windows backend -- see NetworkInfo.hpp.
#include "kaarne/Platform/NetworkInfo.hpp"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <winsock2.h>
#include <Windows.h>
#include <ws2ipdef.h>
#include <iphlpapi.h>
#include <winsvc.h>

#include <utility>

// Same #pragma comment(lib, ...) idiom DaemonControl.cpp uses.
#pragma comment(lib, "iphlpapi.lib")
#pragma comment(lib, "advapi32.lib")

namespace kaarne::Platform
{
    namespace
    {
        [[nodiscard]] std::string wide_to_utf8(const wchar_t* text)
        {
            if (text == nullptr || *text == L'\0')
            {
                return {};
            }
            const int size = WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr);
            if (size <= 1)
            {
                return {};
            }
            std::string out(static_cast<std::size_t>(size), '\0');
            WideCharToMultiByte(CP_UTF8, 0, text, -1, out.data(), size, nullptr, nullptr);
            out.resize(static_cast<std::size_t>(size) - 1);
            return out;
        }

        [[nodiscard]] std::string service_state_word(DWORD state)
        {
            switch (state)
            {
                case SERVICE_RUNNING:
                    return "running";
                case SERVICE_STOPPED:
                    return "stopped";
                case SERVICE_START_PENDING:
                    return "start_pending";
                case SERVICE_STOP_PENDING:
                    return "stop_pending";
                case SERVICE_PAUSED:
                    return "paused";
                case SERVICE_PAUSE_PENDING:
                    return "pause_pending";
                case SERVICE_CONTINUE_PENDING:
                    return "continue_pending";
                default:
                    return "unknown";
            }
        }
    } // namespace

    // The service control manager opened for ENUMERATION only (an unprivileged right), every Win32 service listed with
    // its current state in one call. Nothing is started, stopped or opened for control.
    std::vector<ServiceEntry> list_services()
    {
        std::vector<ServiceEntry> services;
        SC_HANDLE manager = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_ENUMERATE_SERVICE);
        if (manager == nullptr)
        {
            return services;
        }
        std::vector<BYTE> buffer(64 * 1024);
        DWORD resume = 0;
        for (;;)
        {
            DWORD needed = 0;
            DWORD returned = 0;
            const BOOL ok = EnumServicesStatusExW(manager, SC_ENUM_PROCESS_INFO, SERVICE_WIN32, SERVICE_STATE_ALL, buffer.data(),
                static_cast<DWORD>(buffer.size()), &needed, &returned, &resume, nullptr);
            const DWORD error = ok ? ERROR_SUCCESS : GetLastError();
            if (!ok && error != ERROR_MORE_DATA)
            {
                break;
            }
            const auto* entries = reinterpret_cast<const ENUM_SERVICE_STATUS_PROCESSW*>(buffer.data());
            for (DWORD i = 0; i < returned; ++i)
            {
                services.push_back({wide_to_utf8(entries[i].lpServiceName), service_state_word(entries[i].ServiceStatusProcess.dwCurrentState)});
            }
            if (ok)
            {
                break;
            }
        }
        CloseServiceHandle(manager);
        return services;
    }

    std::vector<NetworkAdapter> list_network_adapters()
    {
        std::vector<NetworkAdapter> adapters;
        ULONG size = 32 * 1024;
        std::vector<BYTE> buffer;
        ULONG result = ERROR_BUFFER_OVERFLOW;
        const ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER;
        for (int attempt = 0; attempt < 4 && result == ERROR_BUFFER_OVERFLOW; ++attempt)
        {
            buffer.assign(size, 0);
            result = GetAdaptersAddresses(AF_INET, flags, nullptr, reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buffer.data()), &size);
        }
        if (result != NO_ERROR)
        {
            return adapters;
        }
        for (auto* adapter = reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buffer.data()); adapter != nullptr; adapter = adapter->Next)
        {
            NetworkAdapter entry;
            entry.name = wide_to_utf8(adapter->FriendlyName);
            for (auto* unicast = adapter->FirstUnicastAddress; unicast != nullptr; unicast = unicast->Next)
            {
                if (unicast->Address.lpSockaddr == nullptr || unicast->Address.lpSockaddr->sa_family != AF_INET)
                {
                    continue;
                }
                const auto* v4 = reinterpret_cast<const sockaddr_in*>(unicast->Address.lpSockaddr);
                const auto* bytes = reinterpret_cast<const unsigned char*>(&v4->sin_addr);
                entry.addresses.push_back(std::to_string(bytes[0]) + "." + std::to_string(bytes[1]) + "." + std::to_string(bytes[2]) + "." +
                                          std::to_string(bytes[3]) + "/" + std::to_string(unicast->OnLinkPrefixLength));
            }
            adapters.push_back(std::move(entry));
        }
        return adapters;
    }
} // namespace kaarne::Platform
