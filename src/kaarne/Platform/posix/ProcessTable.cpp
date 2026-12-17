// SPDX-License-Identifier: AGPL-3.0-or-later
// Platform::ProcessTable -- POSIX backend, Linux /proc. See ProcessTable.hpp for the
// contract. macOS is not a target: a darwin/ backend would replace the /proc reads with
// proc_pidinfo/proc_pidpath; nothing above this file would change.
//
// Identity-guarded signalling: pidfd_open(pid) pins the kernel's process object FIRST; the start token is
// then re-read from /proc/<pid>/stat and compared; the signal goes through that same pidfd
// (pidfd_send_signal). If the pid was reused at any point the token read either names the new process
// (mismatch, refused) or the pidfd names a process that has since died (ESRCH). Kernels without pidfd
// (< 5.3) fall back to read-token / kill / and are disclosed as a narrow check-then-signal window.

#include "kaarne/Platform/ProcessTable.hpp"
#include "kaarne/Platform/posix/Pidfd.hpp"

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <fstream>
#include <limits>
#include <mutex>
#include <sstream>
#include <string>
#include <string_view>
#include <sys/syscall.h>
#include <thread>
#include <unistd.h>

#ifndef SYS_pidfd_open
#define SYS_pidfd_open 434
#endif
#ifndef SYS_pidfd_send_signal
#define SYS_pidfd_send_signal 424
#endif

namespace kaarne::Platform
{
    namespace
    {
        constexpr std::size_t kMaxCommandLineChars = 2048;

        // A pid this OS can name. Anything above pid_t's range would turn NEGATIVE when cast, and kill()/waitid
        // read a negative pid as a process GROUP -- never let a recorded value get that far.
        [[nodiscard]] bool valid_pid(long long pid)
        {
            return pid > 0 && pid <= static_cast<long long>(std::numeric_limits<pid_t>::max());
        }
        constexpr unsigned long long kStartTickMask = (1ull << 48) - 1;

        // Whole small file (procfs files report size 0, so read until EOF). nullopt when unreadable.
        [[nodiscard]] std::optional<std::string> read_small_file(const std::string& path, std::size_t cap = 1 << 20)
        {
            const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
            if (fd < 0)
            {
                return std::nullopt;
            }
            std::string out;
            char buffer[4096];
            for (;;)
            {
                const ssize_t n = ::read(fd, buffer, sizeof(buffer));
                if (n < 0)
                {
                    if (errno == EINTR)
                    {
                        continue;
                    }
                    ::close(fd);
                    return std::nullopt;
                }
                if (n == 0)
                {
                    break;
                }
                out.append(buffer, static_cast<std::size_t>(n));
                if (out.size() >= cap)
                {
                    break;
                }
            }
            ::close(fd);
            return out;
        }

        [[nodiscard]] unsigned long long boot_hash16()
        {
            static const unsigned long long value = [] {
                const auto id = read_small_file("/proc/sys/kernel/random/boot_id");
                if (!id)
                {
                    return 0ull;
                }
                unsigned long long h = 1469598103934665603ull; // FNV-1a 64
                for (const char c : *id)
                {
                    if (c == '\n')
                    {
                        break;
                    }
                    h ^= static_cast<unsigned char>(c);
                    h *= 1099511628211ull;
                }
                // 15 bits, not 16: the token is stored as a signed SQLite INTEGER (session_process.start_time),
                // so it stays positive.
                return (h ^ (h >> 16) ^ (h >> 32) ^ (h >> 48)) & 0x7FFFull;
            }();
            return value;
        }

        struct StatFields
        {
            long long pid = 0;
            char state = '?';
            long long ppid = 0;
            long long pgrp = 0;
            unsigned long long start_ticks = 0;
            std::string comm;
        };

        // /proc/<pid>/stat: "pid (comm) state ppid pgrp session tty tpgid flags minflt cminflt majflt cmajflt
        // utime stime cutime cstime priority nice threads itreal starttime ...". comm may hold spaces and
        // parentheses, so the fields are parsed from the LAST ')'.
        [[nodiscard]] std::optional<StatFields> read_stat(long long pid)
        {
            const auto text = read_small_file("/proc/" + std::to_string(pid) + "/stat", 8192);
            if (!text)
            {
                return std::nullopt;
            }
            const auto open_paren = text->find('(');
            const auto close_paren = text->rfind(')');
            if (open_paren == std::string::npos || close_paren == std::string::npos || close_paren < open_paren)
            {
                return std::nullopt;
            }
            StatFields fields;
            fields.pid = pid;
            fields.comm = text->substr(open_paren + 1, close_paren - open_paren - 1);
            std::istringstream rest(text->substr(close_paren + 1));
            std::string token;
            // Field 3 (state) is index 0 here; starttime (field 22) is index 19.
            for (int index = 0; index <= 19 && (rest >> token); ++index)
            {
                switch (index)
                {
                case 0:
                    fields.state = token.empty() ? '?' : token[0];
                    break;
                case 1:
                    fields.ppid = std::strtoll(token.c_str(), nullptr, 10);
                    break;
                case 2:
                    fields.pgrp = std::strtoll(token.c_str(), nullptr, 10);
                    break;
                case 19:
                    fields.start_ticks = std::strtoull(token.c_str(), nullptr, 10);
                    break;
                default:
                    break;
                }
            }
            if (fields.start_ticks == 0 && fields.pid != 1)
            {
                return std::nullopt; // truncated read
            }
            return fields;
        }

        [[nodiscard]] bool is_dead_state(char state)
        {
            return state == 'Z' || state == 'X' || state == 'x';
        }

        [[nodiscard]] unsigned long long token_from_ticks(unsigned long long ticks)
        {
            return (boot_hash16() << 48) | (ticks & kStartTickMask);
        }

        [[nodiscard]] std::string read_exe(long long pid)
        {
            char buffer[4096];
            const std::string link = "/proc/" + std::to_string(pid) + "/exe";
            const ssize_t n = ::readlink(link.c_str(), buffer, sizeof(buffer) - 1);
            if (n <= 0)
            {
                return {};
            }
            std::string path(buffer, static_cast<std::size_t>(n));
            constexpr std::string_view kDeleted = " (deleted)";
            if (path.size() > kDeleted.size() && path.ends_with(kDeleted))
            {
                path.resize(path.size() - kDeleted.size());
            }
            return path;
        }

        [[nodiscard]] std::string read_command_line(long long pid)
        {
            auto raw = read_small_file("/proc/" + std::to_string(pid) + "/cmdline", kMaxCommandLineChars + 1);
            if (!raw)
            {
                return {};
            }
            while (!raw->empty() && raw->back() == '\0')
            {
                raw->pop_back();
            }
            std::replace(raw->begin(), raw->end(), '\0', ' ');
            if (raw->size() > kMaxCommandLineChars)
            {
                raw->resize(kMaxCommandLineChars);
            }
            return *raw;
        }

        [[nodiscard]] std::vector<long long> list_pids()
        {
            std::vector<long long> pids;
            DIR* dir = ::opendir("/proc");
            if (dir == nullptr)
            {
                return pids;
            }
            while (const dirent* entry = ::readdir(dir))
            {
                const char* name = entry->d_name;
                if (name[0] < '0' || name[0] > '9')
                {
                    continue;
                }
                char* end = nullptr;
                const long long pid = std::strtoll(name, &end, 10);
                if (end != nullptr && *end == '\0' && pid > 0)
                {
                    pids.push_back(pid);
                }
            }
            ::closedir(dir);
            std::sort(pids.begin(), pids.end());
            return pids;
        }

        [[nodiscard]] int to_signal_number(StopSignal signal)
        {
            switch (signal)
            {
            case StopSignal::interrupt:
                return SIGINT;
            case StopSignal::terminate:
                return SIGTERM;
            case StopSignal::kill:
                return SIGKILL;
            }
            return SIGKILL;
        }

        [[nodiscard]] ProcessInfo info_from_stat(const StatFields& fields)
        {
            ProcessInfo info;
            info.pid = fields.pid;
            info.parent_pid = fields.ppid;
            info.group_id = fields.pgrp;
            info.start_token = token_from_ticks(fields.start_ticks);
            return info;
        }
    } // namespace

    long long current_pid()
    {
        return static_cast<long long>(::getpid());
    }

    unsigned long long current_start_token()
    {
        return start_token(current_pid()).value_or(0);
    }

    std::optional<long long> current_parent_pid()
    {
        return static_cast<long long>(::getppid());
    }

    JobMembership query_job_membership(long long)
    {
        JobMembership out;
        out.queried = true; // POSIX has no job objects: honestly "not in a job"
        return out;
    }

    std::optional<unsigned long long> start_token(long long pid)
    {
        if (!valid_pid(pid))
        {
            return std::nullopt;
        }
        const auto fields = read_stat(pid);
        if (!fields || is_dead_state(fields->state))
        {
            return std::nullopt;
        }
        return token_from_ticks(fields->start_ticks);
    }

    std::optional<unsigned long long> start_token_of_any(long long pid)
    {
        if (!valid_pid(pid))
        {
            return std::nullopt;
        }
        const auto fields = read_stat(pid);
        if (!fields)
        {
            return std::nullopt;
        }
        return token_from_ticks(fields->start_ticks);
    }

    std::optional<ProcessInfo> query_process(long long pid, bool want_command_line)
    {
        if (!valid_pid(pid))
        {
            return std::nullopt;
        }
        const auto fields = read_stat(pid);
        if (!fields || is_dead_state(fields->state))
        {
            return std::nullopt;
        }
        ProcessInfo info = info_from_stat(*fields);
        info.image = read_exe(pid);
        if (info.image.empty())
        {
            info.image = fields->comm; // another user's process (or a kernel thread): the short name only
        }
        if (want_command_line)
        {
            info.command_line = read_command_line(pid);
        }
        return info;
    }

    std::vector<ProcessInfo> snapshot_processes(bool details)
    {
        std::vector<ProcessInfo> out;
        for (const long long pid : list_pids())
        {
            const auto fields = read_stat(pid);
            if (!fields || is_dead_state(fields->state))
            {
                continue;
            }
            ProcessInfo info = info_from_stat(*fields);
            info.image = read_exe(pid); // always (one readlink): the image half of the gate-lock stale rule needs it
            if (info.image.empty())
            {
                info.image = fields->comm;
            }
            if (details)
            {
                info.command_line = read_command_line(pid);
            }
            out.push_back(std::move(info));
        }
        return out;
    }

    std::string process_current_directory(long long pid)
    {
        if (!valid_pid(pid))
        {
            return {};
        }
        char buffer[4096];
        const std::string link = "/proc/" + std::to_string(pid) + "/cwd";
        const ssize_t n = ::readlink(link.c_str(), buffer, sizeof(buffer) - 1);
        if (n <= 0)
        {
            return {};
        }
        std::string path(buffer, static_cast<std::size_t>(n));
        constexpr std::string_view kDeleted = " (deleted)";
        if (path.size() > kDeleted.size() && path.ends_with(kDeleted))
        {
            path.resize(path.size() - kDeleted.size());
        }
        return path;
    }

    Liveness process_liveness(long long pid)
    {
        if (!valid_pid(pid))
        {
            return Liveness::gone;
        }
        if (::kill(static_cast<pid_t>(pid), 0) != 0)
        {
            return errno == ESRCH ? Liveness::gone : (errno == EPERM ? Liveness::alive : Liveness::unknown);
        }
        // kill(pid, 0) also succeeds on a zombie: an exited, not yet reaped process.
        const auto fields = read_stat(pid);
        if (fields && is_dead_state(fields->state))
        {
            return Liveness::exited;
        }
        return Liveness::alive;
    }

    bool process_listed(long long pid)
    {
        if (!valid_pid(pid))
        {
            return false;
        }
        if (::access("/proc/self/stat", R_OK) != 0)
        {
            return true; // no readable process table: never weaken a pid-reuse guard
        }
        return ::access(("/proc/" + std::to_string(pid)).c_str(), F_OK) == 0;
    }

    std::string process_image_path(long long pid)
    {
        return valid_pid(pid) ? read_exe(pid) : std::string();
    }

    bool same_image_path(const std::string& a, const std::string& b)
    {
        return a == b; // POSIX file names are case-sensitive
    }

    bool is_same_process_alive(long long pid, unsigned long long token)
    {
        if (!valid_pid(pid) || token == 0)
        {
            return false;
        }
        const auto current = start_token(pid);
        return current && *current == token;
    }

    SignalOutcome signal_process(long long pid, unsigned long long token, StopSignal signal)
    {
        if (!valid_pid(pid) || token == 0)
        {
            return SignalOutcome::mismatch; // no identity to prove against -- never a signal
        }
        const int signal_number = to_signal_number(signal);
        const int pidfd = detail::pidfd_open_or_unavailable(static_cast<pid_t>(pid));
        if (pidfd < 0)
        {
            if (errno == ESRCH)
            {
                return SignalOutcome::gone;
            }
            if (errno != ENOSYS)
            {
                return SignalOutcome::failed;
            }
            // Pre-5.3 kernel: check, signal, with the window disclosed in this file's header.
            const auto current = start_token(pid);
            if (!current)
            {
                return SignalOutcome::gone;
            }
            if (*current != token)
            {
                return SignalOutcome::mismatch;
            }
            if (::kill(static_cast<pid_t>(pid), signal_number) == 0)
            {
                return SignalOutcome::delivered;
            }
            return errno == ESRCH ? SignalOutcome::gone : (errno == EPERM ? SignalOutcome::denied : SignalOutcome::failed);
        }
        SignalOutcome outcome = SignalOutcome::failed;
        const auto current = start_token(pid);
        if (!current)
        {
            outcome = SignalOutcome::gone;
        }
        else if (*current != token)
        {
            outcome = SignalOutcome::mismatch;
        }
        else if (::syscall(SYS_pidfd_send_signal, pidfd, signal_number, nullptr, 0) == 0)
        {
            outcome = SignalOutcome::delivered;
        }
        else
        {
            outcome = errno == ESRCH ? SignalOutcome::gone : (errno == EPERM ? SignalOutcome::denied : SignalOutcome::failed);
        }
        ::close(pidfd);
        return outcome;
    }

    bool wait_process_gone(long long pid, unsigned long long token, std::chrono::milliseconds bound)
    {
        const auto deadline = std::chrono::steady_clock::now() + bound;
        for (;;)
        {
            if (!is_same_process_alive(pid, token))
            {
                return true;
            }
            if (std::chrono::steady_clock::now() >= deadline)
            {
                return false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }

    std::string format_start_token(unsigned long long token)
    {
        if (token == 0 || (token >> 48) != boot_hash16())
        {
            return {};
        }
        const auto stat = read_small_file("/proc/stat");
        if (!stat)
        {
            return {};
        }
        const auto at = stat->find("\nbtime ");
        if (at == std::string::npos)
        {
            return {};
        }
        const long long boot_seconds = std::strtoll(stat->c_str() + at + 7, nullptr, 10);
        const long ticks_per_second = ::sysconf(_SC_CLK_TCK);
        if (boot_seconds <= 0 || ticks_per_second <= 0)
        {
            return {};
        }
        const std::time_t started = static_cast<std::time_t>(boot_seconds + static_cast<long long>((token & kStartTickMask) / static_cast<unsigned long long>(ticks_per_second)));
        std::tm utc{};
        if (::gmtime_r(&started, &utc) == nullptr)
        {
            return {};
        }
        char buffer[32];
        std::strftime(buffer, sizeof(buffer), "%Y-%m-%dT%H:%M:%SZ", &utc);
        return buffer;
    }

    // POSIX tokens count clock ticks since boot, not wall-clock time, and the
    // exit status of a process that is not our child is not readable -- the witness is Windows-only (DaemonControl.hpp).
    std::string format_start_token_ms(unsigned long long)
    {
        return {};
    }

    unsigned long long now_as_start_token()
    {
        return 0;
    }

    unsigned long long start_token_units_per_ms()
    {
        return 0;
    }

    // Raising a thread's priority needs privileges here, and the witness is Windows-only.
    std::optional<int> raise_current_thread_priority()
    {
        return std::nullopt;
    }

    void restore_current_thread_priority(int) {}

    std::expected<ProcessWatch, ProcessWatch::OpenError> ProcessWatch::open(long long, unsigned long long)
    {
        return std::unexpected(OpenError{OpenError::Kind::unsupported, 0, 0});
    }

    ProcessWatch::ProcessWatch(ProcessWatch&& other) noexcept : pid_(other.pid_), native_(other.native_)
    {
        other.native_ = nullptr;
    }

    ProcessWatch& ProcessWatch::operator=(ProcessWatch&& other) noexcept
    {
        pid_ = other.pid_;
        native_ = other.native_;
        other.native_ = nullptr;
        return *this;
    }

    ProcessWatch::~ProcessWatch() = default;

    std::optional<ProcessWatch::Exit> ProcessWatch::wait_exit(long long& os_error) const
    {
        os_error = 0;
        return std::nullopt;
    }

    std::vector<long long> process_group_members(long long group_id)
    {
        std::vector<long long> members;
        if (group_id <= 0)
        {
            return members;
        }
        for (const long long pid : list_pids())
        {
            const auto fields = read_stat(pid);
            if (fields && fields->pgrp == group_id && !is_dead_state(fields->state))
            {
                members.push_back(pid);
            }
        }
        return members;
    }

    // ------------------------------------------------------------------------------------------------ ProcessHandle
    // A pidfd pins the process object; the start token read right after it is the identity every later check
    // compares against, so a pid reused after open_for_stop can never be acted on. Without pidfd (kernel < 5.3)
    // every call re-checks the token first (a narrow check-then-act window, disclosed in this file's header).

    std::expected<ProcessHandle, ProcessHandle::OpenError> ProcessHandle::open_for_stop(long long pid)
    {
        if (!valid_pid(pid))
        {
            return std::unexpected(OpenError{.no_such_process = true, .os_error = ESRCH});
        }
        const int fd = detail::pidfd_open_or_unavailable(static_cast<pid_t>(pid));
        if (fd < 0 && errno != ENOSYS)
        {
            const int error = errno;
            return std::unexpected(OpenError{.no_such_process = error == ESRCH, .os_error = error});
        }
        const auto token = start_token_of_any(pid);
        if (!token)
        {
            if (fd >= 0)
            {
                ::close(fd);
            }
            return std::unexpected(OpenError{.no_such_process = true, .os_error = ESRCH});
        }
        ProcessHandle opened;
        opened.pid_ = pid;
        opened.fd_ = fd;
        opened.token_at_open_ = *token;
        if (fd >= 0)
        {
            (void)::fcntl(fd, F_SETFD, FD_CLOEXEC);
        }
        return opened;
    }

    ProcessHandle::ProcessHandle(ProcessHandle&& other) noexcept
        : pid_(other.pid_), native_(other.native_), fd_(other.fd_), token_at_open_(other.token_at_open_)
    {
        other.native_ = nullptr;
        other.fd_ = -1;
    }

    ProcessHandle& ProcessHandle::operator=(ProcessHandle&& other) noexcept
    {
        if (this != &other)
        {
            if (fd_ >= 0)
            {
                ::close(fd_);
            }
            pid_ = other.pid_;
            native_ = other.native_;
            fd_ = other.fd_;
            token_at_open_ = other.token_at_open_;
            other.native_ = nullptr;
            other.fd_ = -1;
        }
        return *this;
    }

    ProcessHandle::~ProcessHandle()
    {
        if (fd_ >= 0)
        {
            ::close(fd_);
        }
    }

    long long ProcessHandle::pid() const { return pid_; }

    std::expected<std::string, ProcessHandle::QueryError> ProcessHandle::image_path() const
    {
        if (start_token_of_any(pid_) != token_at_open_)
        {
            return std::unexpected(QueryError{.os_error = ESRCH}); // the pid no longer names the pinned process
        }
        char buffer[4096];
        const std::string link = "/proc/" + std::to_string(pid_) + "/exe";
        const ssize_t n = ::readlink(link.c_str(), buffer, sizeof(buffer) - 1);
        const int error = errno;
        if (n <= 0 || start_token_of_any(pid_) != token_at_open_)
        {
            return std::unexpected(QueryError{.os_error = n <= 0 ? error : ESRCH});
        }
        std::string path(buffer, static_cast<std::size_t>(n));
        constexpr std::string_view kDeleted = " (deleted)";
        if (path.size() > kDeleted.size() && path.ends_with(kDeleted))
        {
            path.resize(path.size() - kDeleted.size());
        }
        return path;
    }

    std::optional<unsigned long long> ProcessHandle::start_token() const
    {
        return token_at_open_ != 0 ? std::optional<unsigned long long>(token_at_open_) : std::nullopt;
    }

    std::optional<std::string> ProcessHandle::exited_confirmed_by() const
    {
        if (fd_ >= 0)
        {
            pollfd fds[1] = {pollfd{fd_, POLLIN, 0}};
            if (::poll(fds, 1, 0) > 0 && (fds[0].revents & POLLIN) != 0)
            {
                return std::string("pidfd");
            }
            return std::nullopt;
        }
        return is_same_process_alive(pid_, token_at_open_) ? std::nullopt : std::optional<std::string>("proc");
    }

    ProcessHandle::TerminateResult ProcessHandle::terminate()
    {
        int result = -1;
        if (fd_ >= 0)
        {
            result = static_cast<int>(::syscall(SYS_pidfd_send_signal, fd_, SIGKILL, nullptr, 0));
        }
        else if (start_token_of_any(pid_) == token_at_open_)
        {
            result = ::kill(static_cast<pid_t>(pid_), SIGKILL);
        }
        else
        {
            errno = ESRCH;
        }
        if (result == 0)
        {
            return TerminateResult{.ok = true};
        }
        const int error = errno;
        // ESRCH = it already exited: reported like a Windows ACCESS_DENIED on an exited process, so the caller's
        // bounded wait confirms the exit instead of failing the stop.
        return TerminateResult{.ok = false, .access_denied = error == EPERM || error == ESRCH, .os_error = error};
    }

    ProcessHandle::WaitResult ProcessHandle::wait_exit(std::chrono::milliseconds bound) const
    {
        if (fd_ >= 0)
        {
            pollfd fds[1] = {pollfd{fd_, POLLIN, 0}};
            const int ready = ::poll(fds, 1, static_cast<int>(bound.count()));
            if (ready > 0)
            {
                return WaitResult::exited;
            }
            return ready == 0 ? WaitResult::timeout : WaitResult::failed;
        }
        return wait_process_gone(pid_, token_at_open_, bound) ? WaitResult::exited : WaitResult::timeout;
    }

    void* ProcessHandle::kill_tree_anchor() const { return nullptr; }

    const char* ProcessHandle::open_api_name() { return "pidfd_open"; }
    const char* ProcessHandle::image_api_name() { return "readlink(/proc/<pid>/exe)"; }
    const char* ProcessHandle::terminate_api_name() { return "pidfd_send_signal"; }
} // namespace kaarne::Platform
