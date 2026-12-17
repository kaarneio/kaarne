// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// Platform::DetachedChild -- a long-lived helper process the caller starts, hands ONE document on stdin, reads ONE
// line back from on stdout, and then lets go of. The daemon starts kaarne-agent-host.exe through this, NOT through
// Orchestrator::AgentProcess::spawn: the host must not join the daemon's per-process Job tracker, must not get a
// reader thread the daemon tears down, and must outlive the daemon.
//
//   Windows: two anonymous pipes (the child's stdin read end and stdout write end) and nothing else are inherited
//            (Platform/win32/ChildStdio.hpp InheritOnlyStartup -- no stderr handle at all); flags
//            CREATE_NO_WINDOW | CREATE_BREAKAWAY_FROM_JOB | CREATE_UNICODE_ENVIRONMENT (the daemon's own --detach
//            recipe), breakaway dropped only when the surrounding job refuses it (ERROR_ACCESS_DENIED). The
//            environment is inherited. The creation HANDLE is kept for this object's lifetime: terminate() acts on
//            exactly the process this object created, never on a pid that could have been reused.
//   POSIX:   fork -> setsid -> fork (the intermediate exits at once, so the child is never this process's zombie)
//            -> stdin/stdout on the two pipes, stderr on /dev/null, every other fd closed -> execv. The start token
//            read right after the spawn is the identity terminate() checks (Platform::signal_process).
//
// The destructor closes this side's handles and NEVER stops the child: letting go is the point.
// No OS type crosses this header (Platform/README.md).

#include "kaarne/Platform/Process.hpp"

#include <chrono>
#include <expected>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace kaarne::Platform
{
    class DetachedChild
    {
    public:
        enum class LineStatus
        {
            line,    // a whole line arrived (`line` without its CR/LF)
            timeout, // nothing complete within the bound
            eof,     // stdout closed (the child exited or closed it) before a whole line; `line` = what came
        };

        // Starts `command` (program, args, cwd, and on Windows `desktop`; env_overrides/env_removals/
        // separate_stderr are NOT applied -- the environment is inherited), writes `stdin_document` to its stdin within `write_timeout` and closes
        // stdin. Error text names the failing step; it never contains the document.
        [[nodiscard]] static std::expected<std::unique_ptr<DetachedChild>, std::string> launch(
            const CommandSpec& command, std::string_view stdin_document, std::chrono::milliseconds write_timeout);

        ~DetachedChild();
        DetachedChild(const DetachedChild&) = delete;
        DetachedChild& operator=(const DetachedChild&) = delete;

        [[nodiscard]] long long pid() const;
        [[nodiscard]] unsigned long long start_token() const;

        // Reads stdout until the first '\n' (bounded). Call once; afterwards close_stdout().
        [[nodiscard]] LineStatus read_line(std::chrono::milliseconds timeout, std::string& line);
        // Closes this side's read end of the child's stdout (the child's later writes fail; it never blocks on us).
        void close_stdout();

        // Kills the child this object created (Windows: TerminateProcess on the creation handle; POSIX: SIGKILL
        // after the start-token check) and waits up to `bound` for it to be gone. true = gone.
        bool terminate(std::chrono::milliseconds bound);
        // true once the child has exited.
        [[nodiscard]] bool exited() const;

        struct Impl;
        explicit DetachedChild(std::unique_ptr<Impl> impl);

    private:
        std::unique_ptr<Impl> impl_;
    };

    // ---------------------------------------------------------------
    // Leaving a launcher's Job Object that forbids breakaway (Windows only; DaemonControl.hpp
    // has the design and the measurement). POSIX: start_process_outside_job answers "not supported".
    // ---------------------------------------------------------------
    struct OutsideJobStart
    {
        bool ok = false;
        long long pid = 0;
        std::string error; // names the failing step; never a command line or an environment value
    };
    // Starts `command_line` (already quoted: Platform::render_windows_command_line) in `cwd` (empty = the service's default)
    // through the WMI service's Win32_Process.Create, called in-process through COM: the new process is created by that
    // service, as this user in this user's session, so it is in none of THIS process's job objects. It also gets the service's
    // baseline environment, NOT this process's. Blocks at most `budget` (a wedged service is abandoned, not waited for).
    // The service creates the process on the INTERACTIVE desktop
    // (WinSta0\Default), not on the caller's, so the call carries ProcessStartupInformation = a Win32_ProcessStartup
    // instance with ShowWindow = kOutsideJobShowWindow (SW_HIDE): the relay's console starts hidden instead of opening a
    // window (or a Windows Terminal tab through the default-terminal hand-off) that takes the foreground.
    [[nodiscard]] OutsideJobStart start_process_outside_job(
        const std::string& command_line, const std::filesystem::path& cwd, std::chrono::milliseconds budget);

    inline constexpr unsigned short kOutsideJobShowWindow = 0; // SW_HIDE

    // What start_process_outside_job hands Win32_Process.Create, read back from the very in-parameters object it builds
    // (the same function assembles both), WITHOUT executing the method: nothing is started. Windows only (the tests pin
    // the start-up instance with it); POSIX has no definition and no caller.
    struct OutsideJobCreateParams
    {
        bool ok = false;     // the in-parameters were built and read back
        std::string error;   // names the failing step when !ok
        std::optional<std::string> command_line;      // CommandLine
        std::optional<std::string> current_directory; // CurrentDirectory (absent when no cwd was given)
        std::optional<std::string> startup_class;     // ProcessStartupInformation's __CLASS (absent = no start-up instance)
        std::optional<long long> show_window;         // its ShowWindow
        bool create_flags_set = false;                // its CreateFlags carries a value
    };
    [[nodiscard]] OutsideJobCreateParams describe_outside_job_create(
        const std::string& command_line, const std::filesystem::path& cwd, std::chrono::milliseconds budget);

    // Parent-pid pin (Mcp/DaemonJobTrace.hpp has the design). Puts a handle on THIS process into the handle
    // table of the process `child_process` names -- the creation handle CreateProcessW just returned (it must carry
    // PROCESS_DUP_HANDLE). Windows keeps this process's pid as that child's parent pid for ever and hands a free pid number
    // out again; with this handle open in the child, this process's object, and so its number, cannot go to a stranger
    // while the child lives -- also when this process has exited before the child reaches main. The handle is SYNCHRONIZE |
    // PROCESS_QUERY_LIMITED_INFORMATION (wait and read, nothing that signals); its value belongs to the child's table and
    // is never closed from here. DetachedChild::launch does this for every child it starts. 0 = done, else the OS error.
    // POSIX: nothing to do (the kernel re-parents an orphan), always 0.
    [[nodiscard]] long long lend_own_process_handle(void* child_process);

    // An opaque handle on `pid` good for waiting on it and reading its exit code (Windows: OpenProcess with SYNCHRONIZE |
    // PROCESS_QUERY_LIMITED_INFORMATION; the caller closes it with the platform's CloseHandle). nullptr when it cannot be
    // opened, and always on POSIX.
    [[nodiscard]] void* open_process_for_wait(long long pid);

    // Sets each (name, value) in THIS process's environment (UTF-8; Windows: _wputenv_s, so non-ASCII values survive, and
    // this process's own getenv sees them, which SetEnvironmentVariableW alone does not do). Single CLI thread only, like
    // set_process_env.
    void set_environment_utf8(const std::vector<std::pair<std::string, std::string>>& entries);

    // For a child the caller just created SUSPENDED with a request to break
    // away from its job. A breakaway leaves only the jobs that allow it and stops at the first one up the chain that does
    // not, so the create can succeed while the child is still in a job (nested jobs). Outside every job: resumes the child
    // and returns true. Still in a job, the question failed, or the resume failed: ends the never-resumed child through
    // `process` (nothing of it ran), closes both handles, sets them to null and returns false. POSIX has no job objects:
    // touches nothing and returns true.
    [[nodiscard]] bool resume_if_outside_every_job(void*& process, void*& thread);
} // namespace kaarne::Platform
