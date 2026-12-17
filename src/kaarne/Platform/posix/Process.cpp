// SPDX-License-Identifier: AGPL-3.0-or-later
// Platform::Process -- POSIX backend. A POSIX spawn takes posix_argv(spec) itself
// (wave W2); this printable form is only for logs, error messages and the legacy string spawn path.

#include "kaarne/Platform/Process.hpp"

#include <utility>

namespace kaarne::Platform
{
    std::string native_command_line(const CommandSpec& spec)
    {
        std::string line;
        for (const auto& word : posix_argv(spec))
        {
            if (!line.empty())
            {
                line += ' ';
            }
            line += quote_posix_sh_word(word);
        }
        return line;
    }

    std::vector<std::string> command_line_argv(const CommandSpec& spec)
    {
        return posix_argv(spec);
    }

    CommandSpec shell_command(std::string line)
    {
        return CommandSpec::from_command_line(std::move(line)); // host=command_line: /bin/sh -c "<line>"
    }

    // Not covered on POSIX: no job object, nothing measured or
    // limited. The equivalents would be RLIMIT_DATA per process (set between fork and exec; RLIMIT_AS breaks
    // V8's large address-space reservations) and a cgroup-v2 memory.max scope with memory.peak for the record.
    std::string apply_job_memory_limit(void* /*job*/, const ProcessMemoryLimit& /*limit*/, void*& port)
    {
        port = nullptr;
        return "a job memory limit is not supported on this platform";
    }

    void drain_job_memory_limit_messages(void* /*port*/, std::vector<JobMemoryLimitMessage>& /*out*/) {}

    JobMemoryReadout read_job_memory(void* /*job*/)
    {
        return {};
    }

    void close_job_memory_port(void* /*port*/) {}
} // namespace kaarne::Platform
