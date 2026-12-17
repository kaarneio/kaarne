// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// Platform::ProcessTable -- the machine's process table, read-only, plus the ONE identity-guarded way to
// signal a process.
//
// IDENTITY. A process is named by (pid, start_token). A pid alone is never trusted: pids are reused. The
// start token is OPAQUE (documentation only, no migration): equal tokens for the same pid
// mean "the same process", nothing else may be read into it. Per backend:
//   * Windows: the creation FILETIME as one u64 (100 ns ticks since 1601-01-01 UTC), exactly what
//     GetProcessTimes reports -- the value session_process.start_time has always held there.
//   * Linux:   (15-bit hash of /proc/sys/kernel/random/boot_id) << 48 | starttime, where starttime is
//     field 22 of /proc/<pid>/stat (clock ticks since boot). The boot hash keeps a token recorded before
//     a reboot from ever matching a process of the next boot. Never 0 for a readable process, and always
//     below 2^63 (session_process.start_time is a signed INTEGER).
// Tokens from two different hosts or OSes are not comparable. format_start_token turns one into an ISO-8601
// UTC string for display only.
//
// SIGNALLING. signal_process is the only kill primitive: it proves the identity on the same kernel object
// it signals (Linux: pidfd_open + token re-check + pidfd_send_signal; no window in which a reused pid
// could be hit). Policy (which images must never be stopped) is NOT here: callers apply
// Orchestrator::StopPolicy before calling. Nothing here ever selects a process by name.
//
// Backends: Platform/posix/ProcessTable.cpp (Linux /proc), Platform/win32/ProcessTable.cpp (Toolhelp +
// OpenProcess; W2-b moved the six identity/kill copies of the Windows code here, call sequence unchanged).

#include <chrono>
#include <expected>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace kaarne::Platform
{
    struct ProcessInfo
    {
        long long pid = 0;
        long long parent_pid = 0; // as the OS reports it now (informational; never a kill decision on its own)
        long long group_id = 0;   // POSIX process group; 0 where the OS has none
        unsigned long long start_token = 0;
        std::string image;        // full executable path when readable, else a short name, else empty
        std::string command_line; // best effort, capped; empty when unreadable
    };

    // This process.
    [[nodiscard]] long long current_pid();
    [[nodiscard]] unsigned long long current_start_token();
    [[nodiscard]] std::optional<long long> current_parent_pid();

    // Job-object membership. Windows only; POSIX has no jobs (queried, not in a job).
    //   queried     false when the OS refused the question (no such pid, no access).
    //   in_job      IsProcessInJob(process, any job).
    //   limit_flags JOBOBJECT_BASIC_LIMIT_INFORMATION::LimitFlags of the job THIS process sits in -- only readable for
    //               the calling process itself (QueryInformationJobObject(NULL, ...)); nullopt for another pid, and
    //               when not in a job.
    struct JobMembership
    {
        bool queried = false;
        bool in_job = false;
        std::optional<unsigned long long> limit_flags;
    };
    // `pid` <= 0 (or this process's pid) = the calling process, with limit_flags; another pid = in_job only.
    [[nodiscard]] JobMembership query_job_membership(long long pid);

    // The start token of a live `pid`; nullopt when no such process (or a zombie on Linux, or unreadable).
    [[nodiscard]] std::optional<unsigned long long> start_token(long long pid);
    // Same, but also for an exited-and-not-yet-reaped process (a POSIX zombie) -- a parent reading its own
    // child's token right after spawn. Never use it to decide liveness.
    [[nodiscard]] std::optional<unsigned long long> start_token_of_any(long long pid);

    // Everything known about a live `pid`; nullopt when gone or unreadable. `want_command_line` costs one
    // more read per process.
    [[nodiscard]] std::optional<ProcessInfo> query_process(long long pid, bool want_command_line);

    // Every live process right now, sorted by pid. Always filled: pid, parent, group, image (Windows: the
    // Toolhelp exe file name; POSIX: /proc/<pid>/exe, else the short comm name) and, on POSIX, the start token.
    // `details` adds the command line, and on Windows the full image path and the start token (one OpenProcess
    // per process).
    [[nodiscard]] std::vector<ProcessInfo> snapshot_processes(bool details);

    enum class Liveness
    {
        alive,
        gone,    // no process has that pid
        exited,  // the pid still names a process object that has exited (Windows: a handle keeps it; POSIX: a zombie)
        unknown, // could not tell (permission) -- callers treat as alive (the conservative direction)
    };

    // Whether `pid` names a live process right now (no identity check). Windows: OpenProcess(QUERY_LIMITED |
    // SYNCHRONIZE) -- ERROR_INVALID_PARAMETER is `gone`, any other failure `unknown`, a signalled handle `exited`.
    [[nodiscard]] Liveness process_liveness(long long pid);

    // Whether `pid` appears in a process-table snapshot right now (Windows: Toolhelp; POSIX: /proc). A
    // snapshot that cannot be taken answers TRUE: this is the confirmation step of a pid-reuse guard and must
    // never weaken it by defaulting to "gone".
    [[nodiscard]] bool process_listed(long long pid);

    // The full executable path of a live `pid` (UTF-8), or empty when it cannot be read (gone, permission).
    [[nodiscard]] std::string process_image_path(long long pid);

    // The current working directory of a live `pid` (UTF-8), or empty when it cannot be read (gone, another
    // user's / protected process, a layout this build does not know). Read-only: Windows reads the target's
    // PEB (PROCESS_QUERY_INFORMATION | PROCESS_VM_READ), POSIX readlinks /proc/<pid>/cwd. Used by the
    // unowned-worktree reaper's "no process works inside this tree" guard; "empty" is never a proof of
    // absence, which is why that guard also matches image paths and command lines.
    [[nodiscard]] std::string process_current_directory(long long pid);

    // Whether two image paths (UTF-8) name the same file by this OS's rule: Windows ASCII case-insensitive (the
    // old `_wcsicmp` compare), POSIX byte-exact.
    [[nodiscard]] bool same_image_path(const std::string& a, const std::string& b);

    // True iff `pid` is alive right now AND its start token equals `token`.
    [[nodiscard]] bool is_same_process_alive(long long pid, unsigned long long token);

    enum class StopSignal
    {
        interrupt, // SIGINT
        terminate, // SIGTERM
        kill,      // SIGKILL
    };

    enum class SignalOutcome
    {
        delivered,
        gone,     // no live process with that pid
        mismatch, // alive, but a different process (start token differs): pid reuse -- refused, never signalled
        denied,   // ours by identity, but the OS refused (permissions)
        failed,   // any other error
    };

    // Sends `signal` to (pid, token) only after proving the identity on the object being signalled.
    [[nodiscard]] SignalOutcome signal_process(long long pid, unsigned long long token, StopSignal signal);

    // Waits until (pid, token) no longer names a live process or `bound` elapses. True once gone -- on Windows once
    // the process object is signalled (what process_liveness reads), not merely once its exit code is set: a
    // TerminateProcess'd process has its exit code ~1-20 ms before its teardown ends. A process the
    // caller may not SYNCHRONIZE on falls back to the exit-code poll. POSIX: polls the identity (a zombie still counts).
    [[nodiscard]] bool wait_process_gone(long long pid, unsigned long long token, std::chrono::milliseconds bound);

    // ISO-8601 UTC ("2026-09-23T10:11:12Z") of a token from THIS host; empty for 0 or an unconvertible token.
    [[nodiscard]] std::string format_start_token(unsigned long long token);

    // ISO-8601 UTC with milliseconds ("2026-10-30T15:37:26.123Z") of a token from THIS host -- a start token or a
    // ProcessWatch::Exit::exit_token. Empty for 0, and on POSIX, where tokens count clock ticks since boot, not
    // wall-clock time.
    [[nodiscard]] std::string format_start_token_ms(unsigned long long token);

    // "Now" on the start-token clock (Windows: the current FILETIME), and how many token units make one millisecond
    // (Windows: 10000). Both 0 on POSIX, where tokens are not wall-clock based.
    [[nodiscard]] unsigned long long now_as_start_token();
    [[nodiscard]] unsigned long long start_token_units_per_ms();

    // Raises the CALLING thread's scheduling priority for a latency-critical wait --
    // the witness's wait on the daemon, so the sample it takes at the death is not queued behind normal-priority load
    // (an exited process is no longer in a process snapshot, even while a handle to it is open, so a killer that exits
    // soon after the kill is in that sample only if the witness gets the CPU at once). Costs nothing while the thread
    // waits. Windows: THREAD_PRIORITY_HIGHEST; returns the previous level for restore_current_thread_priority, nullopt
    // when it could not be raised. POSIX: nullopt (raising needs privileges there).
    [[nodiscard]] std::optional<int> raise_current_thread_priority();
    // Puts the calling thread back at `previous` (a value raise_current_thread_priority returned). POSIX: no-op.
    void restore_current_thread_priority(int previous);

    // A READ-ONLY watch on one process, opened by identity (pid + start token).
    // Windows opens it with SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION only: the handle can wait and read the exit
    // code and the exit time, and can never signal or terminate anything. POSIX answers `unsupported` (the exit status of
    // a process that is not our child cannot be read there). Move-only.
    class ProcessWatch
    {
    public:
        struct OpenError
        {
            enum class Kind
            {
                open_failed, // the OS refused (no such process, access) -- os_error says which
                mismatch,    // the pid is a different process now (start token differs) -- actual_token is its token
                unsupported, // this OS has no read-only watch on a non-child
            };
            Kind kind = Kind::open_failed;
            long long os_error = 0;
            unsigned long long actual_token = 0;
        };
        struct Exit
        {
            std::optional<unsigned long> code; // nullopt when unreadable
            unsigned long long exit_token = 0; // the exit time on the start-token clock; 0 when unreadable
        };

        [[nodiscard]] static std::expected<ProcessWatch, OpenError> open(long long pid, unsigned long long start_token);

        ProcessWatch(ProcessWatch&& other) noexcept;
        ProcessWatch& operator=(ProcessWatch&& other) noexcept;
        ProcessWatch(const ProcessWatch&) = delete;
        ProcessWatch& operator=(const ProcessWatch&) = delete;
        ~ProcessWatch();

        [[nodiscard]] long long pid() const { return pid_; }
        // Blocks until the process has exited (no timeout); nullopt (with `os_error`) when the wait itself failed.
        [[nodiscard]] std::optional<Exit> wait_exit(long long& os_error) const;

    private:
        ProcessWatch() = default;
        long long pid_ = 0;
        void* native_ = nullptr; // Windows HANDLE
    };

    // Every pid currently in the same process group as `group_id` (POSIX); empty where groups do not exist.
    [[nodiscard]] std::vector<long long> process_group_members(long long group_id);

    // One process pinned for an identity-checked stop by a RECORDED pid (Storage::stop_by_pid,
    // stop_build_job_by_pid): Windows holds the OpenProcess HANDLE (TERMINATE | QUERY_LIMITED | SYNCHRONIZE),
    // Linux a pidfd -- either way the object every check and the terminate act on is the one opened, so a pid
    // reused after open() can never be hit. Move-only.
    class ProcessHandle
    {
    public:
        struct OpenError
        {
            bool no_such_process = false; // Windows ERROR_INVALID_PARAMETER / POSIX ESRCH
            long long os_error = 0;
        };
        struct QueryError
        {
            long long os_error = 0;
        };
        struct TerminateResult
        {
            bool ok = false;
            bool access_denied = false;
            long long os_error = 0;
        };
        enum class WaitResult
        {
            exited,
            timeout,
            failed,
        };

        [[nodiscard]] static std::expected<ProcessHandle, OpenError> open_for_stop(long long pid);

        ProcessHandle(ProcessHandle&& other) noexcept;
        ProcessHandle& operator=(ProcessHandle&& other) noexcept;
        ProcessHandle(const ProcessHandle&) = delete;
        ProcessHandle& operator=(const ProcessHandle&) = delete;
        ~ProcessHandle();

        [[nodiscard]] long long pid() const;
        // Full executable path (UTF-8) of the pinned process.
        [[nodiscard]] std::expected<std::string, QueryError> image_path() const;
        // The pinned process's start token, nullopt when it cannot be read.
        [[nodiscard]] std::optional<unsigned long long> start_token() const;
        // "exit-code" / "wait" (Windows, in that order of checks) or "pidfd" (POSIX) when the pinned process has
        // already exited; nullopt while it runs.
        [[nodiscard]] std::optional<std::string> exited_confirmed_by() const;
        // Terminates the pinned process (Windows TerminateProcess(h, 1); POSIX SIGKILL through the pidfd).
        [[nodiscard]] TerminateResult terminate();
        [[nodiscard]] WaitResult wait_exit(std::chrono::milliseconds bound) const;
        // The anchor Orchestrator::kill_descendant_tree takes (`root_process_handle`): the Windows HANDLE, null
        // on POSIX (where the start token is the anchor).
        [[nodiscard]] void* kill_tree_anchor() const;

        // The OS call names, for the (unchanged) error texts of the stop paths.
        [[nodiscard]] static const char* open_api_name();
        [[nodiscard]] static const char* image_api_name();
        [[nodiscard]] static const char* terminate_api_name();

    private:
        ProcessHandle() = default;
        long long pid_ = 0;
        void* native_ = nullptr; // Windows HANDLE
        int fd_ = -1;            // POSIX pidfd
        unsigned long long token_at_open_ = 0;
    };
} // namespace kaarne::Platform
