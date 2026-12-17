// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Orchestrator/Terminal.hpp"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <Windows.h>

#include "kaarne/Orchestrator/EnvironmentSnapshot.hpp" // The once-only NoDefaultCurrentDirectoryInExePath set this file used to repeat per spawn
#endif

#include <string>
#include <vector>

namespace kaarne::Orchestrator
{
#ifdef _WIN32
    namespace
    {
        // Same MultiByteToWideChar-into-a-vector idiom ProcessSupervisor.cpp
        // already uses for command-line widening — not shared code with it
        // (that helper lives in an anonymous namespace, not exported), just
        // the same small, well-tested pattern repeated here.
        [[nodiscard]] std::wstring utf8_to_wide(const std::string& text)
        {
            if (text.empty())
            {
                return {};
            }
            const int wide_len = MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, nullptr, 0);
            if (wide_len <= 0)
            {
                return {};
            }
            std::vector<wchar_t> buffer(static_cast<std::size_t>(wide_len));
            MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, buffer.data(), wide_len);
            return std::wstring(buffer.data());
        }

        // Spawns `command_line` at `working_dir_wide`, detaching immediately
        // on success (both handles closed right away — see this module's
        // own header comment on why a terminal window must NOT ride
        // AgentProcess's supervised lifecycle). `creation_flags` lets the
        // cmd.exe fallback ask for its own new console window; wt.exe (a
        // GUI app) needs none.
        [[nodiscard]] bool try_spawn_detached(std::wstring command_line, const std::wstring& working_dir_wide, DWORD creation_flags)
        {
            STARTUPINFOW startup_info{};
            startup_info.cb = sizeof(startup_info);
            PROCESS_INFORMATION process_info{};

            const BOOL started = CreateProcessW(
                nullptr, // lpApplicationName — resolved from command_line's first token via PATH, same as ProcessSupervisor's own spawn
                command_line.data(),
                nullptr, nullptr,
                FALSE, // no handle inheritance needed — this process shares no pipes with the caller
                creation_flags,
                nullptr, // inherit this process's own environment unchanged — a terminal SHOULD see kaarned's PATH/env, unlike an agent session
                working_dir_wide.empty() ? nullptr : working_dir_wide.c_str(),
                &startup_info,
                &process_info);

            if (!started)
            {
                return false;
            }
            // Detach: close OUR references to the child immediately. The
            // child keeps running — Windows processes aren't killed by a
            // parent closing its own handles, only by an explicit
            // TerminateProcess or job-object teardown, neither of which
            // happens here.
            CloseHandle(process_info.hProcess);
            CloseHandle(process_info.hThread);
            return true;
        }
    } // namespace

    std::wstring build_wt_command(const std::wstring& working_dir_wide)
    {
        // `-d <dir>` sets wt's OWN starting directory explicitly — safer
        // than relying on inherited cwd for a profile-driven GUI app.
        return L"wt -d \"" + working_dir_wide + L"\"";
    }

    std::expected<void, Error> open_terminal(const std::filesystem::path& working_dir)
    {
        // Same lesson as GitDiscovery.cpp and ProcessSupervisor.cpp:
        // with lpApplicationName == nullptr, working_dir would otherwise be
        // searched before PATH for the executable named in command_line.
        //
        // This used to
        // call SetEnvironmentVariableW directly — now routed through the
        // shared once-only setter (EnvironmentSnapshot.cpp's own header
        // comment has the full story of the hazard this replaces).
        kaarne::Orchestrator::EnvironmentSnapshot::ensure_initialized();

        const std::wstring working_dir_wide = working_dir.wstring();

        // Windows Terminal first. No special creation flags — wt is a GUI
        // subsystem app, not a console app inheriting/creating one.
        if (try_spawn_detached(build_wt_command(working_dir_wide), working_dir_wide, 0))
        {
            return {};
        }

        // Fallback: a plain interactive cmd.exe in its OWN new console
        // window (CREATE_NEW_CONSOLE) — no `start` indirection needed,
        // this already gives a real usable shell window, cwd correct via
        // lpCurrentDirectory above.
        if (try_spawn_detached(utf8_to_wide("cmd.exe"), working_dir_wide, CREATE_NEW_CONSOLE))
        {
            return {};
        }

        return std::unexpected(Error{.code = 0, .message = "open_terminal: neither wt.exe nor cmd.exe could be spawned"});
    }
#else
    std::expected<void, Error> open_terminal(const std::filesystem::path&)
    {
        // Same scope as ProcessSupervisor: Windows-only for
        // now — no POSIX kaarned deployment exists yet to build
        // against.
        return std::unexpected(Error{.code = 0, .message = "open_terminal: not yet implemented on this platform"});
    }

    std::wstring build_wt_command(const std::wstring& working_dir_wide)
    {
        return L"wt -d \"" + working_dir_wide + L"\"";
    }
#endif
} // namespace kaarne::Orchestrator
