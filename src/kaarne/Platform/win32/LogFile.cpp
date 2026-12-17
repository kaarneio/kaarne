// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Platform/LogFile.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include <algorithm>
#include <utility>

namespace kaarne::Platform
{
    std::FILE* fopen_append(const std::filesystem::path::value_type* path) noexcept
    {
        return _wfopen(path, L"a");
    }

    namespace
    {
        [[nodiscard]] HANDLE as_handle(std::intptr_t h) noexcept
        {
            return reinterpret_cast<HANDLE>(h);
        }
        [[nodiscard]] std::intptr_t from_handle(HANDLE h) noexcept
        {
            return reinterpret_cast<std::intptr_t>(h);
        }
        constexpr DWORD kShareAll = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;

        [[nodiscard]] FileIdentity identity_of(const BY_HANDLE_FILE_INFORMATION& info) noexcept
        {
            return FileIdentity{info.dwVolumeSerialNumber, (static_cast<std::uint64_t>(info.nFileIndexHigh) << 32) | info.nFileIndexLow};
        }
    } // namespace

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
        DWORD access = 0;
        DWORD share = kShareAll;
        DWORD disposition = OPEN_ALWAYS;
        DWORD flags = FILE_ATTRIBUTE_NORMAL;
        switch (mode)
        {
        case Mode::append:
            access = FILE_APPEND_DATA;
            break;
        case Mode::read:
            access = GENERIC_READ;
            disposition = OPEN_EXISTING;
            flags = FILE_FLAG_SEQUENTIAL_SCAN;
            break;
        case Mode::lock_shared:
            access = GENERIC_READ;
            break;
        case Mode::lock_exclusive:
            access = GENERIC_READ | GENERIC_WRITE;
            share = 0; // refused (sharing violation) while any other handle is open on it
            break;
        }
        LogFile f;
        const HANDLE h = CreateFileW(path.c_str(), access, share, nullptr, disposition, flags, nullptr);
        if (h == INVALID_HANDLE_VALUE)
        {
            error = static_cast<int>(GetLastError());
            return f;
        }
        error = 0;
        f.handle_ = from_handle(h);
        return f;
    }

    bool LogFile::valid() const noexcept
    {
        return as_handle(handle_) != INVALID_HANDLE_VALUE;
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
        DWORD written = 0;
        const DWORD n = static_cast<DWORD>((std::min)(size, static_cast<std::size_t>(MAXDWORD)));
        return WriteFile(as_handle(handle_), data, n, &written, nullptr) != 0 && written == size;
    }

    long long LogFile::read(char* data, std::size_t size) const noexcept
    {
        DWORD got = 0;
        const DWORD n = static_cast<DWORD>((std::min)(size, static_cast<std::size_t>(MAXDWORD)));
        if (!valid() || ReadFile(as_handle(handle_), data, n, &got, nullptr) == 0)
        {
            return -1;
        }
        return static_cast<long long>(got);
    }

    std::optional<std::uint64_t> LogFile::size() const noexcept
    {
        LARGE_INTEGER s{};
        if (!valid() || GetFileSizeEx(as_handle(handle_), &s) == 0)
        {
            return std::nullopt;
        }
        return static_cast<std::uint64_t>(s.QuadPart);
    }

    std::optional<FileIdentity> LogFile::identity() const noexcept
    {
        BY_HANDLE_FILE_INFORMATION info{};
        if (!valid() || GetFileInformationByHandle(as_handle(handle_), &info) == 0)
        {
            return std::nullopt;
        }
        return identity_of(info);
    }

    void LogFile::close() noexcept
    {
        if (valid())
        {
            CloseHandle(as_handle(handle_));
            handle_ = -1;
        }
    }

    std::optional<FileIdentity> file_identity(const std::filesystem::path& path) noexcept
    {
        const HANDLE h = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES, kShareAll, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
        if (h == INVALID_HANDLE_VALUE)
        {
            return std::nullopt;
        }
        BY_HANDLE_FILE_INFORMATION info{};
        const bool ok = GetFileInformationByHandle(h, &info) != 0;
        CloseHandle(h);
        if (!ok)
        {
            return std::nullopt;
        }
        return identity_of(info);
    }

    bool rename_no_replace(const std::filesystem::path& from, const std::filesystem::path& to, bool& exists) noexcept
    {
        exists = false;
        if (MoveFileExW(from.c_str(), to.c_str(), 0) != 0)
        {
            return true;
        }
        const DWORD err = GetLastError();
        exists = err == ERROR_ALREADY_EXISTS || err == ERROR_FILE_EXISTS;
        return false;
    }

    void rename_no_copy(const std::filesystem::path& from, const std::filesystem::path& to, std::error_code& ec) noexcept
    {
        ec.clear();
        if (MoveFileExW(from.c_str(), to.c_str(), 0) == 0)
        {
            ec.assign(static_cast<int>(GetLastError()), std::system_category());
        }
    }

    bool is_lock_busy_error(int error) noexcept
    {
        return error == ERROR_SHARING_VIOLATION || error == ERROR_LOCK_VIOLATION;
    }

    std::uint32_t current_process_id() noexcept
    {
        return static_cast<std::uint32_t>(GetCurrentProcessId());
    }
} // namespace kaarne::Platform
