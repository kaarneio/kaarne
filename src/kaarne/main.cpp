// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Cli/Dispatcher.hpp"
#include "kaarne/Brand.hpp"
#include "kaarne/AsyncLog.hpp"
#include "kaarne/DaemonControl.hpp"
#include "kaarne/Env.hpp"
#include "kaarne/HomeMigration.hpp"
#include "kaarne/FreezeSignals.hpp"
#include "kaarne/LogPath.hpp"
#include "kaarne/Mcp/DaemonJobTrace.hpp" // The daemon holds its parent's pid number
#include "kaarne/Mcp/Server.hpp"
#include "kaarne/ModelHost/Host.hpp" // The model host gets the process stop token
#include "kaarne/Net.hpp"
#include "kaarne/Orchestrator/EnvironmentSnapshot.hpp"
#include "kaarne/Orchestrator/RootsConfig.hpp"
#include "kaarne/Platform/LogFile.hpp"
#include "kaarne/Platform/Paths.hpp"
#include "kaarne/Platform/Signals.hpp"
#include "kaarne/Platform/Time.hpp"
#include "kaarne/ProjectRoot.hpp"
#include "kaarne/ShutdownTrail.hpp"
#include "kaarne/Storage/LockTrace.hpp"
#include "kaarne/Tasks/CrashContext.hpp"
#include "kaarne/Utf8Path.hpp"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <exception>
#include <filesystem>
#include <iostream>
#include <iterator>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <Windows.h>
// After Windows.h (it needs its types). K32GetProcessMemoryInfo lives in
// kernel32 itself (PSAPI_VERSION 2), so no psapi.lib link is needed.
#include <Psapi.h>
#else
#include <unistd.h>
#endif

namespace
{
    // Env var, not a CLI flag, same convention as every other optional
    // Kaarne setting (KAARNE_EMBEDDING_*, KAARNE_PROJECT_ROOT). Unset means
    // stdio, exactly like today.
    [[nodiscard]] std::optional<int> http_port_from_env()
    {
        auto value = kaarne::brand_env("HTTP_PORT");
        if (!value)
        {
            return std::nullopt;
        }
        int port = 0;
        const auto result = std::from_chars(value->data(), value->data() + value->size(), port);
        if (result.ec != std::errc{} || port <= 0 || port > 65535)
        {
            std::cerr << "Kaarne: KAARNE_HTTP_PORT is not a valid port number; falling back to stdio" << std::endl;
            return std::nullopt;
        }
        return port;
    }

    // KAARNE_HTTP_BIND, unset, defaults to loopback — the safe, no-token-
    // required-to-reason-about default.
    // It should eventually become "a required CLI
    // argument with no default" once opening the bind address is the
    // normal path rather than the exception; an env var with a safe
    // default is the smaller, honest step while it's still the exception —
    // main() itself is what refuses to actually USE a non-loopback value
    // (see the has_active_principal check below), not this function.
    [[nodiscard]] std::string http_bind_address_from_env()
    {
        return kaarne::brand_env("HTTP_BIND").value_or("127.0.0.1");
    }
} // namespace

// `char** argv` on
// Windows is ANSI-codepage encoded by the CRT startup, not UTF-8 — a
// non-ASCII `--label`/slug typed on the command line arrived already
// mangled before AdminCli.cpp's own path handling (fixed the same pass
// this comment refers to) ever saw it. The `wmain(int, wchar_t**)` entry
// point flagged as the genuinely separate, more invasive fix below closes
// it: Windows startup hands wmain each arg as real UTF-16, and
// std::filesystem::path's wide constructor stores UTF-16 verbatim
// (Utf8Path.hpp's reasoning — no ANSI codepage involved either
// direction), so routing it through path::u8string() is a lossless
// UTF-16 -> UTF-8 conversion, reusing that already-audited path instead of
// a hand-rolled WideCharToMultiByte call.
namespace
{
    // Set true immediately before calling run_http, left false on the
    // stdio path — read by on_console_ctrl below to decide whether it can
    // actually own a clean shutdown. See that function's own comment for
    // why the two transports genuinely need different answers here, not
    // just different logging.
    std::atomic<bool> g_http_transport_active{false};

    // Moved up here (out of the
    // _WIN32-only console-ctrl block below, and made portable) so the
    // crash handlers just below can also leave a server.log record.
    // Same fopen/fallback/timestamp shape as every other write_*_log
    // helper in this codebase (Mcp::Server::write_lifecycle_log,
    // ToolsOrchestrator.cpp's write_tools_log, ...) — deliberately
    // duplicated, not shared: main.cpp has no access to Server's private
    // write_lifecycle_log (and, at the moment a console-ctrl event fires,
    // may be running before a Server even exists yet, or after run_kaarne's
    // own `server` local has already been destroyed on the way out).
    void write_shutdown_log(const std::string& line)
    {
        // Log isolation: not cwd-relative (no
        // env resolution at all) -- shares the same root-candidate
        // chain (KAARNE_PROJECT_ROOT/KAARNE_REPO_ROOT/KAARNE_HOME/
        // CLAUDE_PROJECT_DIR, cwd only when none resolves) every other
        // ".kaarne/server.log" writer in this codebase uses. run-live-
        // server.bat sets only KAARNE_PROJECT_ROOT (never KAARNE_HOME) for
        // the production daemon, so this resolves to the exact same
        // <project>/.kaarne/server.log both before and after this order
        // change.
        kaarne::append_server_log_line(line);
    }

    // crash.log already records a
    // crash (written FIRST, unchanged, by every handler below), but
    // server.log — the file anyone actually reads to answer "when and why
    // did the daemon stop" — stayed silent, so a crash looked exactly
    // like a silent vanish there. This adds the one missing
    // `stopped transport=http reason=exception source=<handler>` line,
    // pointing at crash.log for the detail. Only for the http daemon
    // (stdio children and admin subcommands share server.log and have
    // their own trail), and only if no stopped line was written yet —
    // terminate() -> abort() -> SIGABRT would otherwise log twice.
    // Best effort after crash.log: if this faults too (a stack overflow
    // can), the crash.log line already exists.
    void write_exception_stopped_line(const char* source_detail)
    {
        if (g_http_transport_active.load() && kaarne::ShutdownTrail::claim_stopped_line())
        {
            write_shutdown_log(std::string("stopped transport=http reason=exception ") + source_detail + " (see crash.log)");
        }
        // server.log lines are written by
        // a logger thread and this process dies right after this call --
        // drain what is queued (bounded) so the last lines are not lost.
        (void)kaarne::flush_server_log(std::chrono::milliseconds(1000));
    }

    // Crash diagnostics (added after
    // a bare abort() dialog with zero trail): whatever kills the process
    // abnormally leaves at least one line in .kaarne/crash.log — timestamp,
    // which handler fired, and the uncaught exception's what() when there
    // is one. Deliberately primitive (fopen/fprintf): a terminate/SIGABRT
    // handler runs on a wounded process, and half a clue that always
    // writes beats a full report that deadlocks. Minidumps/symbolication
    // remain the flagged follow-up for v2, not this pass —
    // `detail` below now carries
    // which thread crashed and (best-effort, via Tasks::CrashContext) what
    // background job was in flight: a bounded try_lock + a couple of small
    // allocations, never a blocking lock, so the "always writes" guarantee
    // above still holds even if the crash happened while some thread held
    // TaskRegistry's own mutex.
    //
    // Beside the live server.log once
    // capture_crash_log_path has run, never a random cwd's .kaarne. A plain
    // static buffer: a crash handler resolves nothing and allocates nothing.
    std::filesystem::path::value_type g_crash_log_path[1024] = {};

    void capture_crash_log_path()
    {
        const auto path = kaarne::crash_log_path_now();
        const auto& native = path.native();
        if (!native.empty() && native.size() < std::size(g_crash_log_path))
        {
            std::copy(native.begin(), native.end(), g_crash_log_path);
            g_crash_log_path[native.size()] = 0;
        }
    }

    void write_crash_line(const char* source, const char* detail)
    {

        //µ DEPRECATED method being used here std::fopen_s another method is sscan_f
        std::FILE* log = g_crash_log_path[0] != 0 ? kaarne::Platform::fopen_append(g_crash_log_path) : nullptr;
        // fopen fails when the directory is absent, so this needs no file-system call of its own in a crash.
        if (log == nullptr)
        {
            log = std::fopen(".kaarne/crash.log", "a");
        }
        if (log == nullptr)
        {
            log = std::fopen("kaarne-crash.log", "a"); // no .kaarne next to cwd — still leave the trail
        }
        if (log == nullptr)
        {
            return;
        }
        const std::time_t now = std::time(nullptr);
        char stamp[32] = "unknown-time";
        std::tm utc{};
        if (kaarne::Platform::utc_tm(now, utc))
        {
            std::strftime(stamp, sizeof(stamp), "%Y-%m-%d %H:%M:%SZ", &utc);
        }
        std::fprintf(log, "[%s] %s: %s\n", stamp, source, detail);
        std::fclose(log);
    }

    [[noreturn]] void on_terminate()
    {
        // `detail` must not be a bare
        // `const char*` assigned from `e.what()` and read AFTER the
        // catch block exited. The C++ standard only guarantees the
        // exception object stays alive while its handler is executing —
        // once the catch block ends, an implementation is free to
        // destroy it, and MSVC's debug CRT does so immediately, filling
        // the freed bytes with its 0xDD "Dead Land" pattern, so every
        // terminate-driven crash.log line would be 90-odd bytes of 0xDD
        // instead of the actual exception message. So
        // copy the message into a plain local buffer WHILE STILL inside
        // the catch block, before anything can free it.
        char detail[256] = "std::terminate with no active exception";
        try
        {
            if (auto current = std::current_exception())
            {
                std::rethrow_exception(current);
            }
        }
        catch (const std::exception& e)
        {
            std::snprintf(detail, sizeof(detail), "%s", e.what());
        }
        catch (...)
        {
            std::snprintf(detail, sizeof(detail), "%s", "non-std exception");
        }
        // Thread id + best-effort "what was running" — built as a
        // std::string (unlike `detail` above, this has no use-after-free
        // hazard to guard against: kaarne::Diagnostics::crash_context_suffix
        // returns by value, and the result is used before this scope ends).
        const std::string full_detail = std::string(detail) + kaarne::Diagnostics::crash_context_suffix();
        write_crash_line("terminate", full_detail.c_str());
        write_exception_stopped_line("source=terminate");
        std::abort();
    }

    void on_abort_signal(int)
    {
        // Async-signal context: fopen/fprintf (and the string building
        // below) are technically more than POSIX promises, but on the
        // platforms Kaarne runs on this is the pragmatic trade for having
        // ANY trail — and the process is dying regardless.
        const std::string detail =
            std::string("abort() raised (see terminate line above if an exception caused it)") + kaarne::Diagnostics::crash_context_suffix();
        write_crash_line("SIGABRT", detail.c_str());
        write_exception_stopped_line("source=SIGABRT");
        std::signal(SIGABRT, SIG_DFL);
        std::raise(SIGABRT);
    }

    // Platform-neutral: the stop source and the
    // two stop steps below are plain std::stop_source / ShutdownTrail code,
    // used by the Windows console-ctrl handler AND by the hang watchdog
    // handler registered in run_http_daemon on every platform, so they live
    // outside the _WIN32 block.
    //
    // Clean shutdown: SIGINT/SIGTERM/SetConsoleCtrlHandler
    // are installed so that run_http's own `stop_token` parameter
    // (Server.hpp) actually fires; without them main.cpp would only ever pass
    // it a default-constructed (never-fires) one, which would be pure dead
    // plumbing in production. This closes that gap for the HTTP transport,
    // where it matters most (the dashboard/HTTP process is the one that
    // accumulates live AgentSessionRegistry entries and runs
    // backup_thread_ — see Server.cpp's own is_dashboard_process comment).
    //
    // File-scope, not a run_kaarne() local: SetConsoleCtrlHandler's callback
    // signature (BOOL WINAPI(DWORD)) carries no user-data slot to close
    // over one.
    std::stop_source g_shutdown_stop_source;

    // The ONE "stop this daemon, and say
    // why" step. on_console_ctrl and the --stop event's waiter thread
    // (run_http_daemon) both come through here, so a `kaarne --stop` ends
    // in exactly the drain/flush/stopped-line sequence a console event
    // does. `reason` (a string literal, or nullptr to record nothing) is
    // recorded BEFORE request_stop(), so run_http's stopped line --
    // written on the main thread once the listen loop unwinds, which
    // request_stop() starts -- can say why. First recorded reason wins.
    //
    // request_stop() is harmless to call unconditionally: run_http's own
    // stop_callback (HttpServer.cpp) is the only thing that ever listens to
    // this particular stop_source, and it simply doesn't exist on the stdio
    // path -- request_stop() on a token nobody reads is a no-op, not a
    // hazard.
    void request_daemon_stop(const char* reason)
    {
        if (reason != nullptr)
        {
            kaarne::ShutdownTrail::record_stop_reason(reason);
        }
        g_shutdown_stop_source.request_stop();
    }

    // The POSIX counterpart of on_console_ctrl's stop
    // path, registered with Platform::install_termination_handlers (SIGTERM/
    // SIGINT/SIGHUP -> self-pipe -> watcher thread -> here; see
    // Platform/Signals.hpp). Runs on that watcher thread, never in signal
    // context, so logging and request_stop() are legal. Platform-neutral on
    // purpose: on Windows the backend is a no-op and this is never called.
    void on_termination_signal(const char* reason)
    {
        const bool http_active = g_http_transport_active.load();
        write_shutdown_log(
            std::string("termination-signal reason=") + reason + " transport=" + (http_active ? "http" : "stdio"));
        // On Windows the default SIGTERM action ends the process the moment this
        // returns, and server.log is written by a logger thread -- drain it (bounded) so the line survives.
        (void)kaarne::flush_server_log(std::chrono::milliseconds(1000));
        request_daemon_stop(http_active ? reason : nullptr);
    }

    // What run_http_daemon registers
    // with Storage::set_hang_stop_handler for the length of run_http, so
    // the hang watchdog (Mcp::Server::run_hang_watchdog, kaarne_mcp — no
    // link to this file) can reach the same one "stop this daemon, and
    // say why" step every other stop source uses — and only when the
    // user enabled hang_exit_after_seconds (default off). run_http then
    // writes `stopped transport=http reason=hang`.
    void request_daemon_stop_for_hang(const char* reason)
    {
        request_daemon_stop(reason);
    }

#ifdef _WIN32
    // Crash diagnostics, SEH gap: SIGSEGV/SIGFPE
    // registered via std::signal() are NOT reliably delivered on Windows
    // for real hardware faults (access violation, stack overflow, divide
    // by zero) — MSVC's CRT only raises those signals when something calls
    // raise() explicitly; a genuine AV instead unwinds through Win32's own
    // Structured Exception Handling, which std::signal never sees. Before
    // this handler, that whole failure class was completely silent: no
    // crash.log line at all, the process just vanished. SetUnhandledExceptionFilter
    // is the actual hook for it — deliberately as primitive as
    // on_abort_signal above (just the raw exception code, no stack walk or
    // symbolication; that's the flagged v2 follow-up, not genuinely simple
    // to add here). Returning EXCEPTION_EXECUTE_HANDLER lets Windows
    // terminate the process afterward, same "log then die" contract as
    // the signal handlers.
    LONG WINAPI on_unhandled_seh(EXCEPTION_POINTERS* info)
    {
        char code_buf[64] = "unknown exception code";
        if (info != nullptr && info->ExceptionRecord != nullptr)
        {
            std::snprintf(code_buf, sizeof(code_buf), "exception code 0x%08lX", static_cast<unsigned long>(info->ExceptionRecord->ExceptionCode));
        }
        const std::string detail = std::string(code_buf) + kaarne::Diagnostics::crash_context_suffix();
        write_crash_line("SEH", detail.c_str());
        write_exception_stopped_line((std::string("source=SEH ") + code_buf).c_str());
        return EXCEPTION_EXECUTE_HANDLER;
    }

    // manual-reset event the main
    // thread signals once the http daemon's teardown (~Server, the final
    // drain + database close) has finished and its closing lines are in
    // server.log. on_console_ctrl blocks on it for CTRL_CLOSE/LOGOFF/
    // SHUTDOWN — see that function's comment for why it must. Created in
    // run_kaarne() before the handler is installed; never closed (the
    // process owns it until exit).
    HANDLE g_teardown_complete_event = nullptr;

    // Measured, not assumed (design note, scratch harness
    // under a real ConPTY close): once a CTRL_CLOSE handler RETURNS,
    // Windows terminates the process immediately (exit 0xC000013A, ~0 ms
    // later); while it has NOT returned, Windows waits 5.0 s (killed at
    // 5015 ms). The documented deadline for CTRL_LOGOFF/CTRL_SHUTDOWN is
    // at least as long. So: wait up to 3.5 s for the main thread's
    // teardown (1.5 s margin for our own timeout lines), and once it has
    // finished hold the handler to 4.5 s total so the main thread's own
    // CRT exit (exit code 0) wins the race rather than our return.
    constexpr DWORD kCtrlCloseTeardownBudgetMs = 3500;
    constexpr DWORD kCtrlCloseHoldMs = 4500;


    const char* console_ctrl_event_name(DWORD ctrl_type)
    {
        switch (ctrl_type)
        {
        case CTRL_C_EVENT:
            return "CTRL_C_EVENT";
        case CTRL_BREAK_EVENT:
            return "CTRL_BREAK_EVENT";
        case CTRL_CLOSE_EVENT:
            return "CTRL_CLOSE_EVENT";
        case CTRL_LOGOFF_EVENT:
            return "CTRL_LOGOFF_EVENT";
        case CTRL_SHUTDOWN_EVENT:
            return "CTRL_SHUTDOWN_EVENT";
        default:
            return "unknown";
        }
    }

    // The `reason=` value this console event gives the stopped line.
    const char* stop_reason_for_ctrl(DWORD ctrl_type)
    {
        switch (ctrl_type)
        {
        case CTRL_C_EVENT:
            return "ctrl-c";
        case CTRL_BREAK_EVENT:
            return "ctrl-break";
        case CTRL_CLOSE_EVENT:
            return "ctrl-close";
        case CTRL_LOGOFF_EVENT:
            return "logoff";
        case CTRL_SHUTDOWN_EVENT:
            return "system-shutdown";
        default:
            return "console-ctrl";
        }
    }

    // Runs on a NEW thread Windows spawns inside THIS process the instant a
    // console-ctrl event fires (documented SetConsoleCtrlHandler behavior)
    // — never the main thread, so logging/requesting a stop here can never
    // itself be what's blocked on whatever the main thread happens to be
    // doing.
    BOOL WINAPI on_console_ctrl(DWORD ctrl_type)
    {
        const bool http_active = g_http_transport_active.load();
        write_shutdown_log(
            std::string("console-ctrl-event type=") + console_ctrl_event_name(ctrl_type)
            + " transport=" + (http_active ? "http" : "stdio"));

        // The reason is recorded only for the http daemon
        // (the stdio path has no stopped line to attribute). First event
        // wins (Ctrl+C then a window close stays "ctrl-c"). See
        // request_daemon_stop for the record-then-stop order.
        request_daemon_stop(http_active ? stop_reason_for_ctrl(ctrl_type) : nullptr);

        if (http_active)
        {
            // request_stop() above just fired run_http's own std::
            // stop_callback SYNCHRONOUSLY, on THIS thread, which calls
            // httplib::Server::stop() — by the time this function returns,
            // the main thread's call to listen_after_bind() is already
            // unwinding, and it (not this handler) is what eventually
            // returns control to run_kaarne(), where ~Server() runs the
            // actual final drain + database close (Server.cpp) — entirely
            // on the main thread, after every other DB-touching thread has
            // been joined, exactly the required lock discipline.
            // Returning TRUE here tells Windows this
            // event is fully handled: for CTRL_C/CTRL_BREAK that suppresses
            // the default "terminate immediately" action entirely (main()'s
            // own return path is what actually exits the process, not this
            // handler); for CTRL_CLOSE/CTRL_LOGOFF/CTRL_SHUTDOWN, Windows
            // still enforces its own timeout regardless of this return
            // value, so this is a best-effort race against that clock, not
            // a guarantee.
            if (ctrl_type == CTRL_C_EVENT || ctrl_type == CTRL_BREAK_EVENT)
            {
                return TRUE;
            }

            // Returning TRUE
            // for CTRL_CLOSE/LOGOFF/SHUTDOWN is the documented "handled —
            // now terminate me" answer, and measurement confirmed Windows
            // kills the process the moment this handler returns (exit
            // 0xC000013A, main thread never even observed the stop). That
            // is exactly how the daemon logged console-ctrl-event
            // type=CTRL_CLOSE_EVENT and then nothing. The window Windows
            // grants is the time this handler thread spends NOT returning
            // — so block here while the main thread tears down.
            const std::uint64_t begin = kaarne::Platform::monotonic_ms();
            const DWORD waited = g_teardown_complete_event != nullptr
                ? WaitForSingleObject(g_teardown_complete_event, kCtrlCloseTeardownBudgetMs)
                : WAIT_FAILED;
            if (waited == WAIT_OBJECT_0)
            {
                // Teardown finished and its lines are written; the main
                // thread is on its way out of wmain. Don't race it with our
                // own return — hold until it exits normally or the hold
                // expires.
                const std::uint64_t elapsed = kaarne::Platform::monotonic_ms() - begin;
                if (elapsed < kCtrlCloseHoldMs)
                {
                    Sleep(static_cast<DWORD>(kCtrlCloseHoldMs - elapsed));
                }
                return TRUE;
            }

            // Out of time: Windows' deadline is ~1.5 s away regardless of
            // what we do. Leave the attributed record ourselves rather than
            // vanish. run_http normally wrote the stopped line long ago
            // (the listener stops in milliseconds) — then only the timeout
            // line is added, stating the teardown was cut short.
            const char* reason = kaarne::ShutdownTrail::stop_reason();
            if (reason == nullptr)
            {
                reason = stop_reason_for_ctrl(ctrl_type);
            }
            if (kaarne::ShutdownTrail::claim_stopped_line())
            {
                write_shutdown_log(std::string("stopped transport=http reason=") + reason + " teardown=incomplete");
            }
            write_shutdown_log(
                std::string("shutdown-timeout transport=http event=") + console_ctrl_event_name(ctrl_type) + " reason=" + reason
                + " waited_ms=" + std::to_string(kaarne::Platform::monotonic_ms() - begin)
                + " -- teardown did not finish inside the console-ctrl deadline; Windows terminates the process now");
            (void)kaarne::flush_server_log(std::chrono::milliseconds(1000)); // 3.5 s + 1 s < the 5 s deadline
            return TRUE;
        }

        // stdio transport: Server::run()'s std::getline(std::cin, ...)
        // (Server.cpp) has no `stop_token` parameter at all and no
        // portable way to be interrupted from another thread — the
        // request_stop() above is a genuine no-op for this process today.
        // Returning FALSE lets the next handler in the chain (down to
        // Windows' own default action) run exactly as it did before this
        // handler existed — this log line is the entire delta for stdio
        // kaarne.exe processes: a real trail where today there is none, not
        // a data-preserving flush. Giving run() its own stop_token and a
        // way to interrupt a blocked console read would close that gap for
        // real, but is a bigger, separate change than the run_http
        // stop_token plumbing main.cpp already has.
        return FALSE;
    }
#endif
} // namespace

namespace
{
    // A silent exit leaves a hole in server.log with no way to tell
    // when inside it the daemon actually died. A process killed by something it cannot
    // observe (TerminateProcess / taskkill /F / a job-object kill / power
    // loss) can never log its own death -- but a periodic line bounds it:
    // the gap between the last heartbeat and the next "started" is the
    // uncertainty. 60 s by default; KAARNE_HEARTBEAT_INTERVAL_SECONDS
    // (1..86400) overrides it, which is what lets a real-process test see
    // heartbeats in seconds. private_mb/handles are there because the
    // first theory for a silent exit is resource exhaustion -- a leak shows up
    // as a trend across heartbeats.
    [[nodiscard]] std::chrono::seconds heartbeat_interval_from_env()
    {
        constexpr std::chrono::seconds kDefault{60};
        const auto value = kaarne::brand_env("HEARTBEAT_INTERVAL_SECONDS");
        if (!value)
        {
            return kDefault;
        }
        long long seconds = 0;
        const auto result = std::from_chars(value->data(), value->data() + value->size(), seconds);
        if (result.ec != std::errc{} || result.ptr != value->data() + value->size() || seconds < 1 || seconds > 86400)
        {
            return kDefault;
        }
        return std::chrono::seconds{seconds};
    }

    [[nodiscard]] long long uptime_seconds(std::chrono::steady_clock::time_point started)
    {
        return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - started).count();
    }

    [[nodiscard]] std::string heartbeat_line(std::chrono::steady_clock::time_point started)
    {
        std::string line = "heartbeat transport=http";
#ifdef _WIN32
        line += " pid=" + std::to_string(GetCurrentProcessId());
#else
        line += " pid=" + std::to_string(getpid());
#endif
        line += " uptime=" + std::to_string(uptime_seconds(started)) + "s";
#ifdef _WIN32
        PROCESS_MEMORY_COUNTERS_EX counters{};
        if (K32GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&counters), sizeof(counters)))
        {
            line += " private_mb=" + std::to_string(counters.PrivateUsage / (1024 * 1024));
        }
        DWORD handles = 0;
        if (GetProcessHandleCount(GetCurrentProcess(), &handles))
        {
            line += " handles=" + std::to_string(handles);
        }
#endif
        line += kaarne::AsyncLog::heartbeat_fields(); // log_lines_per_s + log_dropped
        return line;
    }

    // Owns nothing but the log file: no Server, no database, no registry,
    // no mutex anyone else takes -- so it can neither block nor be blocked
    // by the daemon's own locks, and a wedged daemon still heartbeats
    // (which is the point: a heartbeat proves the PROCESS is alive; the
    // hang watchdog is what judges whether it is healthy).
    [[nodiscard]] std::jthread start_heartbeat(std::chrono::steady_clock::time_point started)
    {
        const auto interval = heartbeat_interval_from_env();
        return std::jthread([interval, started](std::stop_token stop) {
            std::mutex mutex;
            std::condition_variable_any wake;
            std::unique_lock lock(mutex);
            // The heartbeat is itself
            // a progress-tripwire slot — the hang watchdog alarms (and,
            // when enabled, stops the daemon) if it stops beating.
            kaarne::Storage::ScopedProgressSlot progress_slot(
                "heartbeat", std::chrono::duration_cast<std::chrono::milliseconds>(interval));
            // lock-free tick, published before
            // the log write so a stuck write shows up as a stale heartbeat.
            const auto interval_ms = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(interval).count());
            kaarne::FreezeSignals::heartbeat_tick(interval_ms);
            while (true)
            {
                // Returns early (and wakes immediately) on request_stop().
                wake.wait_for(lock, stop, interval, [] { return false; });
                if (stop.stop_requested())
                {
                    return;
                }
                progress_slot.tick();
                kaarne::FreezeSignals::heartbeat_tick(interval_ms);
                write_shutdown_log(heartbeat_line(started));
            }
        });
    }

    // Tells on_console_ctrl the teardown is done (no-op off Windows).
    void signal_teardown_complete()
    {
#ifdef _WIN32
        if (g_teardown_complete_event != nullptr)
        {
            SetEvent(g_teardown_complete_event);
        }
#endif
    }

    // A startup refusal on the http path: previously stderr only, which
    // for a daemon launched from a script/console nobody watches is as
    // good as nothing.
    int http_startup_failed(const std::string& detail)
    {
        if (kaarne::ShutdownTrail::claim_stopped_line())
        {
            write_shutdown_log("stopped transport=http reason=startup_error " + detail);
        }
        signal_teardown_complete();
        return 1;
    }

    // What a bound http daemon registers
    // so `kaarne --stop` / `kaarne --detach` can find it -- the named stop
    // event (and the thread waiting on it) plus <KAARNE_HOME>/daemon-process.json.
    // Every http daemon does this, foreground or detached, so --stop and
    // --detach's refusal cover a foreground daemon too.
    struct DaemonRegistration
    {
        kaarne::DaemonControl::StopCommandListener stop_listener;
        std::filesystem::path record_path;
        bool record_written = false;
        std::uint32_t pid = 0;
        std::uint64_t creation_time = 0;
        // The startup identity
        // self-check (DaemonControl::identity_self_check). Its own thread,
        // started once bound, so on_bound never waits on the network. It
        // touches no Server state, lock or registry: HTTP to our own public
        // /api/version, then one server.log line.
        std::jthread identity_check;

        // Runs on the main thread from run_http's on_bound, i.e. only once
        // the port is actually bound: a daemon that loses the bind race
        // never touches the record of the one that won it.
        void on_bound(int bound_port, const std::string& bind_address, bool detached)
        {
#ifdef _WIN32
            pid = GetCurrentProcessId();
#else
            pid = static_cast<std::uint32_t>(getpid());
#endif
            creation_time = kaarne::DaemonControl::current_process_creation_time();

            std::string note;
            // On both OSes. POSIX: no waiter (--stop sends SIGTERM, identity-checked); the
            // singleton lock records whose daemon this is.
            const std::string listen_error = stop_listener.start(
                bound_port,
                [bound_port] {
                    // The waiter thread: owns no Server lock, touches no
                    // registry -- logs, then the same stop path as a
                    // console event.
                    write_shutdown_log("stop-command-received transport=http port=" + std::to_string(bound_port));
                    request_daemon_stop("stop-command");
                },
                note,
                // A set stop event with no
                // fresh stop ticket in this daemon's own KAARNE_HOME -- logged, and
                // the daemon keeps running.
                [](const std::string& line) { write_shutdown_log(line); });
            const std::string event_name = kaarne::DaemonControl::stop_channel_name(bound_port);
            std::string line = listen_error.empty()
                ? "daemon-control transport=http stop_event=" + event_name + (note.empty() ? std::string() : " (" + note + ")")
                : "daemon-control transport=http stop_event=unavailable (" + listen_error + ")";

            record_path = kaarne::DaemonControl::daemon_record_path();
            const auto existing = kaarne::DaemonControl::read_daemon_record(record_path);
            if (existing && existing->pid != pid && kaarne::DaemonControl::record_process_is_live(*existing))
            {
                // Another LIVE daemon (another port, same KAARNE_HOME) owns
                // the record; overwriting it would lose that one's pid.
                line += " record=skipped (" + kaarne::utf8_string(record_path) + " names live pid " + std::to_string(existing->pid)
                    + " on port " + std::to_string(existing->port) + ")";
            }
            else
            {
                kaarne::DaemonControl::DaemonRecord record;
                record.pid = pid;
                record.port = bound_port;
                record.creation_time = creation_time;
                record.bind = bind_address;
                record.detached = detached;
                record.server_log = kaarne::shared_server_log_path();
                if (detached)
                {
                    record.stdout_log = kaarne::utf8_string(kaarne::DaemonControl::daemon_stdout_log_path());
                }
                if (const auto self_path = kaarne::Platform::self_exe(); !self_path.empty())
                {
                    record.exe = kaarne::utf8_string(self_path);
                }
                const std::time_t now = std::time(nullptr);
                std::tm utc{};
                char stamp[32] = "";
                if (kaarne::Platform::utc_tm(now, utc))
                {
                    std::strftime(stamp, sizeof(stamp), "%Y-%m-%dT%H:%M:%SZ", &utc);
                }
                record.started_at = stamp;
                kaarne::DaemonControl::capture_launch_context(record); // What --restart replays
                record_written = kaarne::DaemonControl::write_daemon_record(record_path, record);
                line += " record=" + std::string(record_written ? "" : "write-failed ") + kaarne::utf8_string(record_path)
                    + " pid=" + std::to_string(pid) + " detached=" + (detached ? "true" : "false");
            }
            write_shutdown_log(line);

            // Probed at the bind address; a wildcard bind is reached on
            // loopback (the --detach parent's probe_host rule).
            const std::string probe_host = (bind_address.empty() || bind_address == "0.0.0.0" || bind_address == "::"
                                               || bind_address == "[::]")
                ? std::string("127.0.0.1")
                : bind_address;
            const std::string bind = "http://" + bind_address + ":" + std::to_string(bound_port);
            identity_check = std::jthread([probe_host, bound_port, bind, own_pid = pid](std::stop_token stop) {
                // Give listen_after_bind() a moment to start accepting.
                // The probes would only queue in the backlog without it,
                // so this is latency, not correctness.
                std::mutex mutex;
                std::condition_variable_any wake;
                std::unique_lock lock(mutex);
                wake.wait_for(lock, stop, std::chrono::milliseconds(500), [] { return false; });
                if (stop.stop_requested())
                {
                    return;
                }
                const auto result = kaarne::DaemonControl::identity_self_check(
                    probe_host, bound_port, own_pid, 6, [&stop] { return stop.stop_requested(); });
                if (!stop.stop_requested())
                {
                    write_shutdown_log(kaarne::DaemonControl::identity_self_check_line(result, bind, own_pid));
                }
            });
        }

        // After run_http returned: no stop command can start a second stop
        // from here on, and the self-check (if still probing a listener
        // that is gone) finishes within one probe's timeout.
        void stop_listening()
        {
            stop_listener.stop();
            if (identity_check.joinable())
            {
                identity_check.request_stop();
                identity_check.join();
            }
        }

        // After ~Server, before shutdown-complete: once that line is
        // written, daemon-process.json no longer names this process.
        void remove_record()
        {
            if (record_written)
            {
                kaarne::DaemonControl::remove_daemon_record_if_owned(record_path, pid, creation_time);
                record_written = false;
            }
        }
    };

    // The http daemon's whole life, split out of run_kaarne
    // so the Server lives in a scope that ENDS before the closing
    // `shutdown-complete` line -- that line means "~Server's final drain
    // and database close actually finished", which a line written while
    // the Server local was still alive could not claim.
    // `detached` only says whether this is `--detach`'s relaunched child
    // (recorded in daemon-process.json); the lifecycle is identical.
    int run_http_daemon(int port, bool detached)
    {
        // Pin the parent process (Mcp/DaemonJobTrace.hpp): first thing, before anything can take time. The
        // daemon outlives whatever started it; it holds that process's pid number for its own lifetime, so no
        // stranger can ever stand as its parent in the process table. The outcome is on the startup line.
        (void)kaarne::pin_parent_process();

        // A `--detach --port N` child gets its port as an argument only; the startup line's
        // transport= and the dashboard duties read it from HTTP_PORT (DaemonControl.hpp, adopt_port_env).
        (void)kaarne::DaemonControl::adopt_port_env(port);

        // The data root, for the console, daemon-stdout.log and server.log.
        capture_crash_log_path();
        {
            const auto data_root = kaarne::resolve_data_root_from_env();
            std::cerr << kaarne::DaemonControl::kDataRootMarker << data_root.dir << " (source=" << data_root.source << ")" << std::endl;
            write_shutdown_log("data-root dir=" + data_root.dir + " source=" + data_root.source);
            if (const auto warning = kaarne::ignored_cwd_database_warning())
            {
                std::cerr << *warning << std::endl;
                write_shutdown_log(*warning);
            }
        }

        const auto started = std::chrono::steady_clock::now();
        const std::string bind_address = http_bind_address_from_env();
        int rc = 1;

        // KAARNE_LAN_SCOPE is
        // unset/full or mobile; anything else refuses to start, naming the
        // valid values -- before the port singleton or the database, so a
        // typo never yields a daemon serving the wrong scope.
        if (const auto lan_scope = kaarne::Mcp::parse_lan_scope(kaarne::brand_env("LAN_SCOPE")); !lan_scope)
        {
            std::cerr << "Kaarne: " << lan_scope.error() << std::endl;
            return http_startup_failed("stage=lan_scope");
        }

        // The configured storage backend is
        // resolved (env > config.json > default) and logged BEFORE the port
        // singleton and the database. An unknown backend, or postgres
        // (recognised, "not available in this build"), refuses to start
        // rather than silently running on sqlite.
        if (const auto storage_line = kaarne::Orchestrator::storage_startup_line(); storage_line)
        {
            write_shutdown_log(*storage_line);
        }
        else
        {
            std::cerr << "Kaarne: " << storage_line.error().message << std::endl;
            return http_startup_failed("stage=storage");
        }

        // One http daemon per port,
        // decided here, BEFORE Server::create opens the database. A loser
        // therefore never runs migrations or starts reapers against a DB
        // that another daemon is live on. daemon-process.json is advisory
        // only: a second daemon that reads it logs
        // `record=skipped` and keeps serving. Declared before
        // `registration` so it is released AFTER the stop event closes
        // (reverse destruction order): a successor that wins the singleton
        // can never find this daemon's event still live. Foreground and
        // --detached-child daemons alike.
        kaarne::DaemonControl::PortSingleton singleton;
        {
            std::string singleton_error;
            const auto state = singleton.acquire(port, singleton_error);
            if (state == kaarne::DaemonControl::PortSingleton::State::held_elsewhere)
            {
#ifdef _WIN32
                const auto self_pid = static_cast<std::uint32_t>(GetCurrentProcessId());
#else
                const auto self_pid = static_cast<std::uint32_t>(getpid());
#endif
                const std::string line =
                    kaarne::DaemonControl::singleton_exit_line(port, kaarne::DaemonControl::port_owner_pid(port, self_pid));
                std::cerr << "Kaarne: " << line << std::endl;
                write_shutdown_log(line);
                if (kaarne::ShutdownTrail::claim_stopped_line())
                {
                    write_shutdown_log("stopped transport=http reason=singleton pid=" + std::to_string(self_pid)
                        + " port=" + std::to_string(port));
                }
                signal_teardown_complete();
                return kaarne::DaemonControl::kExitSingleton;
            }
            if (state == kaarne::DaemonControl::PortSingleton::State::error)
            {
                // Not fatal: the exclusive bind (HttpServer.cpp) still
                // refuses a second listener on this port.
                write_shutdown_log("daemon-singleton: unavailable (" + singleton_error + ") port=" + std::to_string(port)
                    + " -- continuing; the exclusive bind still refuses a second listener");
            }
        }
        // This daemon owns the port -- roll
        // logs/recent/ into logs/<date>.log. Fire-and-forget: the logger
        // thread runs it in queue order and ONLY if no other Kaarne process
        // holds the log (the presence lock, AsyncLog.hpp); its outcome is one
        // `log-rollup ...` line.
        kaarne::AsyncLog::request_startup_rollup();

        // Outlives the Server scope below: its destructor (at return, after
        // shutdown-complete) closes the stop event, the last trace of this
        // daemon a pid-less `kaarne --stop` waits to see disappear.
        DaemonRegistration registration;
        const auto on_bound = [&](int bound_port) { registration.on_bound(bound_port, bind_address, detached); };
        {
            auto server = kaarne::Mcp::Server::create();
            if (!server)
            {
                // See the stdio path's identical
                // message in run_kaarne.
                std::cerr << "Kaarne: " << server.error().message << std::endl;
                return http_startup_failed("stage=create");
            }

            // The rule: "refuse non-loopback binding unless a
            // principal exists." Auth is unconditionally required on every
            // /mcp call regardless (HttpServer.cpp), so this isn't the
            // primary security boundary — it's a foot-gun check: a database
            // with zero active principals bound to a LAN interface is
            // pointless (nobody could authenticate to it either way) and
            // almost certainly means whoever set KAARNE_HTTP_BIND forgot to
            // run --add-principal first, not that they intended an
            // unreachable-by-design service to sit on the network anyway.
            if (!kaarne::is_loopback_address(bind_address))
            {
                auto has_principal = server->has_active_principal();
                if (!has_principal)
                {
                    std::cerr << "Kaarne: could not check for an active principal: " << has_principal.error().message << std::endl;
                    return http_startup_failed("stage=principal_check");
                }
                if (!*has_principal)
                {
                    std::cerr << "Kaarne: refusing to bind \"" << bind_address
                               << "\" (not loopback) — no active principal exists yet. Run `" + kaarne::Brand::brand_command("--add-principal <slug> --admin` first.")
                               << std::endl;
                    return http_startup_failed("stage=non_loopback_refused");
                }
            }

            // Once bound (DaemonControl.hpp), the previous daemon's unexpected death (the
            // witness's last daemon-ended line, stopRequestSeen=no) becomes ONE Inbox thread. The log is read here (file
            // I/O, before listening); the thread is posted to the writer thread, so serving never waits on the database.
            // The writer job touches message_thread / mailbox / thread_participant and daemon-control.log only.
            const auto on_bound_and_report = [&](int bound_port) {
                on_bound(bound_port);
                const auto log = kaarne::DaemonControl::control_log_path();
                auto notice = kaarne::DaemonControl::unexpected_death_notice_at_startup(
                    log, registration.pid, registration.creation_time, bound_port, std::chrono::system_clock::now());
                if (!notice)
                {
                    return;
                }
                write_shutdown_log("daemon-death-found pid=" + std::to_string(notice->death.pid) + " diedAt=" + notice->death.died_at
                    + " exitCode=" + notice->death.exit_code + " -- posting one Inbox thread");
                server->write_queue().post(
                    [notice = std::move(*notice), log, own_pid = registration.pid](kaarne::Storage::Database& db) -> std::expected<bool, kaarne::Error> {
                        auto told = kaarne::DaemonControl::post_unexpected_death_notice(db, notice, log, own_pid);
                        if (!told)
                        {
                            return std::unexpected(kaarne::Error{.code = 0, .message = told.error()});
                        }
                        return *told;
                    },
                    [](const kaarne::Error& error) { write_shutdown_log("daemon-death-report-failed error=" + error.message); });
            };
#ifdef _WIN32
            // Flips on_console_ctrl's own transport read —
            // must happen before run_http actually starts blocking in
            // listen_after_bind(), not after, or a ctrl event arriving
            // early in that window would see the stdio (FALSE-returning)
            // branch instead.
            g_http_transport_active.store(true);
            auto heartbeat = start_heartbeat(started);
            kaarne::Storage::set_hang_stop_handler(&request_daemon_stop_for_hang);
            rc = server->run_http(bind_address, port, g_shutdown_stop_source.get_token(), on_bound_and_report);
#else
            g_http_transport_active.store(true);
            auto heartbeat = start_heartbeat(started);
            kaarne::Storage::set_hang_stop_handler(&request_daemon_stop_for_hang);
            // The hang handler above stops the daemon through this token; no
            // POSIX signal handler feeds it yet, only the hang watchdog.
            rc = server->run_http(bind_address, port, g_shutdown_stop_source.get_token(), on_bound_and_report);
#endif
            kaarne::Storage::set_hang_stop_handler(nullptr);
            registration.stop_listening();
            // Stopped the moment run_http returns (its stopped line is
            // already written), before the teardown: a heartbeat means
            // "still serving". A beat already in flight can still land
            // just after the stopped line -- harmless, and not worth a
            // lock between the two.
            heartbeat.request_stop();
            heartbeat.join();
        } // ~Server: final drain + database close (Server.cpp)

        registration.remove_record();

        // run_http writes the stopped line on every return path it has;
        // this only catches a path added later that forgets to.
        const char* reason = kaarne::ShutdownTrail::stop_reason();
        if (kaarne::ShutdownTrail::claim_stopped_line())
        {
            write_shutdown_log(std::string("stopped transport=http reason=") + (reason != nullptr ? reason : "unknown"));
        }
        // The stopped line above carries the reason (including run_http's
        // own clean_shutdown/listen_error/bind_error); this one repeats a
        // console-recorded reason only, never a guessed one.
        write_shutdown_log(
            std::string("shutdown-complete transport=http") + (reason != nullptr ? std::string(" reason=") + reason : std::string())
            + " exit_code=" + std::to_string(rc) + " uptime=" + std::to_string(uptime_seconds(started)) + "s");
        signal_teardown_complete();
        return rc;
    }

    // The shared body: everything past argv normalization. Two real entry
    // points below feed it (wmain on Windows via a lossless UTF-16 ->
    // UTF-8 conversion, plain main() everywhere else where argv already
    // arrives as UTF-8) rather than duplicating this logic per platform.
    int run_kaarne(std::vector<std::string> args)
    {
        // Before anything else, in every build flavour and every command,
        // no C runtime / Windows error dialog can block this process (Platform/Signals.hpp). A daemon
        // drain thread that called abort() holding dispatch_mutex would otherwise wait on the Debug CRT's message box.
        // Note: on MSVC std::set_terminate below is PER THREAD -- it covers only this main thread; a worker thread's
        // uncaught exception reaches abort() directly, and the SIGABRT handler (process-wide) leaves its crash.log line.
        kaarne::Platform::suppress_crash_dialogs();
#ifdef _WIN32
        // The very
        // first thing this process does, before std::set_terminate/signal
        // handler installation and long before any other thread could
        // exist — sets NoDefaultCurrentDirectoryInExePath exactly once and
        // takes the ONE environment snapshot every spawned agent child's
        // environment block is built from thereafter (see
        // EnvironmentSnapshot.hpp's own header comment for the full
        // stripped-environment failure this closes). Idempotent
        // (std::call_once) — a test binary or admin subcommand that never
        // reaches this exact line still gets the identical guarantee the
        // first time anything else in this process calls
        // EnvironmentSnapshot::ensure_initialized()/snapshot_entries()
        // itself; this call is here purely so the REAL production process
        // does it as early as the documented design intent asks for.
        kaarne::Orchestrator::EnvironmentSnapshot::ensure_initialized();
#endif

        std::set_terminate(on_terminate);
        std::signal(SIGABRT, on_abort_signal);
#ifdef _WIN32
        // The real hook for hardware faults on this platform — see
        // on_unhandled_seh's own comment for why std::signal(SIGSEGV, ...)
        // would be a no-op here.
        SetUnhandledExceptionFilter(on_unhandled_seh);
        // Installed unconditionally,
        // alongside the SIGABRT/terminate/SEH handlers above — see
        // on_console_ctrl's own comment for why it behaves differently
        // depending on which transport ends up running below (this is the
        // one call site early enough to cover EITHER path; which one it
        // actually is isn't known yet at this exact line).
        g_teardown_complete_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        SetConsoleCtrlHandler(on_console_ctrl, TRUE);
#endif
        // POSIX SIGTERM/SIGINT/SIGHUP -> the same stop
        // source, and SIGPIPE ignored. Honest no-ops on Windows (console
        // control events are handled above).
        kaarne::Platform::ignore_sigpipe();
        kaarne::Platform::install_termination_handlers(&on_termination_signal);

        // Every argument is a
        // command (or a command's own argument) handled by kaarne::Cli -- the
        // table, priorities, admin-principal precondition and usage text live
        // in src/kaarne/Cli/. Checked before any storage, listener or thread
        // is touched. Only an EMPTY argv reaches the daemon start below; an
        // unknown flag or bare word is refused there (usage on stderr, exit 2).
        // --detached-child comes back through
        // run_http_daemon, whose lifecycle stays here with the console-ctrl
        // and teardown wiring it shares.
        if (!args.empty())
        {
            // `kaarne model-host run` stops on the
            // same console-ctrl / termination-signal stop source.
            kaarne::ModelHost::set_process_stop_token(g_shutdown_stop_source.get_token());
            // Not for the detached child: run_http_daemon does this after it
            // attached the daemon log, and the first brand_env read of a name is the one that warns about it.
            if (std::find(args.begin(), args.end(), kaarne::DaemonControl::kDetachedChildFlag) == args.end())
            {
                capture_crash_log_path();
                if (std::find(args.begin(), args.end(), kaarne::DaemonControl::kDetachFlag) != args.end())
                {
                    const auto data_root = kaarne::resolve_data_root_from_env();
                    std::cout << kaarne::DaemonControl::kDataRootMarker << data_root.dir << " (source=" << data_root.source << ")" << std::endl;
                }
                if (const auto warning = kaarne::ignored_cwd_database_warning())
                {
                    std::cerr << *warning << std::endl;
                }
            }
            return kaarne::Cli::run_command_line(args,
                kaarne::Cli::DaemonHooks{
                    .run_detached_http_daemon = [](int port) { return run_http_daemon(port, true); },
                    .write_server_log_line = [](const std::string& line) { write_shutdown_log(line); },
                });
        }

        // The port is read BEFORE create() now (a pure env
        // read), so an http daemon that fails to start is attributed in
        // server.log too -- see run_http_daemon.
        if (const auto port = http_port_from_env())
        {
            return run_http_daemon(*port, false);
        }

        // stdout is the MCP channel here.
        capture_crash_log_path();
        if (const auto warning = kaarne::ignored_cwd_database_warning())
        {
            std::cerr << *warning << std::endl;
        }

        // Same resolve / log / refuse as the http
        // path (stdout is the MCP channel here, so the refusal is stderr only).
        if (const auto storage_line = kaarne::Orchestrator::storage_startup_line(); storage_line)
        {
            write_shutdown_log(*storage_line);
        }
        else
        {
            std::cerr << "Kaarne: " << storage_line.error().message << std::endl;
            return 1;
        }

        auto server = kaarne::Mcp::Server::create();
        if (!server)
        {
            // This must always print —
            // including the carefully-worded WAL-on-network-share refusal
            // ("the database must live on genuinely local
            // storage..."), whose entire purpose is to be read by whoever hits
            // it. A startup failure with a silent exit 1 is worse than no
            // check at all.
            std::cerr << "Kaarne: " << server.error().message << std::endl;
            return 1;
        }

        return server->run();
    }
} // namespace

#ifdef _WIN32
// Windows CRT startup hands wmain real UTF-16 argv, bypassing the ANSI
// codepage entirely — main(int, char**) below never sees this path on
// Windows at all (the CRT dispatches to whichever of main/wmain is
// defined; both existing is fine, exactly one runs).
int wmain(int argc, wchar_t** argv)
{
    std::vector<std::string> args;
    args.reserve(argc > 1 ? static_cast<std::size_t>(argc - 1) : 0);
    for (int i = 1; i < argc; ++i)
    {
        args.push_back(kaarne::utf8_string(std::filesystem::path(argv[i])));
    }
    return run_kaarne(std::move(args));
}
#else
int main(int argc, char** argv)
{
    std::vector<std::string> args(argv + (argc > 0 ? 1 : 0), argv + argc);
    return run_kaarne(std::move(args));
}
#endif
