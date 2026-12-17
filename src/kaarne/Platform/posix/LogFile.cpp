// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Platform/LogFile.hpp"

#include <cerrno>
#include <cstdio>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <utility>

namespace kaarne::Platform
{
    std::FILE* fopen_append(const std::filesystem::path::value_type* path) noexcept
    {
        return std::fopen(path, "a");
    }

    LogFile::LogFile(LogFile&& other) noexcept : handle_(std::exchange(other.handle_, -1)) {}

    LogFile& LogFile::operator=(LogFile&& other) noexcept
    {
        if (this != &other)
        {
            close();
            handle_ = std::exchange(other.handle_, -1);
        }
        return *this;
    }

    LogFile::~LogFile()
    {
        close();
    }

    LogFile LogFile::open(const std::filesystem::path& path, Mode mode, int& error) noexcept
    {
        LogFile f;
        int fd = -1;
        switch (mode)
        {
        case Mode::append:
            fd = ::open(path.c_str(), O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0666);
            break;
        case Mode::read:
            fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
            break;
        case Mode::lock_shared:
        case Mode::lock_exclusive:
            fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0666);
            if (fd >= 0 && ::flock(fd, (mode == Mode::lock_exclusive ? LOCK_EX : LOCK_SH) | LOCK_NB) != 0)
            {
                error = errno;
                ::close(fd);
                return f;
            }
            break;
        }
        if (fd < 0)
        {
            error = errno;
            return f;
        }
        error = 0;
        f.handle_ = fd;
        return f;
    }

    bool LogFile::valid() const noexcept
    {
        return handle_ >= 0;
    }

    bool LogFile::write(const char* data, std::size_t size) const noexcept
    {
        if (!valid())
        {
            return false;
        }
        if (size == 0)
        {
            return true;
        }
        const auto n = ::write(static_cast<int>(handle_), data, size);
        return n >= 0 && static_cast<std::size_t>(n) == size;
    }

    long long LogFile::read(char* data, std::size_t size) const noexcept
    {
        if (!valid())
        {
            return -1;
        }
        const auto n = ::read(static_cast<int>(handle_), data, size);
        return n < 0 ? -1 : static_cast<long long>(n);
    }

    std::optional<std::uint64_t> LogFile::size() const noexcept
    {
        struct stat st{};
        if (!valid() || ::fstat(static_cast<int>(handle_), &st) != 0)
        {
            return std::nullopt;
        }
        return static_cast<std::uint64_t>(st.st_size);
    }

    std::optional<FileIdentity> LogFile::identity() const noexcept
    {
        struct stat st{};
        if (!valid() || ::fstat(static_cast<int>(handle_), &st) != 0)
        {
            return std::nullopt;
        }
        return FileIdentity{static_cast<std::uint64_t>(st.st_dev), static_cast<std::uint64_t>(st.st_ino)};
    }

    void LogFile::close() noexcept
    {
        if (valid())
        {
            ::close(static_cast<int>(handle_));
            handle_ = -1;
        }
    }

    std::optional<FileIdentity> file_identity(const std::filesystem::path& path) noexcept
    {
        struct stat st{};
        if (::stat(path.c_str(), &st) != 0)
        {
            return std::nullopt;
        }
        return FileIdentity{static_cast<std::uint64_t>(st.st_dev), static_cast<std::uint64_t>(st.st_ino)};
    }

    bool rename_no_replace(const std::filesystem::path& from, const std::filesystem::path& to, bool& exists) noexcept
    {
        exists = false;
        if (::link(from.c_str(), to.c_str()) == 0)
        {
            ::unlink(from.c_str());
            return true;
        }
        exists = errno == EEXIST;
        return false;
    }

    void rename_no_copy(const std::filesystem::path& from, const std::filesystem::path& to, std::error_code& ec) noexcept
    {
        ec.clear();
        if (::rename(from.c_str(), to.c_str()) != 0)
        {
            ec.assign(errno, std::generic_category());
        }
    }

    bool is_lock_busy_error(int error) noexcept
    {
        return error == EWOULDBLOCK || error == EAGAIN;
    }

    std::uint32_t current_process_id() noexcept
    {
        return static_cast<std::uint32_t>(::getpid());
    }
} // namespace kaarne::Platform
