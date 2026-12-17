// SPDX-License-Identifier: AGPL-3.0-or-later
// Platform::LocalPipe, Windows backend: named pipes (see LocalPipe.hpp for the contract).

#include "kaarne/Platform/LocalPipe.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <sddl.h>

#include <fcntl.h>
#include <io.h>

#include <atomic>
#include <cstdio>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace kaarne::Platform
{
    namespace
    {
        constexpr DWORD kPipeBufferBytes = 64 * 1024;

        [[nodiscard]] std::wstring widen(std::string_view text)
        {
            if (text.empty())
            {
                return {};
            }
            const int needed = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
            std::wstring wide(static_cast<std::size_t>(needed > 0 ? needed : 0), L'\0');
            if (needed > 0)
            {
                MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), wide.data(), needed);
            }
            return wide;
        }

        [[nodiscard]] LocalPipeError make_error(DWORD code, std::string what)
        {
            LocalPipeError error;
            error.os_error = static_cast<long long>(code);
            error.message = std::move(what) + " (error " + std::to_string(code) + ")";
            return error;
        }

        [[nodiscard]] bool is_closed_error(DWORD code)
        {
            return code == ERROR_BROKEN_PIPE || code == ERROR_NO_DATA || code == ERROR_PIPE_NOT_CONNECTED
                || code == ERROR_OPERATION_ABORTED || code == ERROR_INVALID_HANDLE;
        }

        // A protected DACL with one ACE: GENERIC_ALL for this process's user SID. Owned by LocalFree.
        [[nodiscard]] std::expected<PSECURITY_DESCRIPTOR, LocalPipeError> same_user_security_descriptor()
        {
            HANDLE token = nullptr;
            if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token))
            {
                return std::unexpected(make_error(GetLastError(), "OpenProcessToken failed"));
            }
            DWORD needed = 0;
            GetTokenInformation(token, TokenUser, nullptr, 0, &needed);
            std::vector<unsigned char> buffer(needed > 0 ? needed : 1);
            if (!GetTokenInformation(token, TokenUser, buffer.data(), needed, &needed))
            {
                const DWORD code = GetLastError();
                CloseHandle(token);
                return std::unexpected(make_error(code, "GetTokenInformation(TokenUser) failed"));
            }
            CloseHandle(token);
            const auto* user = reinterpret_cast<const TOKEN_USER*>(buffer.data());
            LPWSTR sid_text = nullptr;
            if (!ConvertSidToStringSidW(user->User.Sid, &sid_text))
            {
                return std::unexpected(make_error(GetLastError(), "ConvertSidToStringSidW failed"));
            }
            const std::wstring sddl = std::wstring(L"D:P(A;;GA;;;") + sid_text + L")";
            LocalFree(sid_text);
            PSECURITY_DESCRIPTOR descriptor = nullptr;
            if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &descriptor, nullptr))
            {
                return std::unexpected(make_error(GetLastError(), "ConvertStringSecurityDescriptorToSecurityDescriptorW failed"));
            }
            return descriptor;
        }
    } // namespace

    std::string local_pipe_endpoint(const std::filesystem::path& /*socket_dir*/, std::string_view name)
    {
        return std::string("\\\\.\\pipe\\") + std::string(name);
    }

    // ---- stream ----------------------------------------------------------------------------------------------

    struct LocalPipeStream::Impl
    {
        HANDLE pipe = INVALID_HANDLE_VALUE;
        HANDLE read_event = nullptr;
        HANDLE write_event = nullptr;
        std::atomic<bool> cancelled{false};

        ~Impl()
        {
            if (pipe != INVALID_HANDLE_VALUE)
            {
                CancelIoEx(pipe, nullptr);
                CloseHandle(pipe);
            }
            if (read_event != nullptr)
            {
                CloseHandle(read_event);
            }
            if (write_event != nullptr)
            {
                CloseHandle(write_event);
            }
        }
    };

    namespace
    {
        [[nodiscard]] std::unique_ptr<LocalPipeStream> wrap_stream(HANDLE pipe)
        {
            auto impl = std::make_unique<LocalPipeStream::Impl>();
            impl->pipe = pipe;
            impl->read_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            impl->write_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            return std::make_unique<LocalPipeStream>(std::move(impl));
        }
    } // namespace

    LocalPipeStream::LocalPipeStream(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
    LocalPipeStream::~LocalPipeStream() = default;

    LocalPipeStream::ReadResult LocalPipeStream::read_some(char* buffer, std::size_t capacity, std::chrono::milliseconds timeout)
    {
        ReadResult result;
        if (impl_->cancelled.load())
        {
            return result; // closed
        }
        OVERLAPPED overlapped{};
        overlapped.hEvent = impl_->read_event;
        ResetEvent(impl_->read_event);
        const DWORD want = static_cast<DWORD>(capacity > 0x7FFFFFFF ? 0x7FFFFFFF : capacity);
        DWORD got = 0;
        if (ReadFile(impl_->pipe, buffer, want, &got, &overlapped))
        {
            // Completed synchronously; the overlapped result is authoritative.
            if (!GetOverlappedResult(impl_->pipe, &overlapped, &got, FALSE))
            {
                const DWORD code = GetLastError();
                result.status = is_closed_error(code) ? ReadStatus::closed : ReadStatus::error;
                result.os_error = code;
                return result;
            }
            result.status = got > 0 ? ReadStatus::data : ReadStatus::timeout;
            result.bytes = got;
            return result;
        }
        DWORD code = GetLastError();
        if (code != ERROR_IO_PENDING)
        {
            result.status = is_closed_error(code) ? ReadStatus::closed : ReadStatus::error;
            result.os_error = code;
            return result;
        }
        const DWORD waited = WaitForSingleObject(impl_->read_event, static_cast<DWORD>(timeout.count()));
        if (waited == WAIT_TIMEOUT)
        {
            CancelIoEx(impl_->pipe, &overlapped);
        }
        // Wait for the I/O to settle either way: a read that completed just before the cancel keeps its bytes.
        if (GetOverlappedResult(impl_->pipe, &overlapped, &got, TRUE))
        {
            result.status = got > 0 ? ReadStatus::data : ReadStatus::timeout;
            result.bytes = got;
            return result;
        }
        code = GetLastError();
        if (code == ERROR_OPERATION_ABORTED && waited == WAIT_TIMEOUT && !impl_->cancelled.load())
        {
            result.status = ReadStatus::timeout;
            return result;
        }
        result.status = is_closed_error(code) ? ReadStatus::closed : ReadStatus::error;
        result.os_error = code;
        return result;
    }

    std::expected<void, LocalPipeError> LocalPipeStream::write_all(std::string_view bytes, std::chrono::milliseconds timeout)
    {
        const ULONGLONG deadline = GetTickCount64() + static_cast<ULONGLONG>(timeout.count());
        while (!bytes.empty())
        {
            if (impl_->cancelled.load())
            {
                LocalPipeError error = make_error(ERROR_OPERATION_ABORTED, "local pipe cancelled");
                error.closed = true;
                return std::unexpected(error);
            }
            OVERLAPPED overlapped{};
            overlapped.hEvent = impl_->write_event;
            ResetEvent(impl_->write_event);
            const DWORD chunk = static_cast<DWORD>(bytes.size() > (1u << 20) ? (1u << 20) : bytes.size());
            DWORD written = 0;
            if (!WriteFile(impl_->pipe, bytes.data(), chunk, &written, &overlapped))
            {
                const DWORD code = GetLastError();
                if (code != ERROR_IO_PENDING)
                {
                    LocalPipeError error = make_error(code, "WriteFile failed");
                    error.closed = is_closed_error(code);
                    return std::unexpected(error);
                }
                const ULONGLONG now = GetTickCount64();
                const DWORD remaining = now >= deadline ? 0 : static_cast<DWORD>(deadline - now);
                const DWORD waited = WaitForSingleObject(impl_->write_event, remaining);
                if (waited == WAIT_TIMEOUT)
                {
                    CancelIoEx(impl_->pipe, &overlapped);
                }
                if (!GetOverlappedResult(impl_->pipe, &overlapped, &written, TRUE))
                {
                    const DWORD failed = GetLastError();
                    LocalPipeError error = make_error(failed, waited == WAIT_TIMEOUT ? "write deadline passed" : "WriteFile failed");
                    error.timed_out = waited == WAIT_TIMEOUT;
                    error.closed = !error.timed_out && is_closed_error(failed);
                    return std::unexpected(error);
                }
            }
            else if (!GetOverlappedResult(impl_->pipe, &overlapped, &written, FALSE))
            {
                const DWORD code = GetLastError();
                LocalPipeError error = make_error(code, "WriteFile failed");
                error.closed = is_closed_error(code);
                return std::unexpected(error);
            }
            bytes.remove_prefix(written);
        }
        return {};
    }

    void LocalPipeStream::cancel()
    {
        impl_->cancelled.store(true);
        CancelIoEx(impl_->pipe, nullptr);
    }

    // ---- listener --------------------------------------------------------------------------------------------

    struct LocalPipeListener::Impl
    {
        std::string endpoint;
        std::wstring wide_name;
        PSECURITY_DESCRIPTOR descriptor = nullptr;
        SECURITY_ATTRIBUTES attributes{};
        HANDLE listening = INVALID_HANDLE_VALUE; // the instance waiting for the next client
        HANDLE connect_event = nullptr;
        OVERLAPPED connect_overlapped{};
        bool connect_pending = false;  // ConnectNamedPipe is in flight on `listening`
        bool connected_early = false;  // a client connected between CreateNamedPipeW and ConnectNamedPipe
        std::atomic<bool> cancelled{false};
        std::mutex mutex; // accept() vs cancel()

        ~Impl()
        {
            if (listening != INVALID_HANDLE_VALUE)
            {
                CancelIoEx(listening, nullptr);
                if (connect_pending)
                {
                    DWORD ignored = 0;
                    GetOverlappedResult(listening, &connect_overlapped, &ignored, TRUE);
                }
                CloseHandle(listening);
            }
            if (connect_event != nullptr)
            {
                CloseHandle(connect_event);
            }
            if (descriptor != nullptr)
            {
                LocalFree(descriptor);
            }
        }

        [[nodiscard]] std::expected<void, LocalPipeError> create_instance(bool first)
        {
            DWORD open_mode = PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED;
            if (first)
            {
                open_mode |= FILE_FLAG_FIRST_PIPE_INSTANCE;
            }
            const HANDLE pipe = CreateNamedPipeW(wide_name.c_str(), open_mode,
                PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, PIPE_UNLIMITED_INSTANCES,
                kPipeBufferBytes, kPipeBufferBytes, 0, &attributes);
            if (pipe == INVALID_HANDLE_VALUE)
            {
                const DWORD code = GetLastError();
                LocalPipeError error = make_error(code, "CreateNamedPipeW failed for " + endpoint);
                // FIRST_PIPE_INSTANCE on an existing name fails with ACCESS_DENIED; a name whose instances are
                // all busy fails with PIPE_BUSY. Either way somebody else serves it.
                error.name_in_use = first && (code == ERROR_ACCESS_DENIED || code == ERROR_PIPE_BUSY);
                return std::unexpected(error);
            }
            listening = pipe;
            connect_overlapped = OVERLAPPED{};
            connect_overlapped.hEvent = connect_event;
            ResetEvent(connect_event);
            connected_early = false;
            connect_pending = false;
            if (ConnectNamedPipe(pipe, &connect_overlapped))
            {
                connected_early = true; // overlapped ConnectNamedPipe should not return TRUE, but treat it as connected
            }
            else
            {
                const DWORD code = GetLastError();
                if (code == ERROR_IO_PENDING)
                {
                    connect_pending = true;
                }
                else if (code == ERROR_PIPE_CONNECTED)
                {
                    connected_early = true;
                }
                else
                {
                    CloseHandle(pipe);
                    listening = INVALID_HANDLE_VALUE;
                    return std::unexpected(make_error(code, "ConnectNamedPipe failed for " + endpoint));
                }
            }
            return {};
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
        impl->wide_name = widen(endpoint);
        auto descriptor = same_user_security_descriptor();
        if (!descriptor)
        {
            return std::unexpected(descriptor.error());
        }
        impl->descriptor = *descriptor;
        impl->attributes.nLength = sizeof(SECURITY_ATTRIBUTES);
        impl->attributes.lpSecurityDescriptor = impl->descriptor;
        impl->attributes.bInheritHandle = FALSE;
        impl->connect_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (impl->connect_event == nullptr)
        {
            return std::unexpected(make_error(GetLastError(), "CreateEventW failed"));
        }
        if (auto created = impl->create_instance(true); !created)
        {
            return std::unexpected(created.error());
        }
        return std::make_unique<LocalPipeListener>(std::move(impl));
    }

    std::expected<std::unique_ptr<LocalPipeStream>, LocalPipeError> LocalPipeListener::accept(std::chrono::milliseconds timeout)
    {
        std::unique_lock<std::mutex> lock(impl_->mutex);
        if (impl_->cancelled.load())
        {
            return std::unique_ptr<LocalPipeStream>{};
        }
        if (impl_->listening == INVALID_HANDLE_VALUE)
        {
            // A previous re-creation failed: try again now.
            if (auto created = impl_->create_instance(false); !created)
            {
                return std::unexpected(created.error());
            }
        }
        if (!impl_->connected_early)
        {
            const HANDLE event = impl_->connect_event;
            lock.unlock();
            const DWORD waited = WaitForSingleObject(event, static_cast<DWORD>(timeout.count()));
            lock.lock();
            if (impl_->cancelled.load())
            {
                return std::unique_ptr<LocalPipeStream>{};
            }
            if (waited == WAIT_TIMEOUT)
            {
                return std::unique_ptr<LocalPipeStream>{};
            }
            DWORD ignored = 0;
            const BOOL ok = GetOverlappedResult(impl_->listening, &impl_->connect_overlapped, &ignored, FALSE);
            impl_->connect_pending = false;
            if (!ok && GetLastError() != ERROR_PIPE_CONNECTED)
            {
                // The client vanished before we saw it (or the wait was cancelled): recycle the instance.
                const DWORD code = GetLastError();
                CloseHandle(impl_->listening);
                impl_->listening = INVALID_HANDLE_VALUE;
                if (code == ERROR_OPERATION_ABORTED)
                {
                    return std::unique_ptr<LocalPipeStream>{};
                }
                return std::unique_ptr<LocalPipeStream>{};
            }
        }
        // Hand out the connected instance, but only after the next listening instance exists, so the name is
        // never without a server (and so never free for somebody else to take).
        const HANDLE connected = impl_->listening;
        impl_->listening = INVALID_HANDLE_VALUE;
        impl_->connect_pending = false;
        impl_->connected_early = false;
        auto next = impl_->create_instance(false);
        auto stream = wrap_stream(connected);
        if (!next)
        {
            // The connected client is still served; the next accept() retries the re-creation.
            impl_->listening = INVALID_HANDLE_VALUE;
        }
        return stream;
    }

    void LocalPipeListener::cancel()
    {
        impl_->cancelled.store(true);
        SetEvent(impl_->connect_event); // wakes an accept() waiting outside the lock
    }

    // ---- client ----------------------------------------------------------------------------------------------

    std::expected<std::unique_ptr<LocalPipeStream>, LocalPipeError> connect_local_pipe(const std::string& endpoint, std::chrono::milliseconds timeout)
    {
        const std::wstring name = widen(endpoint);
        const ULONGLONG deadline = GetTickCount64() + static_cast<ULONGLONG>(timeout.count());
        DWORD last_error = 0;
        for (;;)
        {
            const HANDLE pipe = CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr);
            if (pipe != INVALID_HANDLE_VALUE)
            {
                return wrap_stream(pipe);
            }
            last_error = GetLastError();
            if (last_error != ERROR_PIPE_BUSY && last_error != ERROR_FILE_NOT_FOUND)
            {
                return std::unexpected(make_error(last_error, "CreateFileW failed for " + endpoint));
            }
            const ULONGLONG now = GetTickCount64();
            if (now >= deadline)
            {
                break;
            }
            const DWORD remaining = static_cast<DWORD>(deadline - now);
            if (last_error == ERROR_PIPE_BUSY)
            {
                WaitNamedPipeW(name.c_str(), remaining < 100 ? remaining : 100);
            }
            else
            {
                Sleep(remaining < 20 ? remaining : 20);
            }
        }
        LocalPipeError error = make_error(last_error, "no server on " + endpoint);
        error.not_found = true;
        return std::unexpected(error);
    }

    void detach_standard_streams()
    {
        std::fflush(stdout);
        std::fflush(stderr);
        const int null_fd = _open("NUL", _O_RDWR | _O_BINARY);
        if (null_fd >= 0)
        {
            // _dup2 closes the descriptor's previous OS handle (the launcher's pipe end) and gives the slot NUL.
            _dup2(null_fd, 0);
            _dup2(null_fd, 1);
            _dup2(null_fd, 2);
            if (null_fd > 2)
            {
                _close(null_fd);
            }
        }
        SetStdHandle(STD_INPUT_HANDLE, reinterpret_cast<HANDLE>(_get_osfhandle(0)));
        SetStdHandle(STD_OUTPUT_HANDLE, reinterpret_cast<HANDLE>(_get_osfhandle(1)));
        SetStdHandle(STD_ERROR_HANDLE, reinterpret_cast<HANDLE>(_get_osfhandle(2)));
    }
} // namespace kaarne::Platform
