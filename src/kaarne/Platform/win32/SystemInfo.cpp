// SPDX-License-Identifier: AGPL-3.0-or-later
// Platform::SystemInfo, Windows backend -- see SystemInfo.hpp.
#include "kaarne/Platform/SystemInfo.hpp"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <Windows.h>
// After Windows.h. GetPerformanceInfo / K32GetProcessMemoryInfo live in kernel32 (PSAPI_VERSION 2): no psapi.lib link.
#include <Psapi.h>

#include "kaarne/Platform/ProcessTable.hpp"

#include <algorithm>

namespace kaarne::Platform
{
    std::optional<MemoryInfo> system_memory()
    {
        MEMORYSTATUSEX status{};
        status.dwLength = sizeof(status);
        if (GlobalMemoryStatusEx(&status) == 0 || status.ullTotalPhys == 0)
        {
            return std::nullopt;
        }
        return MemoryInfo{.total_bytes = status.ullTotalPhys, .available_bytes = status.ullAvailPhys};
    }

    std::optional<CommitCharge> system_commit()
    {
        PERFORMANCE_INFORMATION info{};
        info.cb = sizeof(info);
        if (K32GetPerformanceInfo(&info, sizeof(info)) == 0 || info.CommitLimit == 0 || info.PageSize == 0)
        {
            return std::nullopt;
        }
        return CommitCharge{
            .limit_bytes = static_cast<std::uint64_t>(info.CommitLimit) * info.PageSize,
            .committed_bytes = static_cast<std::uint64_t>(info.CommitTotal) * info.PageSize};
    }

    std::vector<ProcessCommit> top_process_commits(std::size_t count)
    {
        std::vector<ProcessCommit> all;
        for (const auto& process : snapshot_processes(/*details=*/false))
        {
            if (process.pid <= 4)
            {
                continue; // Idle / System: not a process anyone owns
            }
            HANDLE handle = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(process.pid));
            if (handle == nullptr)
            {
                continue;
            }
            PROCESS_MEMORY_COUNTERS_EX counters{};
            if (K32GetProcessMemoryInfo(handle, reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&counters), sizeof(counters)) != 0)
            {
                all.push_back(ProcessCommit{.pid = process.pid, .commit_bytes = static_cast<std::uint64_t>(counters.PrivateUsage)});
            }
            CloseHandle(handle);
        }
        const std::size_t keep = std::min(count, all.size());
        std::partial_sort(all.begin(), all.begin() + static_cast<std::ptrdiff_t>(keep), all.end(), [](const ProcessCommit& a, const ProcessCommit& b) {
            return a.commit_bytes != b.commit_bytes ? a.commit_bytes > b.commit_bytes : a.pid < b.pid;
        });
        all.resize(keep);
        return all;
    }

    std::string host_name()
    {
        wchar_t name[MAX_COMPUTERNAME_LENGTH + 1] = {};
        DWORD size = MAX_COMPUTERNAME_LENGTH + 1;
        if (GetComputerNameW(name, &size) == 0 || size == 0)
        {
            return {};
        }
        const int bytes = WideCharToMultiByte(CP_UTF8, 0, name, static_cast<int>(size), nullptr, 0, nullptr, nullptr);
        if (bytes <= 0)
        {
            return {};
        }
        std::string out(static_cast<std::size_t>(bytes), '\0');
        WideCharToMultiByte(CP_UTF8, 0, name, static_cast<int>(size), out.data(), bytes, nullptr, nullptr);
        return out;
    }
} // namespace kaarne::Platform
