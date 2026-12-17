// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Providers/HarnessProbe.hpp"

#include "kaarne/Platform/Process.hpp"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <Windows.h>

#include "kaarne/Platform/win32/ChildStdio.hpp"
#endif

#include <cctype>
#include <vector>

namespace kaarne::Providers
{
    namespace
    {
        // A generous but bounded budget: a cold-started CLI (first run
        // after install, loading its own config) can genuinely take a
        // couple of seconds for `--version`; an interactively-hung one
        // (e.g. blocked on a login prompt with nothing on stdin) must not
        // be allowed to hold the server's db_ serialization lock any
        // longer than this. A plain constant (not DWORD) so this stays
        // valid outside the _WIN32-guarded block below.
        constexpr unsigned int kHarnessProbeTimeoutMs = 8000;

        [[nodiscard]] std::string trim(std::string text)
        {
            const auto is_space = [](unsigned char c) { return std::isspace(c) != 0; };
            while (!text.empty() && is_space(static_cast<unsigned char>(text.back())))
            {
                text.pop_back();
            }
            std::size_t start = 0;
            while (start < text.size() && is_space(static_cast<unsigned char>(text[start])))
            {
                ++start;
            }
            return text.substr(start);
        }
    } // namespace

#ifdef _WIN32
    std::expected<HarnessProbeResult, Error> probe_harness_cli(std::string_view command)
    {
        if (command.empty())
        {
            return std::unexpected(Error{.code = 0, .message = "no harness command configured to probe"});
        }

        SECURITY_ATTRIBUTES pipe_attributes{};
        pipe_attributes.nLength = sizeof(pipe_attributes);
        pipe_attributes.bInheritHandle = TRUE;

        HANDLE read_pipe = nullptr;
        HANDLE write_pipe = nullptr;
        if (!CreatePipe(&read_pipe, &write_pipe, &pipe_attributes, 0))
        {
            return std::unexpected(Error{.code = 0, .message = "probe_harness_cli: CreatePipe failed"});
        }
        // Same inheritance-hygiene fix as GitDiscovery.cpp's run_process: an
        // inherited read end would keep the pipe open even after the child
        // exits, hanging the ReadFile loop below forever.
        SetHandleInformation(read_pipe, HANDLE_FLAG_INHERIT, 0);

        // The probe inherits exactly its
        // write pipe (PROC_THREAD_ATTRIBUTE_HANDLE_LIST), never every
        // inheritable handle the daemon holds while it runs. A list that could
        // not be built means no spawn (`started` false below).
        Platform::Win32::InheritOnlyStartup startup(nullptr, write_pipe, write_pipe);

        PROCESS_INFORMATION process_info{};

        // The configured harness command (a full
        // command line) plus `--version`, rendered once by Platform.
        Platform::CommandSpec probe = Platform::CommandSpec::from_command_line(std::string(command));
        probe.args.emplace_back("--version");
        const std::string utf8_command_line = Platform::render_windows_command_line(probe);
        std::wstring command_line = [&] {
            const int needed = MultiByteToWideChar(CP_UTF8, 0, utf8_command_line.data(), static_cast<int>(utf8_command_line.size()), nullptr, 0);
            std::wstring wide(static_cast<std::size_t>(needed), L'\0');
            MultiByteToWideChar(CP_UTF8, 0, utf8_command_line.data(), static_cast<int>(utf8_command_line.size()), wide.data(), needed);
            return wide;
        }();
        // CreateProcessW may write into lpCommandLine in place — needs a
        // mutable buffer, same as GitDiscovery.cpp's own run_process.
        std::vector<wchar_t> command_line_buffer(command_line.begin(), command_line.end());
        command_line_buffer.push_back(L'\0');

        const BOOL started = startup.ok() && CreateProcessW(
            nullptr, // resolved from lpCommandLine's first token via PATH, same as a bare command name
            command_line_buffer.data(),
            nullptr, nullptr,
            startup.inherit_handles(), // TRUE: the child inherits the write pipe -- and only it (the handle list)
            CREATE_NO_WINDOW | startup.creation_flags(),
            nullptr, // environment — inherit the parent's
            nullptr, // working directory — irrelevant for a --version probe
            startup.startup_info(),
            &process_info);

        CloseHandle(write_pipe); // the parent's copy; the child has its own

        if (!started)
        {
            CloseHandle(read_pipe);
            return HarnessProbeResult{.ok = false, .message = "could not start \"" + std::string(command) + " --version\" — is it installed and on PATH?"};
        }

        // Wait on the process handle with a real, bounded timeout FIRST
        // (unlike GitDiscovery.cpp's own run_process, which reads
        // synchronously before waiting with no timeout at all — fine for a
        // trusted `git` invocation that always exits, wrong here where the
        // whole point is surviving a hung or interactively-prompting CLI).
        // `--version` output is tiny (well under one pipe buffer for every
        // harness CLI this has been tried against), so nothing is lost by
        // draining the pipe only after the process has already exited or
        // been killed, rather than concurrently on a second thread.
        std::string output;
        const DWORD wait_result = WaitForSingleObject(process_info.hProcess, kHarnessProbeTimeoutMs);
        if (wait_result == WAIT_TIMEOUT)
        {
            TerminateProcess(process_info.hProcess, 1);
            WaitForSingleObject(process_info.hProcess, 1000);
        }

        DWORD available = 0;
        while (PeekNamedPipe(read_pipe, nullptr, 0, nullptr, &available, nullptr) && available > 0)
        {
            char buffer[4096];
            DWORD bytes_read = 0;
            if (!ReadFile(read_pipe, buffer, sizeof(buffer), &bytes_read, nullptr) || bytes_read == 0)
            {
                break;
            }
            output.append(buffer, bytes_read);
        }
        CloseHandle(read_pipe);

        DWORD exit_code = 1;
        GetExitCodeProcess(process_info.hProcess, &exit_code);
        CloseHandle(process_info.hProcess);
        CloseHandle(process_info.hThread);

        if (wait_result == WAIT_TIMEOUT)
        {
            return HarnessProbeResult{
                .ok = false,
                .message = "\"" + std::string(command) + " --version\" did not exit within " +
                    std::to_string(kHarnessProbeTimeoutMs / 1000) + "s — killed"};
        }

        const std::string trimmed = trim(output);
        if (exit_code != 0)
        {
            return HarnessProbeResult{
                .ok = false,
                .message = trimmed.empty() ? "\"" + std::string(command) + " --version\" exited " + std::to_string(exit_code) : trimmed};
        }
        return HarnessProbeResult{.ok = true, .message = trimmed.empty() ? "ok (no output)" : trimmed};
    }
#else
    std::expected<HarnessProbeResult, Error> probe_harness_cli(std::string_view)
    {
        return std::unexpected(Error{.code = 0, .message = "harness CLI probing is not implemented on this platform yet"});
    }
#endif
} // namespace kaarne::Providers
