// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// Platform::LogFile -- the file primitives of the server.log writer
// (AsyncLog.cpp and
// LogPath.cpp). OS-agnostic signatures, one backend per OS
// (win32/LogFile.cpp, posix/LogFile.cpp).

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <optional>
#include <system_error>

namespace kaarne::Platform
{
    // fopen(path, "a") on a native path string (a non-ASCII profile on Windows
    // needs the wide call). nullptr on failure. No allocation: a crash handler uses it.
    [[nodiscard]] std::FILE* fopen_append(const std::filesystem::path::value_type* path) noexcept;

    // (volume, file index) on Windows, (st_dev, st_ino) on POSIX: whether two
    // handles/paths name the same file.
    struct FileIdentity
    {
        std::uint64_t a = 0;
        std::uint64_t b = 0;
        bool operator==(const FileIdentity&) const = default;
    };

    class LogFile
    {
    public:
        enum class Mode
        {
            // Append-only (Windows: FILE_APPEND_DATA without FILE_WRITE_DATA;
            // POSIX: O_APPEND), created if missing: every write lands at the
            // current end of file atomically with respect to every other
            // append-only writer, any thread, any process.
            // Shared read/write/DELETE, so readers, sibling processes, a
            // rotation rename and a directory removal coexist with it.
            append,
            // Read-only, sequential, shared read/write/delete.
            read,
            // The presence lock, created if missing. Shared: held by every
            // writer (others may hold it too). Exclusive: refused while ANY
            // other handle/lock on it exists, in any process.
            lock_shared,
            lock_exclusive,
        };

        LogFile() = default;
        LogFile(const LogFile&) = delete;
        LogFile& operator=(const LogFile&) = delete;
        LogFile(LogFile&& other) noexcept;
        LogFile& operator=(LogFile&& other) noexcept;
        ~LogFile();

        // `error` = the OS error code (0 on success).
        [[nodiscard]] static LogFile open(const std::filesystem::path& path, Mode mode, int& error) noexcept;

        [[nodiscard]] bool valid() const noexcept;
        // ONE system call for the whole buffer (never a retry of a short
        // remainder, which would land after another writer's line).
        [[nodiscard]] bool write(const char* data, std::size_t size) const noexcept;
        // Bytes read, 0 at end of file, -1 on error.
        [[nodiscard]] long long read(char* data, std::size_t size) const noexcept;
        [[nodiscard]] std::optional<std::uint64_t> size() const noexcept;
        [[nodiscard]] std::optional<FileIdentity> identity() const noexcept;
        void close() noexcept;

    private:
        std::intptr_t handle_ = -1; // HANDLE (INVALID_HANDLE_VALUE == -1) or fd
    };

    // The identity of the file `path` names now; nullopt when it does not exist.
    [[nodiscard]] std::optional<FileIdentity> file_identity(const std::filesystem::path& path) noexcept;

    // Renames `from` to `to`, never replacing an existing `to` (`exists` = it did).
    [[nodiscard]] bool rename_no_replace(const std::filesystem::path& from, const std::filesystem::path& to, bool& exists) noexcept;

    // One atomic rename of a file or a directory, or an error. Never a copy: MSVC's std::filesystem::rename copies a file
    // across volumes and deletes the original, which is not atomic and, for a database, not safe. Another volume is
    // std::errc::cross_device_link. On Windows an existing `to` is an error; on POSIX rename() replaces a file or an empty
    // directory, so a caller that cares checks first.
    void rename_no_copy(const std::filesystem::path& from, const std::filesystem::path& to, std::error_code& ec) noexcept;

    // The error LogFile::open reports when a lock mode is refused because
    // another holder is in the way (Windows sharing violation, POSIX EWOULDBLOCK).
    [[nodiscard]] bool is_lock_busy_error(int error) noexcept;

    [[nodiscard]] std::uint32_t current_process_id() noexcept;

    // server.log's newline: CR LF on Windows (what the CRT text-mode stream
    // the writer replaced produced), LF elsewhere.
#ifdef _WIN32
    inline constexpr bool kLogLinesUseCrlf = true;
#else
    inline constexpr bool kLogLinesUseCrlf = false;
#endif
} // namespace kaarne::Platform
