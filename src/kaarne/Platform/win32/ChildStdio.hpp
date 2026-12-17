// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// WINDOWS ONLY: include it from `#ifdef _WIN32` code.
// The two mechanisms every CreateProcessW site that captures a child's output needs, so no caller re-implements
// them (and the Win32 tokens stay in Platform/, tests/platform_lint_test.cpp).
//
// 1. InheritOnlyStartup. CreateProcessW(bInheritHandles=TRUE) with a plain STARTUPINFOW copies EVERY inheritable
//    handle this process holds at that instant into the child -- not only the std handles named in the STARTUPINFO.
//    Two threads spawning at the same time therefore leak each other's pipe ends: e.g. an agent spawn
//    (claude.exe) landed inside GitDiscovery's CreatePipe..CloseHandle(write) window, kept a copy of git's stdout
//    write end alive for hours, and the daemon's drain thread sat in ReadFile waiting for an EOF that could not come.
//    This class builds the STARTUPINFOEXW every inheriting spawn site uses instead:
//    STARTF_USESTDHANDLES with the three std handles, plus a PROC_THREAD_ATTRIBUTE_HANDLE_LIST naming exactly those
//    handles (null / INVALID_HANDLE_VALUE entries dropped, a handle used twice -- stdout == stderr -- listed once),
//    so the child inherits those and nothing else. Pass `startup_info()` as lpStartupInfo, OR `creation_flags()`
//    into dwCreationFlags and pass `inherit_handles()` as bInheritHandles; never call CreateProcessW when `ok()` is
//    false. Every listed handle must itself be inheritable (CreateProcessW fails with ERROR_INVALID_PARAMETER
//    otherwise). The attribute list is deleted in the destructor, so every return path frees it; keep the object
//    alive until CreateProcessW has returned.
//
// 2. read_until_exit. Reading a child's pipe until EOF waits for EVERY holder of the write end, not for the child:
//    whatever else holds a copy (a leaked inheritance as above, a grandchild the child left running) decides when the
//    read ends. This drains what is available (PeekNamedPipe first, so ReadFile never blocks), waits on the PROCESS
//    between drains, and once the process has exited drains one last time and returns -- never waiting for EOF.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include <array>
#include <chrono>
#include <cstddef>
#include <string>
#include <vector>

namespace kaarne::Platform::Win32
{
    class InheritOnlyStartup
    {
    public:
        InheritOnlyStartup(HANDLE std_input, HANDLE std_output, HANDLE std_error);
        ~InheritOnlyStartup();
        InheritOnlyStartup(const InheritOnlyStartup&) = delete;
        InheritOnlyStartup& operator=(const InheritOnlyStartup&) = delete;
        InheritOnlyStartup(InheritOnlyStartup&&) = delete;
        InheritOnlyStartup& operator=(InheritOnlyStartup&&) = delete;

        // False when the attribute list could not be built; error() is the GetLastError() of the failing call.
        // A caller must not spawn on a failed list (spawning with inheritance anyway is the leak this exists to stop).
        [[nodiscard]] bool ok() const noexcept { return error_ == 0; }
        [[nodiscard]] DWORD error() const noexcept { return error_; }

        // The lpStartupInfo argument (the STARTUPINFOEXW's leading STARTUPINFOW, cb = sizeof(STARTUPINFOEXW)).
        [[nodiscard]] STARTUPINFOW* startup_info() noexcept { return &startup_.StartupInfo; }

        // The child starts on `desktop` ("<window station>\<desktop>", e.g.
        // agent_desktop().desktop below) instead of inheriting this process's. nullptr = inherit (the default). The
        // string must outlive the CreateProcessW call.
        void set_desktop(const wchar_t* desktop) noexcept { startup_.StartupInfo.lpDesktop = const_cast<wchar_t*>(desktop); }

        // EXTENDED_STARTUPINFO_PRESENT when a handle list is attached, else 0.
        [[nodiscard]] DWORD creation_flags() const noexcept { return attached_ ? EXTENDED_STARTUPINFO_PRESENT : 0; }

        // TRUE iff at least one handle is listed (an empty list inherits nothing, so inheritance is simply off).
        [[nodiscard]] BOOL inherit_handles() const noexcept { return attached_ ? TRUE : FALSE; }

        // The handles actually listed, in order (tests).
        [[nodiscard]] std::size_t inherited_count() const noexcept { return count_; }
        [[nodiscard]] HANDLE inherited(std::size_t index) const noexcept { return index < count_ ? handles_[index] : nullptr; }

    private:
        STARTUPINFOEXW startup_{};
        // UpdateProcThreadAttribute keeps a POINTER to this array, not a copy: it lives as long as the list.
        std::array<HANDLE, 3> handles_{};
        std::size_t count_ = 0;
        std::vector<std::byte> storage_;
        bool initialized_ = false;
        bool attached_ = false;
        DWORD error_ = 0;
    };

    enum class ChildReadOutcome
    {
        exited,      // the process exited; `output` holds everything it wrote
        timed_out,   // still running at the deadline: terminated (its own handle) and given up to 5 s to go
        wait_failed, // WaitForSingleObject failed on the handle: terminated the same way
    };

    // Appends everything `process` writes to `read_pipe` (the parent's read end of its stdout/stderr pipe) to
    // `output`, returning once the process has exited and the pipe has been drained one last time -- never waits
    // for EOF (see the file comment). Polls: 50 ms between waits, 1 ms right after data arrived, so a pipe with a
    // large buffer keeps a big output streaming. A process still running at `timeout` is terminated through
    // `process` -- the caller's own handle to its own child, exact identity -- and timed_out is returned with
    // whatever was read so far. Does not close either handle.
    [[nodiscard]] ChildReadOutcome read_until_exit(HANDLE read_pipe, HANDLE process, std::chrono::milliseconds timeout, std::string& output);

    // 3. The agents' private desktop (docs/agent-desktop.md).
    //    A child started with lpDesktop = "<window station>\<desktop>" runs on that desktop, and so does every
    //    descendant that does not name one itself (NULL lpDesktop inherits the parent's). A window any of them creates
    //    -- a conhost console window (a CREATE_NEW_CONSOLE child, a console app started by a DETACHED_PROCESS parent),
    //    a GUI window, a message box -- is created on that desktop, which nobody ever switches to, so it never appears
    //    on the user's screen and never takes the foreground there. NOT covered: a new console that conhost HANDS OFF to
    //    the default terminal (Windows Terminal) -- that window belongs to the already-running terminal on the user's
    //    desktop, whatever desktop the console's client is on (docs/agent-desktop.md).
    //
    //    agent_desktop() creates the desktop "kaarne-agents-<this pid>" in THIS process's window station on the first
    //    call (CreateDesktopW, default security = this process's token: the same user, nobody else), keeps its handle
    //    open for the process lifetime (a desktop is destroyed with its last handle; the processes running on it hold it
    //    after this process is gone) and answers the same result to every later call. Thread-safe. Never throws.
    struct AgentDesktop
    {
        // "<window station>\<desktop>" for STARTUPINFOW::lpDesktop (process-lifetime storage); nullptr = unavailable
        // (no window station, CreateDesktopW refused): the caller falls back to inheriting its own desktop.
        const wchar_t* desktop = nullptr;
        // UTF-8, one line: the same path, or "unavailable: <step> failed (error N)".
        std::string description;
        // True on exactly the one call that created (or failed to create) it -- that caller logs `description` once.
        bool first = false;
    };
    [[nodiscard]] AgentDesktop agent_desktop();

    // "<window station>\<desktop>" of the calling thread (UTF-8; empty when it cannot be read). Diagnostics and tests.
    [[nodiscard]] std::string current_thread_desktop();
} // namespace kaarne::Platform::Win32
