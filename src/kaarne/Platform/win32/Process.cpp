// SPDX-License-Identifier: AGPL-3.0-or-later
// Platform::Process -- Windows backend. CreateProcessW takes one command line; the
// quoting itself is the portable render_windows_command_line (CommandLine.cpp), so it is golden-tested on
// every OS.

#include "kaarne/Platform/Process.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <cstdint>
#include <string>
#include <vector>

namespace kaarne::Platform
{
    std::string native_command_line(const CommandSpec& spec)
    {
        return render_windows_command_line(spec);
    }

    std::vector<std::string> command_line_argv(const CommandSpec& spec)
    {
        return split_windows_command_line(render_windows_command_line(spec));
    }

    CommandSpec shell_command(std::string line)
    {
        return CommandSpec::from_command_line("cmd.exe /d /s /c \"" + line + "\"");
    }

    // See Process.hpp.
    std::string apply_job_memory_limit(void* job, const ProcessMemoryLimit& limit, void*& port)
    {
        port = nullptr;
        if (job == nullptr)
        {
            return "no job object";
        }
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION info{};
        if (limit.process_bytes != 0)
        {
            info.BasicLimitInformation.LimitFlags |= JOB_OBJECT_LIMIT_PROCESS_MEMORY;
            info.ProcessMemoryLimit = static_cast<SIZE_T>(limit.process_bytes);
        }
        if (limit.job_bytes != 0)
        {
            info.BasicLimitInformation.LimitFlags |= JOB_OBJECT_LIMIT_JOB_MEMORY;
            info.JobMemoryLimit = static_cast<SIZE_T>(limit.job_bytes);
        }
        if (!SetInformationJobObject(static_cast<HANDLE>(job), JobObjectExtendedLimitInformation, &info, sizeof(info)))
        {
            return "SetInformationJobObject(limits) error " + std::to_string(GetLastError());
        }
        HANDLE created = CreateIoCompletionPort(INVALID_HANDLE_VALUE, nullptr, 0, 1);
        if (created == nullptr)
        {
            return "CreateIoCompletionPort error " + std::to_string(GetLastError());
        }
        port = created;
        JOBOBJECT_ASSOCIATE_COMPLETION_PORT association{};
        association.CompletionKey = job;
        association.CompletionPort = created;
        if (!SetInformationJobObject(static_cast<HANDLE>(job), JobObjectAssociateCompletionPortInformation, &association, sizeof(association)))
        {
            return "SetInformationJobObject(completion port) error " + std::to_string(GetLastError());
        }
        return {};
    }

    void drain_job_memory_limit_messages(void* port, std::vector<JobMemoryLimitMessage>& out)
    {
        if (port == nullptr)
        {
            return;
        }
        DWORD message = 0;
        ULONG_PTR key = 0;
        LPOVERLAPPED detail = nullptr;
        while (GetQueuedCompletionStatus(static_cast<HANDLE>(port), &message, &key, &detail, 0))
        {
            if (message == JOB_OBJECT_MSG_PROCESS_MEMORY_LIMIT || message == JOB_OBJECT_MSG_JOB_MEMORY_LIMIT)
            {
                out.push_back(JobMemoryLimitMessage{
                    .job_wide = message == JOB_OBJECT_MSG_JOB_MEMORY_LIMIT, .pid = static_cast<long long>(reinterpret_cast<ULONG_PTR>(detail))});
            }
        }
    }

    JobMemoryReadout read_job_memory(void* job)
    {
        JobMemoryReadout out;
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION info{};
        if (job == nullptr ||
            !QueryInformationJobObject(static_cast<HANDLE>(job), JobObjectExtendedLimitInformation, &info, sizeof(info), nullptr))
        {
            return out;
        }
        out.ok = true;
        out.peak_process_bytes = static_cast<std::uint64_t>(info.PeakProcessMemoryUsed);
        out.peak_job_bytes = static_cast<std::uint64_t>(info.PeakJobMemoryUsed);
        if ((info.BasicLimitInformation.LimitFlags & JOB_OBJECT_LIMIT_PROCESS_MEMORY) != 0)
        {
            out.limit.process_bytes = static_cast<std::uint64_t>(info.ProcessMemoryLimit);
        }
        if ((info.BasicLimitInformation.LimitFlags & JOB_OBJECT_LIMIT_JOB_MEMORY) != 0)
        {
            out.limit.job_bytes = static_cast<std::uint64_t>(info.JobMemoryLimit);
        }
        return out;
    }

    void close_job_memory_port(void* port)
    {
        if (port != nullptr)
        {
            CloseHandle(static_cast<HANDLE>(port));
        }
    }
} // namespace kaarne::Platform
