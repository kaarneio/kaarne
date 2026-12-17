// SPDX-License-Identifier: AGPL-3.0-or-later
// See ChildStdio.hpp.

#include "kaarne/Platform/win32/ChildStdio.hpp"

#include <algorithm>
#include <cwchar>
#include <mutex>
#include <string>

namespace kaarne::Platform::Win32
{
    InheritOnlyStartup::InheritOnlyStartup(HANDLE std_input, HANDLE std_output, HANDLE std_error)
    {
        startup_.StartupInfo.cb = sizeof(startup_);
        startup_.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
        startup_.StartupInfo.hStdInput = std_input;
        startup_.StartupInfo.hStdOutput = std_output;
        startup_.StartupInfo.hStdError = std_error;

        for (HANDLE handle : {std_input, std_output, std_error})
        {
            if (handle == nullptr || handle == INVALID_HANDLE_VALUE)
            {
                continue;
            }
            // A duplicate entry makes UpdateProcThreadAttribute/CreateProcessW fail (ERROR_INVALID_PARAMETER).
            const auto listed_end = handles_.begin() + static_cast<std::ptrdiff_t>(count_);
            if (std::find(handles_.begin(), listed_end, handle) != listed_end)
            {
                continue;
            }
            handles_[count_++] = handle;
        }
        if (count_ == 0)
        {
            return; // nothing to inherit: inherit_handles() is FALSE, no attribute list needed
        }

        SIZE_T size = 0;
        InitializeProcThreadAttributeList(nullptr, 1, 0, &size); // sizing call: fails with ERROR_INSUFFICIENT_BUFFER by design
        if (size == 0)
        {
            const DWORD sizing_error = GetLastError();
            error_ = sizing_error != 0 ? sizing_error : ERROR_INVALID_PARAMETER;
            return;
        }
        storage_.resize(size);
        auto* list = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage_.data());
        if (!InitializeProcThreadAttributeList(list, 1, 0, &size))
        {
            error_ = GetLastError();
            return;
        }
        initialized_ = true;
        if (!UpdateProcThreadAttribute(list, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, handles_.data(), count_ * sizeof(HANDLE), nullptr, nullptr))
        {
            error_ = GetLastError();
            return;
        }
        startup_.lpAttributeList = list;
        attached_ = true;
    }

    InheritOnlyStartup::~InheritOnlyStartup()
    {
        if (initialized_)
        {
            DeleteProcThreadAttributeList(reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage_.data()));
        }
    }

    ChildReadOutcome read_until_exit(HANDLE read_pipe, HANDLE process, std::chrono::milliseconds timeout, std::string& output)
    {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        std::vector<char> buffer(64 * 1024);
        const auto drain_available = [&] {
            bool read_any = false;
            for (;;)
            {
                DWORD available = 0;
                if (!PeekNamedPipe(read_pipe, nullptr, 0, nullptr, &available, nullptr) || available == 0)
                {
                    return read_any; // empty, or no writer left at all (ERROR_BROKEN_PIPE)
                }
                DWORD bytes_read = 0;
                const auto want = static_cast<DWORD>(std::min<std::size_t>(available, buffer.size()));
                if (!ReadFile(read_pipe, buffer.data(), want, &bytes_read, nullptr) || bytes_read == 0)
                {
                    return read_any;
                }
                output.append(buffer.data(), bytes_read);
                read_any = true;
            }
        };

        for (;;)
        {
            const bool read_any = drain_available();
            const DWORD wait_result = WaitForSingleObject(process, read_any ? 1 : 50);
            if (wait_result == WAIT_OBJECT_0)
            {
                // Everything the process wrote is in the pipe by now (a write into a full pipe would still be
                // blocking it). Whatever a stray holder of the write end writes later is not ours to wait for.
                (void)drain_available();
                return ChildReadOutcome::exited;
            }
            if (wait_result != WAIT_TIMEOUT || std::chrono::steady_clock::now() >= deadline)
            {
                TerminateProcess(process, 1);
                WaitForSingleObject(process, 5000);
                (void)drain_available();
                return wait_result == WAIT_TIMEOUT ? ChildReadOutcome::timed_out : ChildReadOutcome::wait_failed;
            }
        }
    }

    // ---- 3. the agents' private desktop ----
    namespace
    {
        [[nodiscard]] std::string narrow(const std::wstring& wide)
        {
            if (wide.empty())
            {
                return {};
            }
            const int needed = WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
            std::string out(static_cast<std::size_t>(needed > 0 ? needed : 0), '\0');
            if (needed > 0)
            {
                WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), out.data(), needed, nullptr, nullptr);
            }
            return out;
        }

        // UOI_NAME of a window station or desktop handle; empty on failure.
        [[nodiscard]] std::wstring user_object_name(HANDLE object)
        {
            DWORD needed = 0;
            (void)GetUserObjectInformationW(object, UOI_NAME, nullptr, 0, &needed); // sizing call: fails by design
            if (needed == 0)
            {
                return {};
            }
            std::wstring name(needed / sizeof(wchar_t) + 1, L'\0');
            if (!GetUserObjectInformationW(object, UOI_NAME, name.data(), static_cast<DWORD>(name.size() * sizeof(wchar_t)), &needed))
            {
                return {};
            }
            name.resize(std::wcslen(name.c_str()));
            return name;
        }

        struct AgentDesktopState
        {
            std::wstring path;       // empty = unavailable
            std::string description; // UTF-8
        };

        [[nodiscard]] AgentDesktopState create_agent_desktop()
        {
            AgentDesktopState state;
            const auto failed = [&state](const char* step, DWORD error) {
                state.description = std::string("unavailable: ") + step + " failed (error " + std::to_string(error) + ")";
                return state;
            };
            // Not closed: GetProcessWindowStation's handle belongs to the process.
            HWINSTA station = GetProcessWindowStation();
            if (station == nullptr)
            {
                return failed("GetProcessWindowStation", GetLastError());
            }
            const std::wstring station_name = user_object_name(station);
            if (station_name.empty())
            {
                return failed("GetUserObjectInformationW(window station)", GetLastError());
            }
            const std::wstring desktop_name = L"kaarne-agents-" + std::to_wstring(GetCurrentProcessId());
            // Default security (lpsa nullptr): this process's token's default DACL -- the same user (and SYSTEM), which
            // is exactly who the children run as. This handle only keeps the desktop alive (and lets diagnostics
            // enumerate it); every child opens the desktop with its own access at startup. DESKTOP_CREATEWINDOW is the
            // one right CreateDesktopW itself needs: measured, any mask without it (DESKTOP_READOBJECTS
            // alone, DESKTOP_ENUMERATE, 0) fails with ERROR_NOT_ENOUGH_MEMORY (8); with it, it succeeds.
            HDESK desktop = CreateDesktopW(desktop_name.c_str(), nullptr, nullptr, 0, DESKTOP_CREATEWINDOW | DESKTOP_READOBJECTS, nullptr);
            if (desktop == nullptr)
            {
                return failed("CreateDesktopW", GetLastError());
            }
            // Deliberately never CloseDesktop'd: the process-lifetime handle (see the header).
            state.path = station_name + L"\\" + desktop_name;
            state.description = narrow(state.path);
            return state;
        }
    } // namespace

    AgentDesktop agent_desktop()
    {
        static std::once_flag once;
        static AgentDesktopState* state = nullptr; // leaked on purpose: read by every later spawn, never torn down
        bool first = false;
        std::call_once(once, [&first] {
            state = new AgentDesktopState(create_agent_desktop());
            first = true;
        });
        AgentDesktop result;
        result.desktop = state->path.empty() ? nullptr : state->path.c_str();
        result.description = state->description;
        result.first = first;
        return result;
    }

    std::string current_thread_desktop()
    {
        HWINSTA station = GetProcessWindowStation();
        HDESK desktop = GetThreadDesktop(GetCurrentThreadId());
        if (station == nullptr || desktop == nullptr)
        {
            return {};
        }
        const std::wstring station_name = user_object_name(station);
        const std::wstring desktop_name = user_object_name(desktop);
        if (station_name.empty() || desktop_name.empty())
        {
            return {};
        }
        return narrow(station_name + L"\\" + desktop_name);
    }
} // namespace kaarne::Platform::Win32
