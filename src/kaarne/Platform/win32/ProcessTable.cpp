// SPDX-License-Identifier: AGPL-3.0-or-later
// Platform::ProcessTable -- Windows backend. The Win32 sequences below are the ones the six
// identity/kill copies used (AgentSessionStore.cpp, BuildJobStore.cpp, BuildJobRegistry.cpp, Worktree.cpp,
// DaemonControl.cpp, ToolsBuild.cpp), moved here with the same calls, access masks and error handling, so the
// callers behave exactly as before. The start token is the creation FILETIME as one u64, the value
// session_process.start_time has always held on Windows (opaque to callers).

#include "kaarne/Platform/ProcessTable.hpp"

#include "kaarne/Utf8Path.hpp"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <Windows.h>
#include <TlHelp32.h>

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace kaarne::Platform
{
    namespace
    {
        constexpr std::size_t kMaxCommandLineChars = 2048;
        constexpr DWORD kMaxImagePathLength = 32768;

        // A pid Windows can name: anything above the DWORD range would TRUNCATE to some other pid when cast
        // (Worktree.cpp's is_local_pid_alive guarded this before ProcessTable; now every entry point does).
        [[nodiscard]] bool valid_pid(long long pid)
        {
            return pid > 0 && pid <= static_cast<long long>(MAXDWORD);
        }

        [[nodiscard]] unsigned long long filetime_value(const FILETIME& ft)
        {
            return (static_cast<unsigned long long>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
        }

        [[nodiscard]] std::optional<unsigned long long> creation_time(HANDLE handle)
        {
            FILETIME creation{}, exit_time{}, kernel{}, user{};
            if (!GetProcessTimes(handle, &creation, &exit_time, &kernel, &user))
            {
                return std::nullopt;
            }
            return filetime_value(creation);
        }

        [[nodiscard]] bool handle_still_active(HANDLE handle)
        {
            DWORD exit_code = 0;
            return GetExitCodeProcess(handle, &exit_code) && exit_code == STILL_ACTIVE;
        }

        [[nodiscard]] std::string narrow(const std::wstring& wide)
        {
            return kaarne::utf8_string(std::filesystem::path(wide));
        }

        [[nodiscard]] std::wstring query_image_path(HANDLE handle)
        {
            std::vector<wchar_t> buffer(kMaxImagePathLength);
            DWORD length = kMaxImagePathLength;
            if (QueryFullProcessImageNameW(handle, 0, buffer.data(), &length))
            {
                return std::wstring(buffer.data(), length);
            }
            return {};
        }

        // Best-effort command line via NtQueryInformationProcess(ProcessCommandLineInformation = 60), which
        // needs only PROCESS_QUERY_LIMITED_INFORMATION (the same call ProcessSupervisor.cpp's tracker uses).
        [[nodiscard]] std::string query_command_line(HANDLE handle)
        {
            using NtQueryInformationProcessFn = LONG(NTAPI*)(HANDLE, ULONG, PVOID, ULONG, PULONG);
            static const auto nt_query = []() -> NtQueryInformationProcessFn {
                HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
                if (ntdll == nullptr)
                {
                    return nullptr;
                }
                return reinterpret_cast<NtQueryInformationProcessFn>(reinterpret_cast<void*>(GetProcAddress(ntdll, "NtQueryInformationProcess")));
            }();
            if (nt_query == nullptr)
            {
                return {};
            }
            struct UnicodeStringView
            {
                USHORT Length;
                USHORT MaximumLength;
                PWSTR Buffer;
            };
            constexpr ULONG kProcessCommandLineInformation = 60;
            std::vector<unsigned char> buffer(4096);
            ULONG needed = 0;
            LONG status = nt_query(handle, kProcessCommandLineInformation, buffer.data(), static_cast<ULONG>(buffer.size()), &needed);
            if (status < 0 && needed > buffer.size() && needed < (1u << 20))
            {
                buffer.resize(needed);
                status = nt_query(handle, kProcessCommandLineInformation, buffer.data(), static_cast<ULONG>(buffer.size()), &needed);
            }
            if (status < 0)
            {
                return {};
            }
            const auto* view = reinterpret_cast<const UnicodeStringView*>(buffer.data());
            if (view->Buffer == nullptr || view->Length == 0)
            {
                return {};
            }
            std::wstring wide(view->Buffer, view->Length / sizeof(wchar_t));
            if (wide.size() > kMaxCommandLineChars)
            {
                wide.resize(kMaxCommandLineChars);
            }
            return narrow(wide);
        }

        struct ToolhelpEntry
        {
            DWORD parent_pid = 0;
            std::wstring exe;
        };

        // One Toolhelp snapshot; `ok` false when it could not be taken or walked.
        struct ToolhelpTable
        {
            bool ok = false;
            std::vector<std::pair<DWORD, ToolhelpEntry>> rows;
        };

        [[nodiscard]] ToolhelpTable toolhelp_table()
        {
            ToolhelpTable table;
            HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
            if (snapshot == INVALID_HANDLE_VALUE)
            {
                return table;
            }
            PROCESSENTRY32W entry{};
            entry.dwSize = sizeof(entry);
            if (Process32FirstW(snapshot, &entry))
            {
                do
                {
                    table.rows.emplace_back(entry.th32ProcessID, ToolhelpEntry{entry.th32ParentProcessID, entry.szExeFile});
                } while (Process32NextW(snapshot, &entry));
                table.ok = true;
            }
            CloseHandle(snapshot);
            return table;
        }

        [[nodiscard]] std::optional<long long> toolhelp_parent(DWORD pid)
        {
            for (const auto& [row_pid, row] : toolhelp_table().rows)
            {
                if (row_pid == pid)
                {
                    return static_cast<long long>(row.parent_pid);
                }
            }
            return std::nullopt;
        }

        // Fills token/image/command line from an open handle; false when the times cannot be read.
        [[nodiscard]] bool fill_from_handle(HANDLE handle, ProcessInfo& out, bool want_command_line)
        {
            const auto created = creation_time(handle);
            if (!created)
            {
                return false;
            }
            out.start_token = *created;
            if (const auto image = query_image_path(handle); !image.empty())
            {
                out.image = narrow(image);
            }
            if (want_command_line)
            {
                out.command_line = query_command_line(handle);
            }
            return true;
        }
    } // namespace

    long long current_pid()
    {
        return static_cast<long long>(GetCurrentProcessId());
    }

    unsigned long long current_start_token()
    {
        return creation_time(GetCurrentProcess()).value_or(0);
    }

    std::optional<long long> current_parent_pid()
    {
        return toolhelp_parent(GetCurrentProcessId());
    }

    JobMembership query_job_membership(long long pid)
    {
        JobMembership out;
        const bool self = pid <= 0 || pid == static_cast<long long>(GetCurrentProcessId());
        HANDLE handle = nullptr;
        bool owned = false;
        if (self)
        {
            handle = GetCurrentProcess();
        }
        else
        {
            if (!valid_pid(pid))
            {
                return out;
            }
            handle = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(pid));
            owned = true;
            if (handle == nullptr)
            {
                return out;
            }
        }
        BOOL in_job = FALSE;
        if (IsProcessInJob(handle, nullptr, &in_job))
        {
            out.queried = true;
            out.in_job = in_job != FALSE;
            if (self && out.in_job)
            {
                JOBOBJECT_EXTENDED_LIMIT_INFORMATION info{};
                if (QueryInformationJobObject(nullptr, JobObjectExtendedLimitInformation, &info, sizeof(info), nullptr))
                {
                    out.limit_flags = static_cast<unsigned long long>(info.BasicLimitInformation.LimitFlags);
                }
            }
        }
        if (owned)
        {
            CloseHandle(handle);
        }
        return out;
    }

    std::optional<unsigned long long> start_token(long long pid)
    {
        if (!valid_pid(pid))
        {
            return std::nullopt;
        }
        HANDLE handle = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(pid));
        if (handle == nullptr)
        {
            return std::nullopt;
        }
        std::optional<unsigned long long> token;
        if (handle_still_active(handle))
        {
            token = creation_time(handle);
        }
        CloseHandle(handle);
        return token;
    }

    std::optional<unsigned long long> start_token_of_any(long long pid)
    {
        if (!valid_pid(pid))
        {
            return std::nullopt;
        }
        HANDLE handle = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(pid));
        if (handle == nullptr)
        {
            return std::nullopt;
        }
        const auto token = creation_time(handle);
        CloseHandle(handle);
        return token;
    }

    std::optional<ProcessInfo> query_process(long long pid, bool want_command_line)
    {
        if (!valid_pid(pid))
        {
            return std::nullopt;
        }
        HANDLE handle = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(pid));
        if (handle == nullptr)
        {
            return std::nullopt;
        }
        ProcessInfo info;
        info.pid = pid;
        const bool ok = handle_still_active(handle) && fill_from_handle(handle, info, want_command_line);
        CloseHandle(handle);
        if (!ok)
        {
            return std::nullopt;
        }
        info.parent_pid = toolhelp_parent(static_cast<DWORD>(pid)).value_or(0);
        return info;
    }

    std::vector<ProcessInfo> snapshot_processes(bool details)
    {
        std::vector<ProcessInfo> out;
        const auto table = toolhelp_table();
        out.reserve(table.rows.size());
        for (const auto& [pid, row] : table.rows)
        {
            if (pid == 0)
            {
                continue;
            }
            ProcessInfo info;
            info.pid = static_cast<long long>(pid);
            info.parent_pid = static_cast<long long>(row.parent_pid);
            info.image = narrow(row.exe); // the Toolhelp exe file name
            if (details)
            {
                if (HANDLE handle = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid); handle != nullptr)
                {
                    ProcessInfo detailed = info;
                    if (fill_from_handle(handle, detailed, /*want_command_line=*/true))
                    {
                        info = std::move(detailed);
                    }
                    CloseHandle(handle);
                }
            }
            out.push_back(std::move(info));
        }
        std::sort(out.begin(), out.end(), [](const ProcessInfo& a, const ProcessInfo& b) { return a.pid < b.pid; });
        return out;
    }

    std::string process_current_directory(long long pid)
    {
        // x64/ARM64 offsets only (PEB.ProcessParameters at 0x20, RTL_USER_PROCESS_PARAMETERS.CurrentDirectory.DosPath
        // at 0x38). Anything else answers "unknown" (empty), never a guess.
        if constexpr (sizeof(void*) != 8)
        {
            return {};
        }
        else
        {
            if (!valid_pid(pid))
            {
                return {};
            }
            using NtQueryInformationProcessFn = LONG(NTAPI*)(HANDLE, ULONG, PVOID, ULONG, PULONG);
            static const auto nt_query = []() -> NtQueryInformationProcessFn {
                HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
                if (ntdll == nullptr)
                {
                    return nullptr;
                }
                return reinterpret_cast<NtQueryInformationProcessFn>(reinterpret_cast<void*>(GetProcAddress(ntdll, "NtQueryInformationProcess")));
            }();
            if (nt_query == nullptr)
            {
                return {};
            }
            HANDLE handle = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE, static_cast<DWORD>(pid));
            if (handle == nullptr)
            {
                return {};
            }
            std::string result;
            struct ProcessBasicInfo // the winternl.h PROCESS_BASIC_INFORMATION layout
            {
                PVOID reserved1;
                PVOID peb_base_address;
                PVOID reserved2[2];
                ULONG_PTR unique_process_id;
                PVOID reserved3;
            } basic{};
            ULONG returned = 0;
            if (handle_still_active(handle) && nt_query(handle, 0 /*ProcessBasicInformation*/, &basic, sizeof(basic), &returned) >= 0 &&
                basic.peb_base_address != nullptr)
            {
                SIZE_T read = 0;
                PVOID parameters = nullptr;
                if (ReadProcessMemory(handle, static_cast<const unsigned char*>(basic.peb_base_address) + 0x20, &parameters, sizeof(parameters), &read) &&
                    read == sizeof(parameters) && parameters != nullptr)
                {
                    struct UnicodeStringView
                    {
                        USHORT length;
                        USHORT maximum_length;
                        PWSTR buffer;
                    } current{};
                    if (ReadProcessMemory(handle, static_cast<const unsigned char*>(parameters) + 0x38, &current, sizeof(current), &read) &&
                        read == sizeof(current) && current.buffer != nullptr && current.length > 0 && current.length <= 32768 * sizeof(wchar_t))
                    {
                        std::wstring wide(current.length / sizeof(wchar_t), L'\0');
                        if (ReadProcessMemory(handle, current.buffer, wide.data(), current.length, &read) && read == current.length)
                        {
                            result = narrow(wide);
                        }
                    }
                }
            }
            CloseHandle(handle);
            return result;
        }
    }

    Liveness process_liveness(long long pid)
    {
        if (!valid_pid(pid))
        {
            return Liveness::gone;
        }
        HANDLE handle = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(pid));
        if (handle == nullptr)
        {
            // ERROR_INVALID_PARAMETER is "no process with that id". Anything else (access denied to a protected
            // or elevated process) means it exists -- unknown, which every caller treats as alive.
            return GetLastError() == ERROR_INVALID_PARAMETER ? Liveness::gone : Liveness::unknown;
        }
        const DWORD wait = WaitForSingleObject(handle, 0);
        CloseHandle(handle);
        // WAIT_OBJECT_0 = exited (a handle-held zombie included). WAIT_FAILED proves nothing -- alive.
        return wait == WAIT_OBJECT_0 ? Liveness::exited : Liveness::alive;
    }

    bool process_listed(long long pid)
    {
        const auto table = toolhelp_table();
        if (!table.ok)
        {
            return true; // conservative: never weaken a pid-reuse guard on a failed snapshot
        }
        return std::any_of(table.rows.begin(), table.rows.end(), [&](const auto& row) { return static_cast<long long>(row.first) == pid; });
    }

    std::string process_image_path(long long pid)
    {
        if (!valid_pid(pid))
        {
            return {};
        }
        HANDLE handle = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(pid));
        if (handle == nullptr)
        {
            return {};
        }
        const std::wstring image = query_image_path(handle);
        CloseHandle(handle);
        return image.empty() ? std::string() : narrow(image);
    }

    bool is_same_process_alive(long long pid, unsigned long long token)
    {
        if (!valid_pid(pid) || token == 0)
        {
            return false;
        }
        HANDLE handle = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(pid));
        if (handle == nullptr)
        {
            return false;
        }
        const auto created = handle_still_active(handle) ? creation_time(handle) : std::nullopt;
        CloseHandle(handle);
        return created && *created == token;
    }

    SignalOutcome signal_process(long long pid, unsigned long long token, StopSignal signal)
    {
        if (!valid_pid(pid) || token == 0)
        {
            return SignalOutcome::mismatch;
        }
        if (signal != StopSignal::kill)
        {
            // Windows has no SIGINT/SIGTERM for an arbitrary process (console control events need the console
            // dance AgentProcess::interrupt owns); only a hard terminate exists here. Honest refusal.
            return SignalOutcome::failed;
        }
        const auto win_pid = static_cast<DWORD>(pid);
        HANDLE handle = OpenProcess(PROCESS_TERMINATE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, win_pid);
        if (handle == nullptr)
        {
            // "gone" vs "alive but no PROCESS_TERMINATE", told apart with a query-only open -- still never a kill.
            HANDLE query = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, win_pid);
            if (query == nullptr)
            {
                return SignalOutcome::gone;
            }
            const auto created = handle_still_active(query) ? creation_time(query) : std::nullopt;
            CloseHandle(query);
            return (created && *created == token) ? SignalOutcome::denied : SignalOutcome::gone;
        }
        if (!handle_still_active(handle))
        {
            CloseHandle(handle);
            return SignalOutcome::gone;
        }
        const auto created = creation_time(handle);
        if (!created)
        {
            CloseHandle(handle);
            return SignalOutcome::gone;
        }
        if (*created != token)
        {
            CloseHandle(handle);
            return SignalOutcome::mismatch; // THE pid-reuse guard: same number, different process
        }
        const bool terminated = TerminateProcess(handle, 1) != 0;
        CloseHandle(handle);
        return terminated ? SignalOutcome::delivered : SignalOutcome::denied;
    }

    namespace
    {
        // The identity-checked exit-code poll: true once (pid, token) no longer reads as a live process by its exit
        // code. Weaker than a wait on the object (the exit code is set before the object is signalled), so it is used
        // only when the caller may not SYNCHRONIZE on the process.
        [[nodiscard]] bool poll_exit_code_gone(long long pid, unsigned long long token, std::chrono::milliseconds bound)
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
    } // namespace

    // TerminateProcess is asynchronous. The exit code reads != STILL_ACTIVE some
    // ~20 us after it, but the process object is signalled only once the teardown is done (~1-2 ms, 10-20 ms for a
    // large address space), and until then process_liveness (WaitForSingleObject) still reads alive. "Gone" here
    // therefore means the object is signalled, not merely that the exit code is set.
    bool wait_process_gone(long long pid, unsigned long long token, std::chrono::milliseconds bound)
    {
        if (!valid_pid(pid) || token == 0)
        {
            return true; // never named a live process of ours (as is_same_process_alive answers)
        }
        HANDLE handle = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(pid));
        if (handle == nullptr)
        {
            if (GetLastError() == ERROR_INVALID_PARAMETER)
            {
                return true; // no process with that id
            }
            // It exists but refuses SYNCHRONIZE (a DACL, a protected process): never report it gone on a refused
            // open -- fall back to the exit-code poll, which a query-only open still allows.
            return poll_exit_code_gone(pid, token, bound);
        }
        const auto created = creation_time(handle);
        if (!created || *created != token)
        {
            CloseHandle(handle);
            return true; // a different process holds the pid now: ours is gone
        }
        const long long bound_ms = std::clamp<long long>(bound.count(), 0, static_cast<long long>(INFINITE) - 1);
        const bool signalled = WaitForSingleObject(handle, static_cast<DWORD>(bound_ms)) == WAIT_OBJECT_0;
        CloseHandle(handle);
        return signalled; // WAIT_TIMEOUT = still running; WAIT_FAILED proves nothing -- not gone
    }

    std::string format_start_token(unsigned long long token)
    {
        if (token == 0)
        {
            return {};
        }
        FILETIME ft{};
        ft.dwLowDateTime = static_cast<DWORD>(token & 0xFFFFFFFFull);
        ft.dwHighDateTime = static_cast<DWORD>(token >> 32);
        SYSTEMTIME st{};
        if (!FileTimeToSystemTime(&ft, &st))
        {
            return {};
        }
        char buffer[32];
        std::snprintf(buffer, sizeof(buffer), "%04u-%02u-%02uT%02u:%02u:%02uZ", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
        return buffer;
    }

    // The start token IS the FILETIME, so it formats to the millisecond.
    std::string format_start_token_ms(unsigned long long token)
    {
        if (token == 0)
        {
            return {};
        }
        FILETIME ft{};
        ft.dwLowDateTime = static_cast<DWORD>(token & 0xFFFFFFFFull);
        ft.dwHighDateTime = static_cast<DWORD>(token >> 32);
        SYSTEMTIME st{};
        if (!FileTimeToSystemTime(&ft, &st))
        {
            return {};
        }
        char buffer[40];
        std::snprintf(buffer, sizeof(buffer), "%04u-%02u-%02uT%02u:%02u:%02u.%03uZ", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond,
            st.wMilliseconds);
        return buffer;
    }

    unsigned long long now_as_start_token()
    {
        FILETIME ft{};
        GetSystemTimeAsFileTime(&ft);
        return (static_cast<unsigned long long>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
    }

    unsigned long long start_token_units_per_ms()
    {
        return 10000; // FILETIME: 100 ns units
    }

    std::optional<int> raise_current_thread_priority()
    {
        const int previous = GetThreadPriority(GetCurrentThread());
        if (previous == THREAD_PRIORITY_ERROR_RETURN)
        {
            return std::nullopt;
        }
        if (previous < THREAD_PRIORITY_HIGHEST && !SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST))
        {
            return std::nullopt;
        }
        return previous;
    }

    void restore_current_thread_priority(int previous)
    {
        SetThreadPriority(GetCurrentThread(), previous);
    }

    std::expected<ProcessWatch, ProcessWatch::OpenError> ProcessWatch::open(long long pid, unsigned long long start_token)
    {
        // SYNCHRONIZE | QUERY_LIMITED only: wait, exit code, times. No TERMINATE, no VM access, nothing that signals.
        HANDLE process = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(pid));
        if (process == nullptr)
        {
            return std::unexpected(OpenError{OpenError::Kind::open_failed, static_cast<long long>(GetLastError()), 0});
        }
        FILETIME created{};
        FILETIME exited{};
        FILETIME kernel{};
        FILETIME user{};
        const unsigned long long actual = GetProcessTimes(process, &created, &exited, &kernel, &user)
            ? (static_cast<unsigned long long>(created.dwHighDateTime) << 32) | created.dwLowDateTime
            : 0;
        if (actual == 0 || actual != start_token)
        {
            CloseHandle(process);
            return std::unexpected(OpenError{OpenError::Kind::mismatch, 0, actual});
        }
        ProcessWatch watch;
        watch.pid_ = pid;
        watch.native_ = process;
        return watch;
    }

    ProcessWatch::ProcessWatch(ProcessWatch&& other) noexcept : pid_(other.pid_), native_(other.native_)
    {
        other.native_ = nullptr;
    }

    ProcessWatch& ProcessWatch::operator=(ProcessWatch&& other) noexcept
    {
        if (this != &other)
        {
            if (native_ != nullptr)
            {
                CloseHandle(static_cast<HANDLE>(native_));
            }
            pid_ = other.pid_;
            native_ = other.native_;
            other.native_ = nullptr;
        }
        return *this;
    }

    ProcessWatch::~ProcessWatch()
    {
        if (native_ != nullptr)
        {
            CloseHandle(static_cast<HANDLE>(native_));
        }
    }

    std::optional<ProcessWatch::Exit> ProcessWatch::wait_exit(long long& os_error) const
    {
        os_error = 0;
        if (native_ == nullptr || WaitForSingleObject(static_cast<HANDLE>(native_), INFINITE) != WAIT_OBJECT_0)
        {
            os_error = static_cast<long long>(GetLastError());
            return std::nullopt;
        }
        Exit exit;
        DWORD code = 0;
        if (GetExitCodeProcess(static_cast<HANDLE>(native_), &code))
        {
            exit.code = static_cast<unsigned long>(code);
        }
        FILETIME created{};
        FILETIME exited{};
        FILETIME kernel{};
        FILETIME user{};
        if (GetProcessTimes(static_cast<HANDLE>(native_), &created, &exited, &kernel, &user))
        {
            exit.exit_token = (static_cast<unsigned long long>(exited.dwHighDateTime) << 32) | exited.dwLowDateTime;
        }
        return exit;
    }

    std::vector<long long> process_group_members(long long)
    {
        return {}; // Windows has no POSIX process groups; the Job Object tracker is AgentProcess's own.
    }

    bool same_image_path(const std::string& a, const std::string& b)
    {
        // Windows path comparison is case-insensitive; _wcsicmp folds the ASCII range only -- exactly what the
        // stop paths compared with before ProcessTable (AgentSessionStore/BuildJobStore image_paths_match_case_insensitive).
        return _wcsicmp(kaarne::path_from_utf8(a).c_str(), kaarne::path_from_utf8(b).c_str()) == 0;
    }

    // ------------------------------------------------------------------------------------------------ ProcessHandle

    std::expected<ProcessHandle, ProcessHandle::OpenError> ProcessHandle::open_for_stop(long long pid)
    {
        if (!valid_pid(pid))
        {
            return std::unexpected(OpenError{.no_such_process = true, .os_error = ERROR_INVALID_PARAMETER});
        }
        // PROCESS_QUERY_LIMITED_INFORMATION is the least right QueryFullProcessImageNameW needs; SYNCHRONIZE so the
        // bounded waits can actually wait on this handle; PROCESS_TERMINATE for the stop.
        HANDLE handle = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_TERMINATE | SYNCHRONIZE, FALSE, static_cast<DWORD>(pid));
        if (handle == nullptr)
        {
            const DWORD error = GetLastError();
            return std::unexpected(OpenError{.no_such_process = error == ERROR_INVALID_PARAMETER, .os_error = static_cast<long long>(error)});
        }
        ProcessHandle opened;
        opened.pid_ = pid;
        opened.native_ = handle;
        opened.token_at_open_ = creation_time(handle).value_or(0);
        return opened;
    }

    ProcessHandle::ProcessHandle(ProcessHandle&& other) noexcept
        : pid_(other.pid_), native_(std::exchange(other.native_, nullptr)), fd_(std::exchange(other.fd_, -1)), token_at_open_(other.token_at_open_)
    {
    }

    ProcessHandle& ProcessHandle::operator=(ProcessHandle&& other) noexcept
    {
        if (this != &other)
        {
            if (native_ != nullptr)
            {
                CloseHandle(static_cast<HANDLE>(native_));
            }
            pid_ = other.pid_;
            native_ = std::exchange(other.native_, nullptr);
            fd_ = std::exchange(other.fd_, -1);
            token_at_open_ = other.token_at_open_;
        }
        return *this;
    }

    ProcessHandle::~ProcessHandle()
    {
        if (native_ != nullptr)
        {
            CloseHandle(static_cast<HANDLE>(native_));
        }
    }

    long long ProcessHandle::pid() const { return pid_; }

    std::expected<std::string, ProcessHandle::QueryError> ProcessHandle::image_path() const
    {
        std::vector<wchar_t> buffer(kMaxImagePathLength);
        DWORD length = kMaxImagePathLength;
        if (!QueryFullProcessImageNameW(static_cast<HANDLE>(native_), 0, buffer.data(), &length))
        {
            return std::unexpected(QueryError{.os_error = static_cast<long long>(GetLastError())});
        }
        return narrow(std::wstring(buffer.data(), length));
    }

    std::optional<unsigned long long> ProcessHandle::start_token() const
    {
        return creation_time(static_cast<HANDLE>(native_));
    }

    std::optional<std::string> ProcessHandle::exited_confirmed_by() const
    {
        // Same two independent signals, same order, as the stop paths used.
        HANDLE handle = static_cast<HANDLE>(native_);
        DWORD exit_code = 0;
        if (GetExitCodeProcess(handle, &exit_code) != 0 && exit_code != STILL_ACTIVE)
        {
            return std::string("exit-code");
        }
        if (WaitForSingleObject(handle, 0) == WAIT_OBJECT_0)
        {
            return std::string("wait");
        }
        return std::nullopt;
    }

    ProcessHandle::TerminateResult ProcessHandle::terminate()
    {
        if (TerminateProcess(static_cast<HANDLE>(native_), 1))
        {
            return TerminateResult{.ok = true};
        }
        const DWORD error = GetLastError();
        return TerminateResult{.ok = false, .access_denied = error == ERROR_ACCESS_DENIED, .os_error = static_cast<long long>(error)};
    }

    ProcessHandle::WaitResult ProcessHandle::wait_exit(std::chrono::milliseconds bound) const
    {
        const DWORD result = WaitForSingleObject(static_cast<HANDLE>(native_), static_cast<DWORD>(bound.count()));
        if (result == WAIT_OBJECT_0)
        {
            return WaitResult::exited;
        }
        return result == WAIT_TIMEOUT ? WaitResult::timeout : WaitResult::failed;
    }

    void* ProcessHandle::kill_tree_anchor() const { return native_; }

    const char* ProcessHandle::open_api_name() { return "OpenProcess"; }
    const char* ProcessHandle::image_api_name() { return "QueryFullProcessImageNameW"; }
    const char* ProcessHandle::terminate_api_name() { return "TerminateProcess"; }
} // namespace kaarne::Platform
