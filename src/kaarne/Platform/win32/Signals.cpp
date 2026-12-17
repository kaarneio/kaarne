// SPDX-License-Identifier: AGPL-3.0-or-later
// Platform::Signals -- Windows backend (see Signals.hpp). SIGTERM only, through
// the CRT. The callback runs SYNCHRONOUSLY on the raising thread, then the default SIGTERM action ends the process
// (exit code 3) -- a Windows process never survives a SIGTERM it raised, and this keeps that. The callback is what
// writes `termination-signal reason=sigterm` and flushes server.log (main.cpp's on_termination_signal).
//
// What this can NOT see: a TerminateProcess (taskkill /F, Stop-Process, a job object's KILL_ON_JOB_CLOSE, WM_CLOSE
// ignored then killed) delivers no signal at all -- the victim never runs a line. Those are attributed from the
// outside.
//
// SIGINT / SIGBREAK are deliberately NOT installed here. The CRT implements both through its own console-control
// handler, which reports the event handled once a user handler ran -- registered after main.cpp's
// SetConsoleCtrlHandler it would run FIRST and swallow Ctrl+C / Ctrl+Break, breaking the daemon's graceful stop (and,
// on the stdio transport, making Ctrl+C unable to end the process). main.cpp's on_console_ctrl already logs those as
// `console-ctrl-event type=ctrl-c|ctrl-break`.

#include "kaarne/Platform/Signals.hpp"

#include <atomic>
#include <crtdbg.h>
#include <csignal>
#include <cstdlib>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace kaarne::Platform
{
    namespace
    {
        std::atomic<TerminationCallback> g_callback{nullptr};

        extern "C" void on_sigterm(int)
        {
            if (const TerminationCallback cb = g_callback.load())
            {
                cb("sigterm");
            }
            // The default action, after the line is out.
            std::signal(SIGTERM, SIG_DFL);
            std::raise(SIGTERM);
        }
    } // namespace

    void install_termination_handlers(TerminationCallback on_terminate)
    {
        g_callback.store(on_terminate);
        std::signal(SIGTERM, on_sigterm);
    }

    void uninstall_termination_handlers()
    {
        std::signal(SIGTERM, SIG_DFL);
        g_callback.store(nullptr);
    }

    void suppress_crash_dialogs()
    {
        // abort(): no "abort() has been called" box (Debug CRT: _CrtDbgReportW -> MessageBoxW)
        // and no Windows Error Reporting fault report (which can show its own UI); abort then raises SIGABRT
        // (main.cpp's handler writes crash.log) and _exit(3)s.
        (void)_set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
        // Debug CRT reports (_ASSERTE, invalid-parameter asserts, _CRT_ERROR): to stderr, never a window. These
        // macros compile to nothing in a Release build.
        (void)_CrtSetReportMode(_CRT_WARN, _CRTDBG_MODE_FILE);
        (void)_CrtSetReportFile(_CRT_WARN, _CRTDBG_FILE_STDERR);
        (void)_CrtSetReportMode(_CRT_ERROR, _CRTDBG_MODE_FILE);
        (void)_CrtSetReportFile(_CRT_ERROR, _CRTDBG_FILE_STDERR);
        (void)_CrtSetReportMode(_CRT_ASSERT, _CRTDBG_MODE_FILE);
        (void)_CrtSetReportFile(_CRT_ASSERT, _CRTDBG_FILE_STDERR);
        // CRT runtime errors (R6025 pure virtual call, ...): stderr, never a message box.
        (void)_set_error_mode(_OUT_TO_STDERR);
        // The system's own boxes: critical errors, the GP-fault (WER) box, the file-open error box. Inherited by
        // child processes (claude.exe, git, node, ...) unless they are created with CREATE_DEFAULT_ERROR_MODE.
        //
        // DECISION: the inheritance is kept, no child resets it.
        //  * Who the children are: every spawn site (AgentProcess::spawn, the build jobs' kaarne-build/ninja/cl/
        //    kaarne_tests, git, the --detach daemon, the interrupt helper) is a plain CreateProcessW with
        //    CREATE_NO_WINDOW or a detached/hidden console and no CREATE_DEFAULT_ERROR_MODE. They run on a desktop
        //    nobody watches: a crash box raised by one has no one to click it, so the child (and whatever waits on it: a
        //    session, the machine-wide gate lock) hangs forever.
        //  * Nothing relies on a dialog or on its absence being unset: no code, test or script calls SetErrorMode,
        //    WerSetFlags or sets a LocalDumps key; tests that want a crash box off set it themselves (tests/fixtures).
        //  * Visible stays visible: a crashing child still ends with its exception code (0xC0000005, ...) as exit
        //    code, which the daemon records as the session's / job's exit and the gate reads as a failure -- only the
        //    box is gone. What is lost for a child is its WER report/dump (SEM_NOGPFAULTERRORBOX); nothing here
        //    collects those. If one is ever wanted for a child, that spawn site passes CREATE_DEFAULT_ERROR_MODE.
        (void)SetErrorMode(GetErrorMode() | SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
    }

    void ignore_sigpipe() {}
    bool sigpipe_is_ignored() { return false; }
} // namespace kaarne::Platform
