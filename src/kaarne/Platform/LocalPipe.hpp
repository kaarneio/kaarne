// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// Platform::LocalPipe -- a same-user, same-machine byte stream between two processes.
// The agent host serves one; the daemon connects to it.
//
//   Windows: a named pipe `\\.\pipe\<name>`. The FIRST instance is created with FILE_FLAG_FIRST_PIPE_INSTANCE,
//            so a name somebody else already holds fails loudly (name_in_use) instead of silently sharing it;
//            every instance carries a protected DACL with exactly one ACE (GENERIC_ALL for this process's user
//            SID), PIPE_REJECT_REMOTE_CLIENTS, byte mode, overlapped I/O. A listening instance always exists
//            while the listener lives (the next one is created before a connected one is handed out), so the
//            name never disappears and cannot be squatted mid-life. The client connects with
//            SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION (the server can never impersonate it).
//   POSIX:   an AF_UNIX stream socket at the endpoint path, created 0600 (umask 0177 around bind); bind fails
//            on an existing path (name_in_use); every accepted peer must have this process's euid
//            (SO_PEERCRED), others are dropped. The caller keeps the directory 0700.
//
// The endpoint string is opaque to callers above Platform: local_pipe_endpoint() builds one from a name.
// No OS type crosses this header (Platform/README.md).

#include <chrono>
#include <cstddef>
#include <expected>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>

namespace kaarne::Platform
{
    struct LocalPipeError
    {
        long long os_error = 0;
        bool name_in_use = false; // listen: the endpoint is already served by somebody
        bool not_found = false;   // connect: nothing is listening there (within the timeout)
        bool timed_out = false;   // write_all: the deadline passed (the stream is no longer usable)
        bool closed = false;      // the peer is gone / the stream was cancelled
        std::string message;
    };

    // The endpoint for `name`: Windows `\\.\pipe\<name>` (socket_dir unused); POSIX `<socket_dir>/<name>.sock`.
    [[nodiscard]] std::string local_pipe_endpoint(const std::filesystem::path& socket_dir, std::string_view name);

    // One connected end. read_some / write_all may run concurrently on two threads (one reader, one writer);
    // cancel() may be called from any thread at any time and makes every pending and later call return closed.
    class LocalPipeStream
    {
    public:
        enum class ReadStatus
        {
            data,    // `bytes` > 0
            timeout, // nothing arrived within the timeout
            closed,  // peer closed / broken / cancelled
            error,
        };
        struct ReadResult
        {
            ReadStatus status = ReadStatus::closed;
            std::size_t bytes = 0;
            long long os_error = 0;
        };

        ~LocalPipeStream();
        LocalPipeStream(const LocalPipeStream&) = delete;
        LocalPipeStream& operator=(const LocalPipeStream&) = delete;

        [[nodiscard]] ReadResult read_some(char* buffer, std::size_t capacity, std::chrono::milliseconds timeout);
        // Writes every byte or fails. A timeout may leave a partial write behind: the caller must drop the stream.
        [[nodiscard]] std::expected<void, LocalPipeError> write_all(std::string_view bytes, std::chrono::milliseconds timeout);
        void cancel();

        struct Impl;
        explicit LocalPipeStream(std::unique_ptr<Impl> impl);

    private:
        std::unique_ptr<Impl> impl_;
    };

    class LocalPipeListener
    {
    public:
        // Starts serving `endpoint`. name_in_use when it is already taken (nothing is created then).
        [[nodiscard]] static std::expected<std::unique_ptr<LocalPipeListener>, LocalPipeError> listen(const std::string& endpoint);

        ~LocalPipeListener();
        LocalPipeListener(const LocalPipeListener&) = delete;
        LocalPipeListener& operator=(const LocalPipeListener&) = delete;

        // The next connected client, nullptr when none arrived within `timeout` (or after cancel()).
        [[nodiscard]] std::expected<std::unique_ptr<LocalPipeStream>, LocalPipeError> accept(std::chrono::milliseconds timeout);
        // Makes a pending and every later accept() return nullptr promptly. Thread-safe.
        void cancel();
        [[nodiscard]] const std::string& endpoint() const;

        struct Impl;
        explicit LocalPipeListener(std::unique_ptr<Impl> impl);

    private:
        std::unique_ptr<Impl> impl_;
    };

    // Connects to `endpoint`, retrying while it is busy or not (yet) there, up to `timeout`.
    [[nodiscard]] std::expected<std::unique_ptr<LocalPipeStream>, LocalPipeError> connect_local_pipe(
        const std::string& endpoint, std::chrono::milliseconds timeout);

    // Points this process's stdin/stdout/stderr at the null device and closes what they were (the pipes a
    // launcher handed over), so a launcher that dies later can never reach this process through them, and
    // a launcher that reads until EOF sees EOF now. Flushes the C stdio buffers first.
    void detach_standard_streams();
} // namespace kaarne::Platform
