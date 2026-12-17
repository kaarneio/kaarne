// SPDX-License-Identifier: AGPL-3.0-or-later
// Platform::FreezeDump -- POSIX backend.
//
// The raw file and the thread id are real. Thread stacks, the process dump
// and symbols are honest no-ops: supported() is false and the trap writes
// "unsupported on this platform" instead of faking a result (Platform/
// README.md). A gcore/ptrace-based capture would need a helper process,
// which is out of this task's scope.

#include "kaarne/Platform/FreezeDump.hpp"

#include <cerrno>
#include <fcntl.h>
#include <pthread.h>
#include <unistd.h>

#if defined(__linux__)
#include <sys/syscall.h>
#endif

namespace kaarne::Platform
{
    std::uint32_t current_os_thread_id() noexcept
    {
#if defined(__linux__)
        return static_cast<std::uint32_t>(::syscall(SYS_gettid));
#else
        return static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(pthread_self()));
#endif
    }

    RawAppendFile::~RawAppendFile()
    {
        close();
    }

    bool RawAppendFile::open(const std::filesystem::path& path)
    {
        close();
        const int fd = ::open(path.c_str(), O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0644);
        if (fd < 0)
        {
            return false;
        }
        native_ = fd;
        return true;
    }

    bool RawAppendFile::write(const char* data, std::size_t size) noexcept
    {
        if (native_ < 0)
        {
            return false;
        }
        while (size > 0)
        {
            const ssize_t n = ::write(static_cast<int>(native_), data, size);
            if (n < 0 && errno == EINTR)
            {
                continue;
            }
            if (n <= 0)
            {
                return false;
            }
            data += n;
            size -= static_cast<std::size_t>(n);
        }
        return true;
    }

    void RawAppendFile::flush() noexcept
    {
        if (native_ >= 0)
        {
            (void)::fsync(static_cast<int>(native_));
        }
    }

    void RawAppendFile::close() noexcept
    {
        if (native_ >= 0)
        {
            ::close(static_cast<int>(native_));
            native_ = -1;
        }
    }

    bool RawAppendFile::is_open() const noexcept
    {
        return native_ >= 0;
    }

    struct ThreadStackCapture::Impl
    {
        CapturedThread empty{};
    };

    ThreadStackCapture::~ThreadStackCapture()
    {
        delete impl_;
    }

    bool ThreadStackCapture::init()
    {
        if (impl_ == nullptr)
        {
            impl_ = new Impl();
        }
        return true;
    }

    bool ThreadStackCapture::supported() const noexcept
    {
        return false;
    }

    void ThreadStackCapture::refresh_modules() noexcept {}

    std::size_t ThreadStackCapture::capture_registers() noexcept
    {
        return 0;
    }

    void ThreadStackCapture::unwind() noexcept {}

    void ThreadStackCapture::release_copies() noexcept {}

    std::size_t ThreadStackCapture::thread_count() const noexcept
    {
        return 0;
    }

    std::size_t ThreadStackCapture::threads_seen() const noexcept
    {
        return 0;
    }

    const CapturedThread& ThreadStackCapture::thread(std::size_t) const noexcept
    {
        static const CapturedThread empty{};
        return impl_ != nullptr ? impl_->empty : empty;
    }

    std::size_t ThreadStackCapture::module_count() const noexcept
    {
        return 0;
    }

    const CapturedModule* ThreadStackCapture::find_module(std::uint64_t) const noexcept
    {
        return nullptr;
    }

    bool write_process_minidump(const std::filesystem::path&, std::uint64_t& bytes) noexcept
    {
        bytes = 0;
        return false;
    }

    Symbolizer::~Symbolizer() = default;

    bool Symbolizer::init(const std::filesystem::path&)
    {
        return false;
    }

    bool Symbolizer::ready() const noexcept
    {
        return false;
    }

    void Symbolizer::refresh_modules() noexcept {}

    bool Symbolizer::symbolize(std::uint64_t, char* name, std::size_t name_cap, std::uint64_t& displacement, char* file, std::size_t file_cap,
        std::uint32_t& line) noexcept
    {
        if (name_cap > 0)
        {
            name[0] = '\0';
        }
        if (file_cap > 0)
        {
            file[0] = '\0';
        }
        displacement = 0;
        line = 0;
        return false;
    }
} // namespace kaarne::Platform
