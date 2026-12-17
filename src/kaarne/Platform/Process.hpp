// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// Platform::Process, part 1 -- CommandSpec.
//
// A child process is described ONCE, as an argv, independent of the OS: the program, its arguments, the
// working directory, environment changes and the stdio mode. Each OS turns it into what its own process
// creation takes:
//   * Windows: one command-line string for CreateProcessW (render_windows_command_line). Windows quoting is
//     done here and nowhere else.
//   * POSIX:   an argv vector for execve/posix_spawn (posix_argv).
// The spawn itself (pipes, containment, identity) is still Orchestrator::AgentProcess; its CommandSpec entry
// renders with native_command_line() and calls the existing spawn. A POSIX spawn is still a stub.
//
// Byte-for-byte compatibility. Before this type existed the code base quoted command lines by hand in five
// helpers that use FOUR different conventions (src/kaarne/Platform/COMMANDSPEC.md has the inventory). A call
// site that moves onto CommandSpec must keep producing exactly the bytes it produced before, so the legacy
// conventions exist here as WindowsQuoting values. They are debt: only `argv` is right for an arbitrary
// argument; the others are kept so that a migration is a pure refactor, and are meant to be retired call
// site by call site, each with its own behaviour change and test.
//
// Pure functions only in this header's portable part (CommandLine.cpp): no OS call, no Win32 identifier, so
// the golden tests (tests/command_spec_test.cpp) compile and run on every OS.

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace kaarne::Platform
{
    // How the Windows renderer writes one argument into the command line. Ignored on POSIX (an argv needs
    // no quoting).
    enum class WindowsQuoting : std::uint8_t
    {
        // CommandLineToArgvW-exact (the MS-documented algorithm): left bare unless empty or containing space,
        // \t, \n, \v or "; otherwise wrapped in quotes, N backslashes before a quote become 2N+1, N trailing
        // backslashes become 2N. Round-trips every string. Same as the old DaemonControl quote_windows_arg
        // and ClaudeHarness quote_arg_fully.
        argv,
        // LEGACY (old Worktree.cpp / ToolsBuild.cpp quote_arg): wrapped when empty or containing space, \t or
        // "; each " becomes \"; backslashes are never doubled. Wrong for a backslash before a quote (ToolsGit's
        // prepare_for_run_git_quoting pre-doubles those) and for \n / \v.
        escape_quotes,
        // LEGACY (old ClaudeHarness quote_if_needed): wrapped in bare quotes when containing space, \t or ";
        // nothing is escaped; an empty argument stays empty (it vanishes from the argv).
        wrap_if_needed,
        // LEGACY: always wrapped in bare quotes, nothing escaped (Codex `-c "key=value"`, Terminal's
        // `wt -d "<dir>"`, the interrupt helper and vswhere paths).
        always_wrap,
        // Written exactly as given (a fixed fragment that is already a valid command-line piece).
        verbatim,
    };

    // One argv element. Implicitly constructible from text so `spec.args = {"status", "--porcelain"}` reads
    // naturally; `windows_quoting` overrides the spec-wide default for this element only.
    struct CommandArg
    {
        std::string value;
        std::optional<WindowsQuoting> windows_quoting;

        CommandArg() = default;
        CommandArg(const char* text) : value(text) {}                    // NOLINT(google-explicit-constructor)
        CommandArg(std::string text) : value(std::move(text)) {}         // NOLINT(google-explicit-constructor)
        CommandArg(std::string text, WindowsQuoting quoting) : value(std::move(text)), windows_quoting(quoting) {}
    };

    // What runs the program.
    enum class CommandHost : std::uint8_t
    {
        // The program itself (both OSes).
        direct,
        // A launcher script run by the platform's script interpreter (the build tool's kaarne-build.bat/.sh).
        // Windows: `cmd.exe /c "<line>"` -- the extra pair of quotes around the WHOLE line is cmd.exe's own
        // rule for a quoted first token followed by arguments. POSIX: `/bin/sh <program> <args...>`.
        script,
        // A program Windows can only start through cmd.exe (an npm `.cmd` shim such as codex.cmd).
        // Windows: `cmd.exe /d /s /c "<line>"`. POSIX: the program directly.
        windows_cmd_shim,
        // `program.value` is one complete command line taken from configuration (build.json's `test`), not a
        // program name; any args are appended after it. Windows: the line verbatim, args rendered and
        // appended (CreateProcessW parses it, no shell). POSIX: `/bin/sh -c "<line> <sh-quoted args>"`.
        command_line,
    };

    // The scheduling priority the child (and, by OS inheritance, everything it starts) runs at.
    // The build tool's browser-scope webtest launch asks for
    // below_normal so a headless-browser run never starves the desktop. Windows: BELOW_NORMAL_PRIORITY_CLASS
    // on CreateProcessW (a child of a below-normal process inherits that class when it names none itself).
    // POSIX: not applied yet -- the child runs at the caller's own niceness.
    enum class ProcessPriority : std::uint8_t
    {
        normal,
        below_normal,
    };

    // A commit limit on the child's whole tree: single node.exe test processes have committed 103-167 GB
    // each (off the JS heap, about 2 GB/s) until the machine ran out of commit. Windows: the spawn's own Job Object gets JOB_OBJECT_LIMIT_PROCESS_MEMORY
    // (`process_bytes`, every process in the tree, nested jobs included) and/or JOB_OBJECT_LIMIT_JOB_MEMORY
    // (`job_bytes`, the tree's sum); an allocation past either fails, and the hit is reported through
    // AgentProcess::memory_usage(). Only the build tool's web test steps ask for one. 0 = no limit; both 0
    // (the default) = no limit set and no completion port: the spawn every caller had before.
    // POSIX: not applied (AgentProcess::memory_usage() says unsupported).
    struct ProcessMemoryLimit
    {
        std::uint64_t process_bytes = 0;
        std::uint64_t job_bytes = 0;

        [[nodiscard]] bool any() const { return process_bytes != 0 || job_bytes != 0; }
        [[nodiscard]] bool operator==(const ProcessMemoryLimit&) const = default;
    };

    struct CommandSpec
    {
        CommandArg program;
        std::vector<CommandArg> args;
        CommandHost host = CommandHost::direct;
        // Default Windows quoting for `program` and every arg that does not carry its own.
        WindowsQuoting windows_quoting = WindowsQuoting::argv;
        // A `&&` chain: further invocations (each element = program followed by its args, quoted like the
        // first) that run only when the previous one exited 0 -- the build tool's `configure && build &&
        // test`. Only meaningful with host == script; the renderers ignore it for every other host.
        std::vector<std::vector<CommandArg>> and_then;

        // Where the child starts. Empty = the caller's own current directory.
        std::filesystem::path cwd;
        // Name/value pairs applied over the inherited (scrubbed) environment, and names removed from it --
        // the same contract as AgentProcess::spawn's env_overrides / env_removals.
        std::vector<std::pair<std::string, std::string>> env_overrides;
        std::vector<std::string> env_removals;
        // stderr captured separately (AgentProcess::read_error) instead of merged into stdout.
        bool separate_stderr = false;
        // normal = no priority-class flag at all (byte-for-byte the spawn every caller had before).
        ProcessPriority priority = ProcessPriority::normal;
        // None (the default) = no limit at all, byte-for-byte the spawn before.
        ProcessMemoryLimit memory_limit;
        // Windows only -- "<window station>\<desktop>" (UTF-8) the child starts
        // on (STARTUPINFO lpDesktop); empty = inherit the caller's (every caller before this field). Read today by
        // DetachedChild::launch (the agent host). POSIX ignores it.
        std::string desktop;

        // A spec for a configured full command line (host = command_line).
        [[nodiscard]] static CommandSpec from_command_line(std::string line)
        {
            CommandSpec spec;
            spec.program = CommandArg(std::move(line), WindowsQuoting::verbatim);
            spec.host = CommandHost::command_line;
            return spec;
        }
    };

    // --- portable, pure (CommandLine.cpp) ---------------------------------------------------------------

    // One argument quoted per `style` for a Windows command line.
    [[nodiscard]] std::string quote_windows_arg(std::string_view arg, WindowsQuoting style);

    // The single command-line string CreateProcessW receives for `spec` on Windows.
    [[nodiscard]] std::string render_windows_command_line(const CommandSpec& spec);

    // The argv a Windows program receives for `line` (the MS C runtime /
    // CommandLineToArgvW rules): argv[0] runs to the next quote when quoted, else to the first blank, with no
    // escapes; after it, blanks (space, tab) separate, 2N backslashes + `"` -> N backslashes and the quote
    // toggles, 2N+1 backslashes + `"` -> N backslashes and a literal quote, other backslashes are literal,
    // `""` inside quotes is one literal quote (UCRT). The inverse of WindowsQuoting::argv:
    // split_windows_command_line(render_windows_command_line(spec)) gives back program + args for a direct
    // spec quoted with `argv`. Pure; used to turn a configured command line into an argv for the proxy wire.
    [[nodiscard]] std::vector<std::string> split_windows_command_line(std::string_view line);

    // One word quoted for /bin/sh: bare when it consists only of characters the shell never interprets,
    // else wrapped in single quotes ('\'' for an embedded single quote). Empty -> ''.
    [[nodiscard]] std::string quote_posix_sh_word(std::string_view word);

    // The argv execve/posix_spawn receives for `spec` on POSIX (argv[0] first).
    [[nodiscard]] std::vector<std::string> posix_argv(const CommandSpec& spec);

    // --- backend (Platform/win32/Process.cpp, Platform/posix/Process.cpp) -----------------------------------

    // `spec` as the one printable string this OS's process creation is driven by: Windows = the
    // CreateProcessW command line (render_windows_command_line); POSIX = posix_argv joined with sh quoting
    // (for logs and the legacy string spawn path; a POSIX spawn takes posix_argv itself).
    [[nodiscard]] std::string native_command_line(const CommandSpec& spec);

    // A CommandHost::command_line spec (one configured command line) as the argv that
    // runs it on this OS with no further host: Windows = split_windows_command_line of the rendered line (what
    // CreateProcessW's child would have parsed); POSIX = posix_argv (`/bin/sh -c "<line> <args>"`).
    [[nodiscard]] std::vector<std::string> command_line_argv(const CommandSpec& spec);

    // A user-configured shell command line (storage.backup.command) run
    // through this OS's shell, so redirections, `&&`, variables etc. mean what the user wrote. Windows:
    // `cmd.exe /d /s /c "<line>"` (/s strips exactly the outer quote pair); POSIX: `/bin/sh -c "<line>"`.
    [[nodiscard]] CommandSpec shell_command(std::string line);

    // --- job memory limit (Platform/win32|posix/Process.cpp) -----
    // `job` is a native job object handle passed opaquely (Windows: the HANDLE AgentProcess::spawn created with
    // CreateJobObjectW). Windows: sets ProcessMemoryLimit / JobMemoryLimit (JOB_OBJECT_LIMIT_PROCESS_MEMORY /
    // JOB_OBJECT_LIMIT_JOB_MEMORY, 0 = that one unset) and associates a fresh I/O completion port, returned in
    // `port` (the caller owns it: close_job_memory_port), so every limit hit arrives as a message naming the
    // pid. Returns "" when done, else what failed (`port` may still hold a port to close). Measured on
    // Windows 11: the per-process limit is exact; the job-wide limit lets the tree pass by up to
    // one allocation before it refuses. POSIX: not supported -- returns that sentence, sets nothing.
    [[nodiscard]] std::string apply_job_memory_limit(void* job, const ProcessMemoryLimit& limit, void*& port);

    // One limit hit: `job_wide` = the tree's limit, else the per-process one; `pid` = the refused process.
    struct JobMemoryLimitMessage
    {
        bool job_wide = false;
        long long pid = 0;
    };
    // Appends every limit message waiting on `port` to `out`; never blocks (other job messages are dropped).
    // A null port, or POSIX: nothing.
    void drain_job_memory_limit_messages(void* port, std::vector<JobMemoryLimitMessage>& out);

    // The job's commit record: the highest commit of any one process ever in it, the highest commit of the
    // whole tree (both kept by the kernel whether or not a limit is set), and the limits set on it (read back:
    // 0 = not set). `ok` false = not read (POSIX, a null job, a failed query).
    struct JobMemoryReadout
    {
        bool ok = false;
        std::uint64_t peak_process_bytes = 0;
        std::uint64_t peak_job_bytes = 0;
        ProcessMemoryLimit limit;
    };
    [[nodiscard]] JobMemoryReadout read_job_memory(void* job);

    // Closes a port apply_job_memory_limit returned (null: nothing).
    void close_job_memory_port(void* port);
} // namespace kaarne::Platform
