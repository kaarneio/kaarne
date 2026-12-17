// SPDX-License-Identifier: AGPL-3.0-or-later
// Platform::LocalPipe, POSIX backend: AF_UNIX stream sockets (see LocalPipe.hpp for the contract).

#include "kaarne/Platform/LocalPipe.hpp"

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <ctime>

#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <unistd.h>

#include <atomic>
#include <thread>
#include <utility>

namespace kaarne::Platform
{
    namespace
    {
        [[nodiscard]] LocalPipeError make_error(int code, std::string what)
        {
            LocalPipeError error;
            error.os_error = code;
            error.message = std::move(what) + ": " + std::strerror(code);
            return error;
        }

        [[nodiscard]] long long now_ms()
        {
            timespec ts{};
            clock_gettime(CLOCK_MONOTONIC, &ts);
            return static_cast<long long>(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
        }

        [[nodiscard]] bool fill_address(const std::string& endpoint, sockaddr_un& address, LocalPipeError& error)
        {
            std::memset(&address, 0, sizeof(address));
            address.sun_family = AF_UNIX;
            if (endpoint.empty() || endpoint.size() >= sizeof(address.sun_path))
            {
                error.message = "socket path empty or too long (" + std::to_string(endpoint.size()) + " bytes, max "
                    + std::to_string(sizeof(address.sun_path) - 1) + "): " + endpoint;
                error.os_error = ENAMETOOLONG;
                return false;
            }
            std::memcpy(address.sun_path, endpoint.data(), endpoint.size());
            return true;
        }
    } // namespace

    std::string local_pipe_endpoint(const std::filesystem::path& socket_dir, std::string_view name)
    {
        return (socket_dir / (std::string(name) + ".sock")).string();
    }

    // ---- stream ----------------------------------------------------------------------------------------------

    struct LocalPipeStream::Impl
    {
        int fd = -1;
        std::atomic<bool> cancelled{false};

        ~Impl()
        {
            if (fd >= 0)
            {
                ::close(fd);
            }
        }
    };

    LocalPipeStream::LocalPipeStream(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
    LocalPipeStream::~LocalPipeStream() = default;

    namespace
    {
        [[nodiscard]] std::unique_ptr<LocalPipeStream> wrap_stream(int fd)
        {
            auto impl = std::make_unique<LocalPipeStream::Impl>();
            impl->fd = fd;
            return std::make_unique<LocalPipeStream>(std::move(impl));
        }
    } // namespace

    LocalPipeStream::ReadResult LocalPipeStream::read_some(char* buffer, std::size_t capacity, std::chrono::milliseconds timeout)
    {
        ReadResult result;
        if (impl_->cancelled.load())
        {
            return result;
        }
        pollfd entry{impl_->fd, POLLIN, 0};
        const int ready = ::poll(&entry, 1, static_cast<int>(timeout.count()));
        if (ready == 0)
        {
            result.status = ReadStatus::timeout;
            return result;
        }
        if (ready < 0)
        {
            result.status = errno == EINTR ? ReadStatus::timeout : ReadStatus::error;
            result.os_error = errno;
            return result;
        }
        const ssize_t got = ::recv(impl_->fd, buffer, capacity, 0);
        if (got > 0)
        {
            result.status = ReadStatus::data;
            result.bytes = static_cast<std::size_t>(got);
            return result;
        }
        if (got == 0 || impl_->cancelled.load())
        {
            return result; // closed
        }
        result.status = (errno == EAGAIN || errno == EINTR) ? ReadStatus::timeout
            : (errno == ECONNRESET || errno == EPIPE) ? ReadStatus::closed : ReadStatus::error;
        result.os_error = errno;
        return result;
    }

    std::expected<void, LocalPipeError> LocalPipeStream::write_all(std::string_view bytes, std::chrono::milliseconds timeout)
    {
        const long long deadline = now_ms() + timeout.count();
        while (!bytes.empty())
        {
            if (impl_->cancelled.load())
            {
                LocalPipeError error = make_error(ECANCELED, "local pipe cancelled");
                error.closed = true;
                return std::unexpected(error);
            }
            const long long remaining = deadline - now_ms();
            if (remaining <= 0)
            {
                LocalPipeError error = make_error(ETIMEDOUT, "write deadline passed");
                error.timed_out = true;
                return std::unexpected(error);
            }
            pollfd entry{impl_->fd, POLLOUT, 0};
            const int ready = ::poll(&entry, 1, static_cast<int>(remaining));
            if (ready <= 0)
            {
                continue; // timeout re-checked above, EINTR retried
            }
            const ssize_t sent = ::send(impl_->fd, bytes.data(), bytes.size(), MSG_NOSIGNAL);
            if (sent < 0)
            {
                if (errno == EAGAIN || errno == EINTR)
                {
                    continue;
                }
                LocalPipeError error = make_error(errno, "send failed");
                error.closed = errno == EPIPE || errno == ECONNRESET;
                return std::unexpected(error);
            }
            bytes.remove_prefix(static_cast<std::size_t>(sent));
        }
        return {};
    }

    void LocalPipeStream::cancel()
    {
        impl_->cancelled.store(true);
        ::shutdown(impl_->fd, SHUT_RDWR); // wakes a poll() on another thread; queued data was already handed over
    }

    // ---- listener --------------------------------------------------------------------------------------------

    struct LocalPipeListener::Impl
    {
        std::string endpoint;
        int fd = -1;
        int wake[2] = {-1, -1};
        bool bound = false;
        std::atomic<bool> cancelled{false};

        ~Impl()
        {
            if (fd >= 0)
            {
                ::close(fd);
            }
            if (bound)
            {
                ::unlink(endpoint.c_str());
            }
            for (int& end : wake)
            {
                if (end >= 0)
                {
                    ::close(end);
                }
            }
        }
    };

    LocalPipeListener::LocalPipeListener(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
    LocalPipeListener::~LocalPipeListener() = default;

    const std::string& LocalPipeListener::endpoint() const
    {
        return impl_->endpoint;
    }

    std::expected<std::unique_ptr<LocalPipeListener>, LocalPipeError> LocalPipeListener::listen(const std::string& endpoint)
    {
        auto impl = std::make_unique<Impl>();
        impl->endpoint = endpoint;
        sockaddr_un address{};
        LocalPipeError error;
        if (!fill_address(endpoint, address, error))
        {
            return std::unexpected(error);
        }
        impl->fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (impl->fd < 0)
        {
            return std::unexpected(make_error(errno, "socket failed"));
        }
        const mode_t previous = ::umask(0177);
        const int bound = ::bind(impl->fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address));
        const int bind_errno = errno;
        ::umask(previous);
        if (bound != 0)
        {
            LocalPipeError failed = make_error(bind_errno, "bind failed for " + endpoint);
            failed.name_in_use = bind_errno == EADDRINUSE;
            return std::unexpected(failed);
        }
        impl->bound = true;
        if (::listen(impl->fd, 8) != 0)
        {
            return std::unexpected(make_error(errno, "listen failed for " + endpoint));
        }
        if (::pipe2(impl->wake, O_CLOEXEC | O_NONBLOCK) != 0)
        {
            return std::unexpected(make_error(errno, "pipe2 failed"));
        }
        return std::make_unique<LocalPipeListener>(std::move(impl));
    }

    std::expected<std::unique_ptr<LocalPipeStream>, LocalPipeError> LocalPipeListener::accept(std::chrono::milliseconds timeout)
    {
        if (impl_->cancelled.load())
        {
            return std::unique_ptr<LocalPipeStream>{};
        }
        pollfd entries[2] = {{impl_->fd, POLLIN, 0}, {impl_->wake[0], POLLIN, 0}};
        const int ready = ::poll(entries, 2, static_cast<int>(timeout.count()));
        if (ready <= 0 || impl_->cancelled.load() || (entries[0].revents & POLLIN) == 0)
        {
            return std::unique_ptr<LocalPipeStream>{};
        }
        const int client = ::accept4(impl_->fd, nullptr, nullptr, SOCK_CLOEXEC);
        if (client < 0)
        {
            if (errno == EAGAIN || errno == EINTR || errno == ECONNABORTED)
            {
                return std::unique_ptr<LocalPipeStream>{};
            }
            return std::unexpected(make_error(errno, "accept failed"));
        }
        ucred peer{};
        socklen_t length = sizeof(peer);
        if (::getsockopt(client, SOL_SOCKET, SO_PEERCRED, &peer, &length) != 0 || peer.uid != ::geteuid())
        {
            ::close(client); // another user: dropped without a word
            return std::unique_ptr<LocalPipeStream>{};
        }
        return wrap_stream(client);
    }

    void LocalPipeListener::cancel()
    {
        impl_->cancelled.store(true);
        const char byte = 1;
        [[maybe_unused]] const ssize_t ignored = ::write(impl_->wake[1], &byte, 1);
    }

    // ---- client ----------------------------------------------------------------------------------------------

    std::expected<std::unique_ptr<LocalPipeStream>, LocalPipeError> connect_local_pipe(const std::string& endpoint, std::chrono::milliseconds timeout)
    {
        sockaddr_un address{};
        LocalPipeError error;
        if (!fill_address(endpoint, address, error))
        {
            return std::unexpected(error);
        }
        const long long deadline = now_ms() + timeout.count();
        int last_errno = 0;
        for (;;)
        {
            const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
            if (fd < 0)
            {
                return std::unexpected(make_error(errno, "socket failed"));
            }
            if (::connect(fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0)
            {
                return wrap_stream(fd);
            }
            last_errno = errno;
            ::close(fd);
            if (last_errno != ENOENT && last_errno != ECONNREFUSED && last_errno != EAGAIN)
            {
                return std::unexpected(make_error(last_errno, "connect failed for " + endpoint));
            }
            if (now_ms() >= deadline)
            {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        LocalPipeError failed = make_error(last_errno, "no server on " + endpoint);
        failed.not_found = true;
        return std::unexpected(failed);
    }

    void detach_standard_streams()
    {
        std::fflush(stdout);
        std::fflush(stderr);
        const int null_fd = ::open("/dev/null", O_RDWR | O_CLOEXEC);
        if (null_fd < 0)
        {
            return;
        }
        ::dup2(null_fd, 0);
        ::dup2(null_fd, 1);
        ::dup2(null_fd, 2);
        if (null_fd > 2)
        {
            ::close(null_fd);
        }
    }
} // namespace kaarne::Platform
