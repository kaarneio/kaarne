// SPDX-License-Identifier: AGPL-3.0-or-later
// Platform::Daemon, POSIX backend. See Platform/Daemon.hpp.

#include "kaarne/Platform/Daemon.hpp"

#include "kaarne/Platform/ProcessTable.hpp"

#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

extern char** environ;

namespace kaarne::Platform
{
    namespace
    {
        [[nodiscard]] std::string os_error_text(const std::string& step, int error)
        {
            return step + " failed (" + std::strerror(error) + ")";
        }

        void close_fd(int& fd)
        {
            if (fd >= 0)
            {
                ::close(fd);
            }
            fd = -1;
        }

        // `dir` exists as a directory owned by this user and private to it (created 0700 when missing).
        [[nodiscard]] std::expected<std::filesystem::path, std::string> private_dir(const std::filesystem::path& dir)
        {
            const std::string text = dir.string();
            if (::mkdir(text.c_str(), 0700) != 0 && errno != EEXIST)
            {
                return std::unexpected(os_error_text("mkdir " + text, errno));
            }
            struct stat st{};
            if (::lstat(text.c_str(), &st) != 0)
            {
                return std::unexpected(os_error_text("lstat " + text, errno));
            }
            if (S_ISLNK(st.st_mode) || !S_ISDIR(st.st_mode))
            {
                return std::unexpected(text + " is not a directory (a symlink or a file) -- refusing it as the instance lock directory");
            }
            if (st.st_uid != ::geteuid())
            {
                return std::unexpected(text + " is owned by uid " + std::to_string(st.st_uid) + ", not this user (" + std::to_string(::geteuid())
                    + ") -- refusing it as the instance lock directory");
            }
            if ((st.st_mode & 077) != 0 && ::chmod(text.c_str(), 0700) != 0)
            {
                return std::unexpected(os_error_text("chmod 0700 " + text, errno));
            }
            return dir;
        }

        [[nodiscard]] bool same_inode(int fd, const std::filesystem::path& path)
        {
            struct stat by_fd{};
            struct stat by_path{};
            return ::fstat(fd, &by_fd) == 0 && ::stat(path.c_str(), &by_path) == 0 && by_fd.st_ino == by_path.st_ino
                && by_fd.st_dev == by_path.st_dev;
        }

        // A held lock is retried this many times, this far apart, before it counts as held elsewhere: a probe holds a
        // shared lock for microseconds, a real owner for its whole life.
        constexpr int kLockAttempts = 6;
        constexpr auto kLockRetryDelay = std::chrono::milliseconds(20);
    } // namespace

    std::expected<std::filesystem::path, std::string> instance_lock_dir()
    {
        if (const char* runtime = std::getenv("XDG_RUNTIME_DIR"); runtime != nullptr && runtime[0] == '/')
        {
            struct stat st{};
            if (::stat(runtime, &st) == 0 && S_ISDIR(st.st_mode))
            {
                return private_dir(std::filesystem::path(runtime) / "kaarne");
            }
        }
        std::error_code ec;
        std::filesystem::path base = std::filesystem::temp_directory_path(ec);
        if (ec || base.empty())
        {
            base = "/tmp";
        }
        return private_dir(base / ("kaarne-run-" + std::to_string(::geteuid())));
    }

    InstanceLock::~InstanceLock()
    {
        release();
    }

    InstanceLock::State InstanceLock::acquire(const std::filesystem::path& path, std::string_view identity, std::string& error)
    {
        error.clear();
        if (fd_ >= 0)
        {
            return State::acquired;
        }
        for (int attempt = 1;; ++attempt)
        {
            int fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
            if (fd < 0)
            {
                if (errno == EINTR)
                {
                    continue;
                }
                error = os_error_text("open " + path.string(), errno);
                return State::error;
            }
            if (::flock(fd, LOCK_EX | LOCK_NB) != 0)
            {
                const int lock_error = errno;
                close_fd(fd);
                if (lock_error == EINTR)
                {
                    continue;
                }
                if (lock_error != EWOULDBLOCK)
                {
                    error = os_error_text("flock " + path.string(), lock_error);
                    return State::error;
                }
                if (attempt >= kLockAttempts)
                {
                    return State::held_elsewhere;
                }
                std::this_thread::sleep_for(kLockRetryDelay);
                continue;
            }
            // Locked -- but a releasing owner may have unlinked the path after we opened it: the lock is then on a
            // file nobody else can see. Only a lock on the inode the path names right now counts.
            if (!same_inode(fd, path))
            {
                close_fd(fd);
                if (attempt >= kLockAttempts * 4)
                {
                    error = "the lock file " + path.string() + " keeps being replaced";
                    return State::error;
                }
                continue;
            }
            if (::ftruncate(fd, 0) != 0)
            {
                error = os_error_text("ftruncate " + path.string(), errno);
                close_fd(fd);
                return State::error;
            }
            std::size_t offset = 0;
            while (offset < identity.size())
            {
                const ssize_t wrote = ::pwrite(fd, identity.data() + offset, identity.size() - offset, static_cast<off_t>(offset));
                if (wrote < 0 && errno == EINTR)
                {
                    continue;
                }
                if (wrote <= 0)
                {
                    error = os_error_text("write " + path.string(), errno);
                    close_fd(fd);
                    return State::error;
                }
                offset += static_cast<std::size_t>(wrote);
            }
            fd_ = fd;
            path_ = path;
            return State::acquired;
        }
    }

    void InstanceLock::release()
    {
        if (fd_ < 0)
        {
            return;
        }
        // Still ours to remove only while the path names the locked inode (nobody else can have replaced it while
        // we held the lock; the check keeps a manual `rm` from turning into removing a successor's file).
        if (same_inode(fd_, path_))
        {
            (void)!::ftruncate(fd_, 0);
            ::unlink(path_.c_str());
        }
        close_fd(fd_); // drops the flock
        path_.clear();
    }

    InstanceLockProbe probe_instance_lock(const std::filesystem::path& path)
    {
        InstanceLockProbe probe;
        int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        if (fd < 0)
        {
            return probe;
        }
        int rc = 0;
        do
        {
            rc = ::flock(fd, LOCK_SH | LOCK_NB);
        } while (rc != 0 && errno == EINTR);
        if (rc == 0)
        {
            ::flock(fd, LOCK_UN);
            close_fd(fd);
            return probe;
        }
        if (errno != EWOULDBLOCK)
        {
            close_fd(fd);
            return probe;
        }
        probe.held = true;
        char buffer[4096];
        for (;;)
        {
            const ssize_t got = ::read(fd, buffer, sizeof(buffer));
            if (got < 0 && errno == EINTR)
            {
                continue;
            }
            if (got <= 0 || probe.identity.size() > 64 * 1024)
            {
                break;
            }
            probe.identity.append(buffer, static_cast<std::size_t>(got));
        }
        close_fd(fd);
        return probe;
    }

    std::expected<DaemonSpawn, std::string> spawn_daemon(const CommandSpec& command, const std::filesystem::path& log_path, std::string_view header)
    {
        // Everything the children need is built BEFORE fork: after it, only async-signal-safe calls.
        const std::vector<std::string> argv_strings = posix_argv(command);
        if (argv_strings.empty() || argv_strings.front().empty() || argv_strings.front().front() != '/')
        {
            return std::unexpected(std::string("the daemon program must be an absolute path"));
        }
        std::vector<char*> argv;
        for (const auto& arg : argv_strings)
        {
            argv.push_back(const_cast<char*>(arg.c_str()));
        }
        argv.push_back(nullptr);
        std::vector<char*> envp;
        for (char** entry = environ; entry != nullptr && *entry != nullptr; ++entry)
        {
            if (std::strncmp(*entry, "KAARNE_CONTAINMENT_", 19) != 0)
            {
                envp.push_back(*entry);
            }
        }
        envp.push_back(nullptr);
        const std::string cwd = command.cwd.empty() ? std::string() : command.cwd.string();

        int log_fd = ::open(log_path.c_str(), O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0600);
        if (log_fd < 0)
        {
            return std::unexpected(os_error_text("open " + log_path.string(), errno));
        }
        if (!header.empty())
        {
            (void)!::write(log_fd, header.data(), header.size());
        }
        int null_fd = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
        if (null_fd < 0)
        {
            const int error = errno;
            close_fd(log_fd);
            return std::unexpected(os_error_text("open /dev/null", error));
        }
        int pid_pipe[2] = {-1, -1};
        int exec_pipe[2] = {-1, -1};
        if (::pipe2(pid_pipe, O_CLOEXEC) != 0 || ::pipe2(exec_pipe, O_CLOEXEC) != 0)
        {
            const int error = errno;
            for (int* fd : {&log_fd, &null_fd, &pid_pipe[0], &pid_pipe[1], &exec_pipe[0], &exec_pipe[1]})
            {
                close_fd(*fd);
            }
            return std::unexpected(os_error_text("pipe2", error));
        }

        const pid_t intermediate = ::fork();
        if (intermediate < 0)
        {
            const int error = errno;
            for (int* fd : {&log_fd, &null_fd, &pid_pipe[0], &pid_pipe[1], &exec_pipe[0], &exec_pipe[1]})
            {
                close_fd(*fd);
            }
            return std::unexpected(os_error_text("fork", error));
        }
        if (intermediate == 0)
        {
            // Intermediate: a new session (no controlling terminal), then the daemon, then gone.
            ::setsid();
            const pid_t daemon = ::fork();
            if (daemon < 0)
            {
                ::_exit(127);
            }
            if (daemon > 0)
            {
                const long long value = daemon;
                (void)!::write(pid_pipe[1], &value, sizeof(value));
                ::_exit(0);
            }
            // The daemon: a clean signal state (exec keeps an ignored disposition and the mask), the three
            // standard streams, and nothing else open but the exec-status pipe (CLOEXEC: exec closes it).
            sigset_t none;
            sigemptyset(&none);
            ::sigprocmask(SIG_SETMASK, &none, nullptr);
            for (const int signo : {SIGPIPE, SIGTERM, SIGINT, SIGHUP, SIGCHLD})
            {
                ::signal(signo, SIG_DFL);
            }
            if (::dup2(null_fd, 0) < 0 || ::dup2(log_fd, 1) < 0 || ::dup2(log_fd, 2) < 0)
            {
                const int error = errno;
                (void)!::write(exec_pipe[1], &error, sizeof(error));
                ::_exit(127);
            }
            const long max_fd = ::sysconf(_SC_OPEN_MAX);
            const int limit = max_fd > 0 && max_fd < 65536 ? static_cast<int>(max_fd) : 65536;
            for (int fd = 3; fd < limit; ++fd)
            {
                if (fd != exec_pipe[1])
                {
                    ::close(fd);
                }
            }
            if (!cwd.empty() && ::chdir(cwd.c_str()) != 0)
            {
                const int error = errno;
                (void)!::write(exec_pipe[1], &error, sizeof(error));
                ::_exit(127);
            }
            ::execve(argv[0], argv.data(), envp.data());
            const int error = errno;
            (void)!::write(exec_pipe[1], &error, sizeof(error));
            ::_exit(127);
        }

        close_fd(log_fd);
        close_fd(null_fd);
        close_fd(pid_pipe[1]);
        close_fd(exec_pipe[1]);
        long long daemon = 0;
        ssize_t got = 0;
        do
        {
            got = ::read(pid_pipe[0], &daemon, sizeof(daemon));
        } while (got < 0 && errno == EINTR);
        close_fd(pid_pipe[0]);
        int status = 0;
        while (::waitpid(intermediate, &status, 0) < 0 && errno == EINTR)
        {
        }
        if (got != static_cast<ssize_t>(sizeof(daemon)) || daemon <= 0)
        {
            close_fd(exec_pipe[0]);
            return std::unexpected(std::string("fork (the detached daemon) failed"));
        }
        // EOF here = the exec succeeded (the CLOEXEC write end closed); four bytes = the errno it failed with.
        int exec_error = 0;
        do
        {
            got = ::read(exec_pipe[0], &exec_error, sizeof(exec_error));
        } while (got < 0 && errno == EINTR);
        close_fd(exec_pipe[0]);
        if (got == static_cast<ssize_t>(sizeof(exec_error)))
        {
            return std::unexpected(os_error_text("exec " + argv_strings.front(), exec_error));
        }
        DaemonSpawn spawned;
        spawned.pid = daemon;
        spawned.start_token = start_token(daemon).value_or(0);
        return spawned;
    }
} // namespace kaarne::Platform
