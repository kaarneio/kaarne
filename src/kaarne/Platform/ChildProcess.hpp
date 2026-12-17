// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// Platform::ChildProcess -- one spawned child with piped stdio, a background reader, a deadline-bounded
// stdin writer, exit observation and containment.
//
// This is the mechanism under Orchestrator::AgentProcess on POSIX. On Windows AgentProcess still carries its
// own CreateProcessW/job-object arm; the win32 side of this interface is not built yet (an honest gap,
// recorded in Platform/README.md), so nothing on Windows calls it.
//
// CONTAINMENT. Every child leads a new process group (setpgid). When this process sits in a
// delegated cgroup v2 (it may create a sub-cgroup and move a process into it), the child is moved into its
// own leaf cgroup before it executes anything, and the group is enumerated from that leaf's cgroup.procs
// (a `setsid`/double-fork escapee stays in it). Otherwise the fallback is the process group plus
// PR_SET_PDEATHSIG(SIGTERM), so the child is told when this process dies. PR_SET_PDEATHSIG fires when the
// THREAD that forked exits, so every fork happens on one long-lived spawner thread, never on a pool thread.
// ESCAPEES on the fallback: a double-fork + setsid descendant whose intermediate parent has
// exited is outside our process group (setsid), outside the ppid walk (re-parented to init/a subreaper) and
// carries no PDEATHSIG (not inherited across fork). It IS found: every child's environment carries a
// per-child entry KAARNE_CONTAINMENT_<pid>_<token hex>_<n>=1 (unique on this machine), and contained_processes()
// also lists every process started at or after the child whose /proc/<pid>/environ holds it, (pid, token)
// proven across that read. Never by image name. STILL NOT REACHED on the fallback (disclosed; only the cgroup
// path catches them): a descendant that scrubbed its environment before an exec (`env -i ...`), and one whose
// environ this user may not read (a setuid image). Where the cgroup path runs: a process inside a DELEGATED
// cgroup v2 subtree (e.g. a systemd user scope with Delegate=yes); WSL's own wsl.exe shells sit in the
// root-owned /init.scope and get the fallback.
//
// PID SAFETY. The direct child is never reaped before this object is destroyed: its exit is observed
// without reaping (pidfd poll / waitid WNOWAIT), so while this object lives its pid and its process group
// id cannot name any other process. Members other than the direct child are only ever signalled through
// Platform::signal_process (identity-proven). This class never signals anything by name.

#include "kaarne/Platform/ProcessTable.hpp"

#include <chrono>
#include <cstddef>
#include <expected>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace kaarne::Platform
{
    enum class Containment
    {
        process_group, // pgid + PR_SET_PDEATHSIG (no delegated cgroup available)
        cgroup,        // a per-child cgroup v2 leaf (+ pgid)
    };

    // EXIT-STATUS CONTRACT. POSIX: a normal exit reports
    // {code = the exit status (0..255), signal = 0}; a death by signal N reports {code = 128 + N, signal = N}
    // -- the shell's convention, so SIGTERM = 143 and SIGKILL = 137. `code` alone cannot tell a signal death from
    // a plain `exit 143`; `signal` can, and is the field to test. Orchestrator::AgentProcess::wait() and its
    // exit code on POSIX are this `code`. Windows has no signals: the win32 side of this interface is not built
    // (see above); the Windows AgentProcess arm reports the process's own exit code, and a process Kaarne kills
    // reports the TerminateProcess code it was given (1) -- `signal` would always be 0 there.
    struct ChildExit
    {
        int code = 0;       // the exit status, or 128 + signal number when killed by a signal
        int signal = 0;     // the terminating signal, 0 for a normal exit
    };

    struct ChildSpawnOptions
    {
        // argv[0] is the program: a path (with '/') is used as given (relative to `cwd`); a bare name is
        // searched in the CHILD environment's PATH (execvp rules, never the current directory unless PATH
        // names it). Missing or not executable -> spawn() fails; nothing is started.
        std::vector<std::string> argv;
        std::filesystem::path cwd; // empty = inherit
        // The child's COMPLETE environment ("NAME=VALUE"); see inherited_environment().
        std::vector<std::string> environment;
        bool separate_stderr = false;
        // Kernel pipe buffer asked for on the child's stdin (best effort, F_SETPIPE_SZ).
        std::size_t stdin_buffer_bytes = 1024 * 1024;

        // Called on the reader thread, never under any lock of this class, in stream order.
        std::function<void(std::string_view)> on_stdout;
        std::function<void(std::string_view)> on_stderr;
        // Called once when stdout reached EOF (the child, or every holder of its write end, closed it).
        std::function<void()> on_stdout_closed;
        // Called once, last, after stdout (and stderr) reached EOF AND the child exited.
        std::function<void(const ChildExit&)> on_finished;
    };

    class ChildProcess
    {
    public:
        // Starts the child and its reader thread. The error text names the program and the reason
        // (e.g. "git: not found in PATH", "/x/y: Permission denied", "chdir /nope: No such file or directory").
        [[nodiscard]] static std::expected<std::unique_ptr<ChildProcess>, std::string> spawn(ChildSpawnOptions options);

        // Stops the reader (bounded), closes stdin, and -- if the child is still running -- SIGKILLs the
        // direct child (never anything else), then reaps it and removes its cgroup leaf when empty.
        ~ChildProcess();
        ChildProcess(const ChildProcess&) = delete;
        ChildProcess& operator=(const ChildProcess&) = delete;

        [[nodiscard]] long long pid() const;
        [[nodiscard]] unsigned long long start_token() const;
        [[nodiscard]] Containment containment() const;

        // One whole frame to stdin. At most one frame is in flight; contenders wait. `deadline` bounds the
        // wait AND the write; expiry closes stdin for good ("deadline expired") and fails every waiter -- a
        // partial frame is never followed by another. Errors once stdin is closed.
        [[nodiscard]] std::expected<void, std::string> write_input(
            std::string_view bytes, std::optional<std::chrono::steady_clock::time_point> deadline);

        // Idempotent. Wakes a blocked writer and closes stdin. False only if a writer did not leave within 2 s.
        bool close_input();

        // The direct child's exit, observed without reaping; nullopt while it runs.
        [[nodiscard]] std::optional<ChildExit> exit_status() const;

        // Blocks until the direct child exits or `timeout` elapses (nullopt = forever).
        [[nodiscard]] std::optional<ChildExit> wait_exit(std::optional<std::chrono::milliseconds> timeout) const;

        // Waits up to `bound` for the reader thread to deliver on_finished.
        [[nodiscard]] bool wait_reader_finished(std::chrono::milliseconds bound) const;

        // Signals the DIRECT child only (safe by construction: it is not reaped while this object lives).
        // False when it already exited or the signal could not be sent.
        bool signal_child(StopSignal signal);

        // Every live process contained with the child right now -- the cgroup leaf's members, or the process
        // group's members (the direct child included while it lives) plus every process carrying the child's
        // containment tag (the setsid escapees, see CONTAINMENT above) -- each with the start token read in
        // the SAME observation that proved its membership, so (pid, start_token) can go straight to
        // signal_process without a reused pid ever slipping in. pid/parent/group/token/image filled.
        [[nodiscard]] std::vector<ProcessInfo> contained_processes() const;

    private:
        ChildProcess();
        struct Impl;
        std::unique_ptr<Impl> impl_;
    };

    // The environment children inherit: ONE snapshot of this process's environment, taken on first use
    // (the POSIX counterpart of Windows' EnvironmentSnapshot -- never a live read racing a setenv).
    [[nodiscard]] std::vector<std::string> inherited_environment();

    // Containment this process would use for its next child, detected once ("cgroup" needs a writable,
    // delegated cgroup v2). Test seam: force the fallback.
    [[nodiscard]] Containment detect_containment();
    void set_cgroup_containment_disabled_for_test(bool disabled);
    // Test seam (POSIX): behave as a kernel without pidfd (< 5.3; pidfd_open answers ENOSYS) for every pidfd
    // the posix backend opens from now on -- ChildProcess exit observation (sleep-poll on waitid WNOWAIT) and
    // ProcessTable's signal_process / ProcessHandle (token re-check + kill()). Process-wide: reset it.
    void set_pidfd_unavailable_for_test(bool unavailable);
} // namespace kaarne::Platform
