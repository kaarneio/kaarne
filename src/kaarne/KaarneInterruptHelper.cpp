// SPDX-License-Identifier: AGPL-3.0-or-later
// The isolated helper process for delivering a Windows Ctrl+C-equivalent to
// one specific child process without mutating kaarned's OWN console
// attachment in-process — see AgentProcess::interrupt()'s own comment
// (ProcessSupervisor.cpp) for why that mutation must not run inside
// kaarned's process at all. A tiny, disposable, its-own-binary process:
// one extra spawn per Esc press, negligible at that frequency, in
// exchange for fully isolating the console-state dance from every other
// live session and from kaarned's own stdio MCP console use.
//
// Usage: kaarne-interrupt-helper.exe <pid>
// Does exactly one thing then exits: FreeConsole (detach from whatever
// console this helper itself was born attached to) -> AttachConsole(pid)
// (join the target's own console) -> SetConsoleCtrlHandler(NULL, TRUE)
// (this helper ignores the Ctrl+C it's about to broadcast to the console
// group it just joined) -> GenerateConsoleCtrlEvent(CTRL_C_EVENT, 0)
// (0 = every process attached to the CURRENTLY attached console — exactly
// the target, since ProcessSupervisor::spawn's CREATE_NO_WINDOW already
// gives each spawned child its OWN distinct hidden console, nothing else
// sharing it — verified this is what actually provides the isolation:
// adding CREATE_NEW_PROCESS_GROUP on top instead makes the target IMMUNE to this
// broadcast (Windows deliberately excludes new process groups from a
// console-wide CTRL_C_EVENT), so spawn() must NOT set that flag).
// Exit code 0 on success, 1 on any failure — AgentProcess::interrupt()
// reads this back the same way any other spawned-and-waited helper would.

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <Windows.h>
#endif

#include <cstdlib>
#include <cstring>
#include <iostream>

#include "kaarne/Version.hpp"

int main(int argc, char** argv)
{
    // Answered before the pid is read; the same one-source string as every packaged binary.
    if (argc >= 2 && std::strcmp(argv[1], "--version") == 0)
    {
        std::cout << kaarne::kVersion << std::endl;
        return 0;
    }
#ifdef _WIN32
    if (argc < 2)
    {
        return 1;
    }
    const DWORD target_pid = static_cast<DWORD>(std::strtoul(argv[1], nullptr, 10));
    if (target_pid == 0)
    {
        return 1;
    }
    // Belt and braces: this helper is spawned fresh per interrupt and
    // should own no console of its own, but FreeConsole first regardless
    // of whether one is attached (a no-op failure if there isn't one).
    FreeConsole();
    if (!AttachConsole(target_pid))
    {
        return 1;
    }
    if (!SetConsoleCtrlHandler(nullptr, TRUE))
    {
        return 1;
    }
    if (!GenerateConsoleCtrlEvent(CTRL_C_EVENT, 0))
    {
        return 1;
    }
    return 0;
#else
    // Windows-only mechanism (see this file's own header comment) —
    // POSIX delivers SIGINT to the target directly via kill(), no helper
    // process involved; this binary is never invoked there.
    (void)argc;
    (void)argv;
    return 0;
#endif
}
