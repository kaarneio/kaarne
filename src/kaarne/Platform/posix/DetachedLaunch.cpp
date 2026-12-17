// SPDX-License-Identifier: AGPL-3.0-or-later
// Platform::DetachedChild, POSIX backend. See
// Platform/DetachedLaunch.hpp. fork -> setsid -> fork: the intermediate reports the grandchild's pid on a
// CLOEXEC pipe and exits, so the long-lived child is reparented (init / a subreaper) and never becomes this
// process's zombie.

#include "kaarne/Platform/DetachedLaunch.hpp"

#include "kaarne/Platform/ProcessTable.hpp"

#include <cerrno>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

namespace kaarne::Platform
{
    namespace
    {
        void close_fd(int& fd)
        {
            if (fd >= 0)
            {
                ::close(fd);
            }
            fd = -1;
        }

        [[nodiscard]] std::string os_error_text(const char* step, int error)
        {
            return std::string(step) + " failed (" + std::strerror(error) + ")";
        }

        [[nodiscard]] long long remaining_ms(std::chrono::steady_clock::time_point deadline)
        {
            const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
            return left > 0 ? left : 0;
        }
    } // namespace

    struct DetachedChild::Impl
    {
        int stdout_read = -1;
        long long pid = 0;
        unsigned long long start = 0;
        std::string pending;

        ~Impl() { close_fd(stdout_read); }
    };

    DetachedChild::DetachedChild(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
    DetachedChild::~DetachedChild() = default;

    std::expected<std::unique_ptr<DetachedChild>, std::string> DetachedChild::launch(
        const CommandSpec& command, std::string_view stdin_document, std::chrono::milliseconds write_timeout)
    {
        const std::vector<std::string> argv_strings = posix_argv(command);
        if (argv_strings.empty())
        {
            return std::unexpected(std::string("empty command"));
        }
        std::vector<char*> argv;
        for (const auto& arg : argv_strings)
        {
            argv.push_back(const_cast<char*>(arg.c_str()));
        }
        argv.push_back(nullptr);
        const std::string cwd = command.cwd.empty() ? std::string() : command.cwd.string();

        int in_pipe[2] = {-1, -1};
        int out_pipe[2] = {-1, -1};
        int pid_pipe[2] = {-1, -1};
        if (::pipe2(in_pipe, O_CLOEXEC) != 0 || ::pipe2(out_pipe, O_CLOEXEC) != 0 || ::pipe2(pid_pipe, O_CLOEXEC) != 0)
        {
            const int error = errno;
            for (int* fd : {&in_pipe[0], &in_pipe[1], &out_pipe[0], &out_pipe[1], &pid_pipe[0], &pid_pipe[1]})
            {
                close_fd(*fd);
            }
            return std::unexpected(os_error_text("pipe2", error));
        }

        const pid_t intermediate = ::fork();
        if (intermediate < 0)
        {
            const int error = errno;
            for (int* fd : {&in_pipe[0], &in_pipe[1], &out_pipe[0], &out_pipe[1], &pid_pipe[0], &pid_pipe[1]})
            {
                close_fd(*fd);
            }
            return std::unexpected(os_error_text("fork", error));
        }
        if (intermediate == 0)
        {
            // Intermediate: async-signal-safe calls only from here on.
            ::setsid();
            const pid_t grandchild = ::fork();
            if (grandchild < 0)
            {
                ::_exit(127);
            }
            if (grandchild > 0)
            {
                const long long value = grandchild;
                (void)!::write(pid_pipe[1], &value, sizeof(value));
                ::_exit(0);
            }
            // Grandchild: stdin/stdout on the two pipes, stderr on /dev/null, nothing else open.
            if (::dup2(in_pipe[0], 0) < 0 || ::dup2(out_pipe[1], 1) < 0)
            {
                ::_exit(127);
            }
            const int null_fd = ::open("/dev/null", O_WRONLY);
            if (null_fd >= 0)
            {
                (void)::dup2(null_fd, 2);
            }
            const long max_fd = ::sysconf(_SC_OPEN_MAX);
            for (int fd = 3; fd < (max_fd > 0 && max_fd < 65536 ? max_fd : 65536); ++fd)
            {
                ::close(fd);
            }
            ::signal(SIGPIPE, SIG_DFL);
            if (!cwd.empty() && ::chdir(cwd.c_str()) != 0)
            {
                ::_exit(127);
            }
            ::execv(argv[0], argv.data());
            ::_exit(127);
        }

        close_fd(in_pipe[0]);
        close_fd(out_pipe[1]);
        close_fd(pid_pipe[1]);
        long long grandchild = 0;
        ssize_t got = 0;
        do
        {
            got = ::read(pid_pipe[0], &grandchild, sizeof(grandchild));
        } while (got < 0 && errno == EINTR);
        close_fd(pid_pipe[0]);
        int status = 0;
        while (::waitpid(intermediate, &status, 0) < 0 && errno == EINTR)
        {
        }
        if (got != static_cast<ssize_t>(sizeof(grandchild)) || grandchild <= 0)
        {
            close_fd(in_pipe[1]);
            close_fd(out_pipe[0]);
            return std::unexpected(std::string("fork (detached child) failed"));
        }

        auto impl = std::make_unique<Impl>();
        impl->stdout_read = out_pipe[0];
        impl->pid = grandchild;
        // Qualified: inside DetachedChild's own member scope an unqualified start_token names the member
        // DetachedChild::start_token() const, not ProcessTable's free function (GCC rejects the call).
        impl->start = Platform::start_token(grandchild).value_or(0);
        auto child = std::make_unique<DetachedChild>(std::move(impl));

        // The document (non-blocking, bounded), then EOF.
        const int flags = ::fcntl(in_pipe[1], F_GETFL);
        (void)::fcntl(in_pipe[1], F_SETFL, flags | O_NONBLOCK);
        const auto deadline = std::chrono::steady_clock::now() + write_timeout;
        std::size_t offset = 0;
        std::string failure;
        while (offset < stdin_document.size())
        {
            const ssize_t wrote = ::write(in_pipe[1], stdin_document.data() + offset, stdin_document.size() - offset);
            if (wrote > 0)
            {
                offset += static_cast<std::size_t>(wrote);
                continue;
            }
            if (wrote < 0 && errno == EINTR)
            {
                continue;
            }
            if (wrote < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            {
                const long long left = remaining_ms(deadline);
                if (left == 0)
                {
                    failure = "write (launch document) timed out";
                    break;
                }
                pollfd pfd{in_pipe[1], POLLOUT, 0};
                (void)::poll(&pfd, 1, static_cast<int>(left));
                continue;
            }
            failure = os_error_text("write (launch document)", errno);
            break;
        }
        close_fd(in_pipe[1]);
        if (!failure.empty())
        {
            (void)child->terminate(std::chrono::milliseconds(5000));
            return std::unexpected(failure);
        }
        return child;
    }

    long long DetachedChild::pid() const { return impl_->pid; }
    unsigned long long DetachedChild::start_token() const { return impl_->start; }

    DetachedChild::LineStatus DetachedChild::read_line(std::chrono::milliseconds timeout, std::string& line)
    {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        for (;;)
        {
            if (const auto eol = impl_->pending.find('\n'); eol != std::string::npos)
            {
                line = impl_->pending.substr(0, eol);
                if (!line.empty() && line.back() == '\r')
                {
                    line.pop_back();
                }
                impl_->pending.erase(0, eol + 1);
                return LineStatus::line;
            }
            if (impl_->stdout_read < 0)
            {
                line = impl_->pending;
                return LineStatus::eof;
            }
            const long long left = remaining_ms(deadline);
            if (left == 0)
            {
                line = impl_->pending;
                return LineStatus::timeout;
            }
            pollfd pfd{impl_->stdout_read, POLLIN, 0};
            const int ready = ::poll(&pfd, 1, static_cast<int>(left));
            if (ready < 0 && errno == EINTR)
            {
                continue;
            }
            if (ready <= 0)
            {
                continue; // the deadline check above decides
            }
            char buffer[4096];
            const ssize_t got = ::read(impl_->stdout_read, buffer, sizeof(buffer));
            if (got < 0 && errno == EINTR)
            {
                continue;
            }
            if (got <= 0)
            {
                line = impl_->pending;
                return LineStatus::eof;
            }
            impl_->pending.append(buffer, static_cast<std::size_t>(got));
        }
    }

    void DetachedChild::close_stdout() { close_fd(impl_->stdout_read); }

    bool DetachedChild::terminate(std::chrono::milliseconds bound)
    {
        if (impl_->pid <= 0 || impl_->start == 0 || !is_same_process_alive(impl_->pid, impl_->start))
        {
            return true;
        }
        (void)signal_process(impl_->pid, impl_->start, StopSignal::kill);
        return wait_process_gone(impl_->pid, impl_->start, bound);
    }

    bool DetachedChild::exited() const
    {
        return impl_->pid <= 0 || impl_->start == 0 || !is_same_process_alive(impl_->pid, impl_->start);
    }

    OutsideJobStart start_process_outside_job(const std::string&, const std::filesystem::path&, std::chrono::milliseconds)
    {
        OutsideJobStart result;
        result.error = "starting a process outside a job object is a Windows mechanism";
        return result;
    }

    long long lend_own_process_handle(void*)
    {
        return 0; // An orphan is re-parented by the kernel, there is no stale parent pid to reserve
    }

    void* open_process_for_wait(long long)
    {
        return nullptr;
    }

    void set_environment_utf8(const std::vector<std::pair<std::string, std::string>>& entries)
    {
        for (const auto& [name, value] : entries)
        {
            (void)setenv(name.c_str(), value.c_str(), 1);
        }
    }

    bool resume_if_outside_every_job(void*& /*process*/, void*& /*thread*/)
    {
        return true; // no job objects here
    }
} // namespace kaarne::Platform
