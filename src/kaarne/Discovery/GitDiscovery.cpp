// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Discovery/GitDiscovery.hpp"

#include "kaarne/Utf8Path.hpp"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <Windows.h>

#include "kaarne/LogPath.hpp" // run_process's one timeout line
#include "kaarne/Platform/win32/ChildStdio.hpp"
#include "kaarne/Orchestrator/EnvironmentSnapshot.hpp" // The once-only NoDefaultCurrentDirectoryInExePath set this file used to repeat per spawn
#else
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

// POSIX declares this in <unistd.h> on some platforms but glibc leaves it
// out of the header entirely (a long-standing glibc quirk) — declaring it
// here, at global/file scope, is the standard workaround. It must NOT be
// declared inside the anonymous namespace below: that would create an
// unrelated kaarne::Discovery::(anonymous)::environ with no definition,
// which is exactly the link error this file had before this comment
// existed (undefined reference to a mis-scoped symbol, not the real libc
// one).
extern char** environ;
#endif

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <fstream>
#include <string>
#include <vector>

namespace kaarne::Discovery
{
    namespace
    {
#ifdef _WIN32
        // Runs a fixed, literal command line (never built from untrusted
        // input — see GitDiscovery.hpp) with its working directory set to
        // `working_dir`. No shell is involved: CreateProcessW launches the
        // executable directly and resolves it against PATH itself the same
        // way typing a bare command name at a prompt would, but nothing in
        // `working_dir` is ever parsed as command syntax — it's passed via
        // the dedicated lpCurrentDirectory parameter, a plain string the
        // OS uses as-is. Returns nullopt if the process couldn't even be
        // started (e.g. git isn't installed).
        [[nodiscard]] std::optional<std::pair<int, std::string>> run_process(
            const wchar_t* command_line_literal,
            const std::filesystem::path& working_dir)
        {
            SECURITY_ATTRIBUTES pipe_attributes{};
            pipe_attributes.nLength = sizeof(pipe_attributes);
            pipe_attributes.bInheritHandle = TRUE;

            // 1 MiB, not the ~4 KiB default -- the bounded read
            // below polls (it never blocks in ReadFile), so the pipe buffer is
            // what keeps a large `git ls-files` streaming between polls.
            constexpr std::uint32_t kPipeBufferBytes = 1024 * 1024;
            HANDLE read_pipe = nullptr;
            HANDLE write_pipe = nullptr;
            if (!CreatePipe(&read_pipe, &write_pipe, &pipe_attributes, kPipeBufferBytes))
            {
                return std::nullopt;
            }
            // Only the write end should be inherited by the child — an
            // inherited read end would keep the pipe open even after the
            // child exits.
            SetHandleInformation(read_pipe, HANDLE_FLAG_INHERIT, 0);

            // git inherits exactly its
            // stdout/stderr write end -- PROC_THREAD_ATTRIBUTE_HANDLE_LIST, not
            // every inheritable handle this process holds right now (another
            // thread's pipe ends included). A list that could not be built
            // means no spawn at all (`started` false below).
            Platform::Win32::InheritOnlyStartup startup(nullptr, write_pipe, write_pipe);

            PROCESS_INFORMATION process_info{};

            // With lpApplicationName == nullptr below,
            // Windows' legacy search order for resolving "git" from
            // lpCommandLine's first token includes lpCurrentDirectory —
            // i.e. `working_dir`, the very repo being indexed — BEFORE
            // PATH. A hostile repo shipping its own `git.exe` at its root
            // would get executed instead of the real one. Setting this
            // variable in the CALLING process's own environment (checked
            // by CreateProcessW itself, not inherited by the child) removes
            // the current directory from that search — documented Win32
            // behavior, no new dependency.
            //
            // This used
            // to call SetEnvironmentVariableW directly, right here, on
            // every single git subprocess spawn — one of three unsynchronized
            // per-call sites (alongside ProcessSupervisor.cpp's own
            // AgentProcess::spawn and Terminal.cpp) whose concurrent
            // mutation/read of the ONE process-wide Windows environment
            // block was the actual mechanism behind a stripped-environment
            // failure. EnvironmentSnapshot::
            // ensure_initialized() performs the identical
            // SetEnvironmentVariableW call, but only ONCE per process
            // (std::call_once) no matter how many times/threads call this —
            // idempotent and safe to call on every git spawn exactly like
            // this used to, just no longer a repeated live mutation.
            kaarne::Orchestrator::EnvironmentSnapshot::ensure_initialized();

            // CreateProcessW may write into lpCommandLine in place, so it
            // must be a mutable buffer, not a string literal pointer.
            std::vector<wchar_t> command_line_buffer(command_line_literal, command_line_literal + wcslen(command_line_literal) + 1);

            const BOOL started = startup.ok() && CreateProcessW(
                nullptr, // lpApplicationName — resolved from lpCommandLine's first token via PATH, same as a bare command name
                command_line_buffer.data(),
                nullptr, nullptr, // process/thread security attributes
                startup.inherit_handles(), // TRUE: the child inherits the write pipe -- and only it (the handle list)
                CREATE_NO_WINDOW | startup.creation_flags(),
                nullptr, // environment — inherit the parent's
                working_dir.c_str(),
                startup.startup_info(),
                &process_info);

            CloseHandle(write_pipe); // the parent's copy of the write end; the child has its own

            if (!started)
            {
                CloseHandle(read_pipe);
                return std::nullopt;
            }

            // A BOUNDED read. This used to
            // ReadFile until EOF, then wait INFINITE -- and EOF only comes once
            // EVERY holder of the write end has closed it. A process that took
            // a copy (an agent spawned by another thread inside this function's
            // CreatePipe..CloseHandle window, before spawns carried a handle
            // list; or anything git itself leaves running) kept the daemon's
            // drain thread in ReadFile for hours.
            // read_until_exit drains what is available, waits on the PROCESS,
            // and stops once git has exited -- never waiting for EOF. A 60 s
            // overall bound ends a git that never exits (terminated through our
            // own handle): one server.log line, nullopt.
            constexpr auto kOverallTimeout = std::chrono::seconds(60);
            std::string output;
            const auto outcome = Platform::Win32::read_until_exit(read_pipe, process_info.hProcess, kOverallTimeout, output);
            CloseHandle(read_pipe);

            DWORD exit_code = 1;
            GetExitCodeProcess(process_info.hProcess, &exit_code);
            const auto pid = process_info.dwProcessId;
            CloseHandle(process_info.hProcess);
            CloseHandle(process_info.hThread);

            if (outcome != Platform::Win32::ChildReadOutcome::exited)
            {
                kaarne::append_server_log_line("git-discovery run_process "
                    + std::string(outcome == Platform::Win32::ChildReadOutcome::timed_out ? "timeout" : "wait-failed")
                    + " pid=" + std::to_string(pid)
                    + " timeoutMs=" + std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(kOverallTimeout).count())
                    + " outputBytes=" + std::to_string(output.size()) + " cwd=" + utf8_string(working_dir)
                    + " cmd=" + utf8_string(std::filesystem::path(command_line_literal)) + " -- terminated, nullopt");
                return std::nullopt;
            }
            return std::make_pair(static_cast<int>(exit_code), std::move(output));
        }
#else
        // Runs a fixed argv (never shell-interpreted — nothing in it,
        // including a caller-supplied directory, is ever parsed as command
        // syntax, matching the Windows run_process's guarantee above) via
        // posix_spawnp, capturing combined stdout+stderr through a pipe.
        //
        // posix_spawn rather than fork()+exec, deliberately: fork() in a
        // process that may have other threads running (Threadix, whenever
        // KAARNE_ENABLE_THREADING is on) is fragile — only async-signal-safe
        // calls are valid in the child between fork and exec, and another
        // thread's held lock (e.g. inside malloc) can deadlock the child
        // forever. posix_spawn describes the child's file actions
        // declaratively and applies them without running arbitrary
        // application code in a forked child, so that risk doesn't exist
        // here. Returns nullopt if the process couldn't even be started
        // (e.g. git isn't installed).
        [[nodiscard]] std::optional<std::pair<int, std::string>> run_process(const std::vector<std::string>& argv)
        {
            int pipe_fds[2];
            if (pipe(pipe_fds) != 0)
            {
                return std::nullopt;
            }
            const int read_fd = pipe_fds[0];
            const int write_fd = pipe_fds[1];

            posix_spawn_file_actions_t actions;
            if (posix_spawn_file_actions_init(&actions) != 0)
            {
                close(read_fd);
                close(write_fd);
                return std::nullopt;
            }
            // Child: stdout and stderr both -> the pipe's write end (the
            // same "combine both streams" choice the Windows version
            // makes), then close the now-redundant write end and the
            // inherited read end before exec — an inherited read end would
            // keep the pipe open even after the child exits, hanging the
            // read() loop below forever, same hazard as the Windows path.
            posix_spawn_file_actions_adddup2(&actions, write_fd, STDOUT_FILENO);
            posix_spawn_file_actions_adddup2(&actions, write_fd, STDERR_FILENO);
            posix_spawn_file_actions_addclose(&actions, write_fd);
            posix_spawn_file_actions_addclose(&actions, read_fd);

            std::vector<char*> exec_argv;
            exec_argv.reserve(argv.size() + 1);
            for (const auto& arg : argv)
            {
                // posix_spawn's signature requires char* const[], not
                // char const* const[], even though it never actually
                // modifies argv/envp (POSIX documents this as a historical
                // wart shared with exec*) — const_cast is the standard,
                // safe answer here, not a real mutability hole.
                exec_argv.push_back(const_cast<char*>(arg.c_str()));
            }
            exec_argv.push_back(nullptr);

            pid_t pid = 0;
            const int spawn_result = posix_spawnp(&pid, exec_argv[0], &actions, nullptr, exec_argv.data(), environ);
            posix_spawn_file_actions_destroy(&actions);
            close(write_fd);

            if (spawn_result != 0)
            {
                close(read_fd);
                return std::nullopt;
            }

            std::string output;
            char buffer[4096];
            ssize_t bytes_read = 0;
            while ((bytes_read = read(read_fd, buffer, sizeof(buffer))) > 0)
            {
                output.append(buffer, static_cast<std::size_t>(bytes_read));
            }
            close(read_fd);

            int status = 0;
            waitpid(pid, &status, 0);
            const int exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : 1;

            return std::make_pair(exit_code, std::move(output));
        }
#endif

        // Splits `git ls-files -z`'s NUL-separated output into individual
        // entries. NUL, not newline: without `-z`,
        // git's default `core.quotepath=true` C-quotes any path containing
        // a byte outside the printable-ASCII range — a path like
        // "src/ä.cpp" comes back as the literal 12-character string
        // "src/\303\244.cpp", which then never matches the walked
        // std::filesystem::path and silently never gets indexed. `-z`
        // disables that quoting entirely (git's own documented behavior)
        // and terminates every entry with NUL instead — no CR-trimming
        // needed either, since a NUL-terminated field can't have a
        // trailing '\r' the way a newline-terminated one from certain git
        // configs could. Shared by both platforms' run_git_ls_files arms
        // below so the parsing logic exists exactly once.
        [[nodiscard]] std::vector<std::string> parse_git_ls_files_output(const std::string& output)
        {
            std::vector<std::string> paths;
            std::size_t entry_start = 0;
            while (entry_start < output.size())
            {
                const auto entry_end = output.find('\0', entry_start);
                const auto end = entry_end == std::string::npos ? output.size() : entry_end;
                std::string entry = output.substr(entry_start, end - entry_start);
                if (!entry.empty())
                {
                    paths.push_back(std::move(entry));
                }
                if (entry_end == std::string::npos)
                {
                    break;
                }
                entry_start = entry_end + 1;
            }
            return paths;
        }

        // Runs `git ls-files -z -t -c -o --exclude-standard` with cwd =
        // `dir` and returns the listed paths (relative to `dir`, git's own
        // default when no --full-name is given) each prefixed with git's
        // own one-character status tag + space (`-t`: `H` cached/tracked,
        // `?` other/untracked, a few rarer ones — see parse_git_ls_files_output),
        // or nullopt if `dir` isn't inside a git working tree, git isn't
        // installed, or the call otherwise failed. `-c` (cached/tracked) +
        // `-o --exclude-standard` (untracked but not ignored) together are
        // exactly "every file git considers real" — tracked files stay
        // listed even if a later .gitignore rule would now match them
        // (matching ordinary git behavior; this tool doesn't retroactively
        // untrack anything). `-t` exists so the caller can tell the two
        // apart — see discover_git_tracked_files's own dot-prefix handling
        // for why that distinction matters. `-z`
        // exists so a non-ASCII path comes back as real UTF-8 bytes
        // instead of C-quoted octal escapes — see
        // parse_git_ls_files_output's own comment for why that would
        // otherwise silently drop such a path from indexing entirely.
        [[nodiscard]] std::optional<std::vector<std::string>> run_git_ls_files(const std::filesystem::path& dir)
        {
#ifdef _WIN32
            auto result = run_process(L"git ls-files -z -t -c -o --exclude-standard", dir);
#else
            // `-C <dir>` (a plain argv token, never shell-interpreted) does
            // the same job as Windows' lpCurrentDirectory parameter,
            // without needing posix_spawn's GNU-only, feature-macro-gated
            // addchdir_np file action — one fewer platform-specific corner.
            auto result = run_process({"git", "-C", dir.string(), "ls-files", "-z", "-t", "-c", "-o", "--exclude-standard"});
#endif
            if (!result || result->first != 0)
            {
                return std::nullopt;
            }
            return parse_git_ls_files_output(result->second);
        }

        // True if any path COMPONENT (not just the filename) starts with
        // '.' — ".agents/worktrees/progression/foo.gd" is excluded because
        // of ".agents", even though "foo.gd" itself isn't dot-prefixed.
        // Working on git's own '/'-separated relative-path strings, before
        // they ever become a std::filesystem::path, matches how
        // DirectoryWalk.cpp's is_excluded_directory reaches the same
        // answer for the no-git fallback path (it just never descends
        // into a dot-directory during the walk); this function exists
        // because run_git_ls_files hands back a flat list of already-full
        // relative paths, not something to walk component-by-component.
        [[nodiscard]] bool has_excluded_dot_component(std::string_view relative_path)
        {
            std::size_t start = 0;
            while (start < relative_path.size())
            {
                const auto slash = relative_path.find('/', start);
                const auto end = slash == std::string_view::npos ? relative_path.size() : slash;
                if (end > start && relative_path[start] == '.')
                {
                    return true;
                }
                if (slash == std::string_view::npos)
                {
                    break;
                }
                start = slash + 1;
            }
            return false;
        }

        // Every directory strictly below `root` (root itself excluded —
        // the caller queries that one directly) that is its own git
        // boundary: a submodule (whose `.git` is a FILE, not a directory,
        // pointing at the superproject's `.git/modules/...`) or a nested
        // worktree. Only prunes well-known noise directories during the
        // scan (is_walk_noise_directory) — NOT a general dot-prefix skip —
        // so a submodule placed under an unusual dot-prefixed path (e.g.
        // `.deps/vendored_thing`) still gets found.
        [[nodiscard]] std::vector<std::filesystem::path> find_nested_git_boundaries(const std::filesystem::path& root)
        {
            // This used to share one `ec` across
            // construction, `it.increment(ec)`, and the `exists(..., ec)`
            // probe below — a probe failure got silently erased by the
            // NEXT successful `increment(ec)` call before the loop
            // condition ever saw it, since all three assignments hit the
            // same variable. `has_git_ancestor` (DirectoryWalk.cpp) already
            // adopted "fresh ec per probe, not one reused across
            // iterations"; this is the same fix applied here.
            std::vector<std::filesystem::path> boundaries;

            std::error_code construct_ec;
            auto it = std::filesystem::recursive_directory_iterator(root, std::filesystem::directory_options::skip_permission_denied, construct_ec);
            if (construct_ec)
            {
                return boundaries; // couldn't even start walking root
            }
            const auto end = std::filesystem::recursive_directory_iterator();

            while (it != end)
            {
                const auto& entry = *it;
                if (entry.is_directory())
                {
                    // path::string() goes through
                    // the ANSI codepage (see Utf8Path.hpp's own comment)
                    // and can THROW for a codepoint the system codepage
                    // can't represent at all (an astral-plane emoji in a
                    // directory name, say), not just mangle it silently.
                    // An uncaught exception here would go all the way out to
                    // std::terminate — a directory name is content the
                    // walk doesn't control, so this needs the same
                    // UTF-8-safe conversion the rest of Discovery/ already
                    // uses for path text, not the raw narrow conversion.
                    const std::string name = utf8_string(entry.path().filename());
                    if (is_walk_noise_directory(name))
                    {
                        it.disable_recursion_pending();
                    }
                    else
                    {
                        std::error_code exists_ec;
                        if (std::filesystem::exists(entry.path() / ".git", exists_ec))
                        {
                            boundaries.push_back(entry.path());
                        }
                    }
                }

                std::error_code increment_ec;
                it.increment(increment_ec);
                if (increment_ec)
                {
                    break; // a real iterator error — stop rather than loop on a stuck entry
                }
            }
            return boundaries;
        }
    } // namespace

    bool is_walk_noise_directory(const std::string& name)
    {
        if (name == ".git")
        {
            return true;
        }
        static const std::unordered_set<std::string> excluded = {"build", "_deps", "node_modules"};
        if (excluded.contains(name))
        {
            return true;
        }
        return name.starts_with("cmake-build-");
    }

    namespace
    {
        // Splits one `git ls-files -t` line into its status tag and the
        // relative path, and decides whether it belongs in the final
        // tracked set. The
        // HARD dotfile rule: a path with any dot-prefixed component is
        // dropped whatever its tag. Previously only `-o` (tag `?`,
        // untracked-but-not-gitignored) entries were filtered
        // (how `.agents/worktrees/...` reached search results) and
        // a git-TRACKED dot path was kept as "git's own call"; that kept
        // `.github/workflows/*.yml` and `.clang-format` — and would have
        // kept a committed `.env`. The rule: never
        // index a dot-prefixed path. `dropped_by_dot_rule` is set when the
        // line was dropped for that reason (so the caller can count it).
        [[nodiscard]] bool should_include_tagged_line(std::string_view tagged_line, std::string& out_relative_path, bool& dropped_by_dot_rule)
        {
            dropped_by_dot_rule = false;
            // Defensive, not expected in practice: `-t` always prefixes
            // exactly "<tag> " (2 bytes) per git's own documented format.
            if (tagged_line.size() < 2)
            {
                return false;
            }
            out_relative_path = std::string(tagged_line.substr(2));
            if (has_excluded_dot_component(out_relative_path))
            {
                dropped_by_dot_rule = true;
                return false;
            }
            return true;
        }

    } // namespace

    namespace
    {
        [[nodiscard]] std::string trim_ascii(std::string_view text)
        {
            const auto first = text.find_first_not_of(" \t\r\n");
            if (first == std::string_view::npos)
            {
                return {};
            }
            const auto last = text.find_last_not_of(" \t\r\n");
            return std::string(text.substr(first, last - first + 1));
        }

        // A git-config value: a "quoted" value up to its closing quote, else
        // the text up to an inline comment (`#`/`;` after whitespace), trimmed.
        [[nodiscard]] std::string git_config_value(std::string_view raw)
        {
            const std::string trimmed = trim_ascii(raw);
            if (trimmed.starts_with('"'))
            {
                const auto close = trimmed.find('"', 1);
                return trimmed.substr(1, close == std::string::npos ? std::string::npos : close - 1);
            }
            for (std::size_t i = 1; i < trimmed.size(); ++i)
            {
                if ((trimmed[i] == '#' || trimmed[i] == ';') && (trimmed[i - 1] == ' ' || trimmed[i - 1] == '\t'))
                {
                    return trim_ascii(std::string_view(trimmed).substr(0, i));
                }
            }
            return trimmed;
        }

        // The root's `.gitmodules`, submodule path -> url. Read in
        // process (no git spawn, no platform branch): `[submodule "<name>"]`
        // sections with `path = ...` / `url = ...` keys, `#`/`;` comments,
        // quoted values. Informational only (kind + url in the dry run) —
        // nothing about inclusion depends on it. No `.gitmodules` (or no
        // entries) is an empty map, not an error.
        [[nodiscard]] std::unordered_map<std::string, std::string> read_gitmodules_urls(const std::filesystem::path& root)
        {
            std::unordered_map<std::string, std::string> urls;
            std::ifstream in(root / ".gitmodules", std::ios::binary);
            if (!in)
            {
                return urls;
            }
            std::unordered_map<std::string, std::string> path_by_name;
            std::unordered_map<std::string, std::string> url_by_name;
            std::optional<std::string> section; // the current submodule's name
            std::string line;
            while (std::getline(in, line))
            {
                const std::string trimmed = trim_ascii(line);
                if (trimmed.empty() || trimmed.starts_with('#') || trimmed.starts_with(';'))
                {
                    continue;
                }
                if (trimmed.starts_with('['))
                {
                    section.reset();
                    const auto open = trimmed.find('"');
                    const auto close = trimmed.rfind('"');
                    if (trim_ascii(std::string_view(trimmed).substr(1, open == std::string::npos ? 0 : open - 1)) == "submodule" &&
                        open != std::string::npos && close > open)
                    {
                        section = trimmed.substr(open + 1, close - open - 1);
                    }
                    continue;
                }
                const auto equals = trimmed.find('=');
                if (!section || equals == std::string::npos)
                {
                    continue;
                }
                std::string variable = trim_ascii(std::string_view(trimmed).substr(0, equals));
                std::transform(variable.begin(), variable.end(), variable.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                const std::string value = git_config_value(std::string_view(trimmed).substr(equals + 1));
                const std::string& name = *section;
                if (variable == "path")
                {
                    std::string path = value;
                    std::replace(path.begin(), path.end(), '\\', '/');
                    while (!path.empty() && path.back() == '/')
                    {
                        path.pop_back();
                    }
                    path_by_name[name] = path;
                }
                else if (variable == "url")
                {
                    url_by_name[name] = value;
                }
            }
            for (const auto& [name, path] : path_by_name)
            {
                const auto url = url_by_name.find(name);
                urls[path] = url != url_by_name.end() ? strip_url_credentials(url->second) : std::string{};
            }
            return urls;
        }

        // Submodule (listed in .gitmodules, or a `.git` FILE pointing
        // into a `.git/modules/` directory), worktree (a `.git` file pointing
        // into a `worktrees/` directory — a linked worktree of ANOTHER repo;
        // one of this repo is skipped before this is asked), else
        // nested_repo (a plain `.git` directory: an independent clone).
        [[nodiscard]] std::string classify_boundary_kind(const std::filesystem::path& boundary, bool listed_in_gitmodules)
        {
            if (listed_in_gitmodules)
            {
                return "submodule";
            }
            const std::filesystem::path dot_git = boundary / ".git";
            std::error_code kind_ec;
            if (std::filesystem::is_directory(dot_git, kind_ec))
            {
                return "nested_repo";
            }
            std::ifstream in(dot_git, std::ios::binary);
            std::string head(512, '\0');
            in.read(head.data(), static_cast<std::streamsize>(head.size()));
            head.resize(static_cast<std::size_t>(std::max<std::streamsize>(in.gcount(), 0)));
            std::replace(head.begin(), head.end(), '\\', '/');
            if (head.find("/worktrees/") != std::string::npos)
            {
                return "worktree";
            }
            if (head.find("/modules/") != std::string::npos)
            {
                return "submodule";
            }
            return "nested_repo";
        }

        [[nodiscard]] bool is_inside(const std::filesystem::path& candidate, const std::filesystem::path& ancestor)
        {
            const auto relative = candidate.lexically_relative(ancestor);
            return !relative.empty() && *relative.begin() != "..";
        }
    } // namespace

    std::string_view nested_mode_name(NestedMode mode)
    {
        switch (mode)
        {
            case NestedMode::Exclude:
                return "exclude";
            case NestedMode::Partial:
                return "partial";
            case NestedMode::Full:
                return "full";
            case NestedMode::Link:
                return "link";
        }
        return "exclude";
    }

    std::optional<NestedMode> parse_nested_mode(std::string_view name)
    {
        if (name == "exclude")
        {
            return NestedMode::Exclude;
        }
        if (name == "partial")
        {
            return NestedMode::Partial;
        }
        if (name == "full")
        {
            return NestedMode::Full;
        }
        if (name == "link")
        {
            return NestedMode::Link;
        }
        return std::nullopt;
    }

    std::string strip_url_credentials(std::string_view url)
    {
        const auto scheme_end = url.find("://");
        if (scheme_end == std::string_view::npos)
        {
            return std::string(url);
        }
        std::string scheme(url.substr(0, scheme_end));
        std::transform(scheme.begin(), scheme.end(), scheme.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (scheme != "http" && scheme != "https")
        {
            return std::string(url);
        }
        const std::size_t authority_start = scheme_end + 3;
        const auto authority_end = url.find_first_of("/?#", authority_start);
        const std::string_view authority =
            url.substr(authority_start, authority_end == std::string_view::npos ? std::string_view::npos : authority_end - authority_start);
        const auto at = authority.rfind('@');
        if (at == std::string_view::npos)
        {
            return std::string(url);
        }
        return std::string(url.substr(0, authority_start)) + std::string(url.substr(authority_start + at + 1));
    }

    std::optional<std::unordered_set<std::string>> discover_git_tracked_files(
        const std::filesystem::path& root, std::vector<std::string>* failed_boundaries, std::vector<std::string>* skipped_worktrees,
        std::vector<std::string>* dot_rule_dropped)
    {
        // Every boundary Full: byte-for-byte the answer from before nested boundaries were listed.
        GitDiscoveryReport report;
        auto tracked = discover_git_tracked_files(root, NestedModes{}, report);
        if (failed_boundaries != nullptr)
        {
            failed_boundaries->insert(failed_boundaries->end(), report.failed_boundaries.begin(), report.failed_boundaries.end());
        }
        if (skipped_worktrees != nullptr)
        {
            skipped_worktrees->insert(skipped_worktrees->end(), report.skipped_worktrees.begin(), report.skipped_worktrees.end());
        }
        if (dot_rule_dropped != nullptr)
        {
            dot_rule_dropped->insert(dot_rule_dropped->end(), report.dot_rule_dropped.begin(), report.dot_rule_dropped.end());
        }
        return tracked;
    }

    std::optional<std::unordered_set<std::string>> discover_git_tracked_files(
        const std::filesystem::path& root, const NestedModes& nested_modes, GitDiscoveryReport& report)
    {
        std::vector<std::string>* const failed_boundaries = &report.failed_boundaries;
        std::vector<std::string>* const skipped_worktrees = &report.skipped_worktrees;
        auto root_files = run_git_ls_files(root);
        if (!root_files)
        {
            return std::nullopt; // not a git working tree, or git isn't usable at all — caller falls back
        }

        std::unordered_set<std::string> tracked;
        std::vector<std::string> root_dot_dropped;
        tracked.reserve(root_files->size());
        for (const auto& tagged_line : *root_files)
        {
            std::string relative;
            bool dropped_by_dot_rule = false;
            if (should_include_tagged_line(tagged_line, relative, dropped_by_dot_rule))
            {
                tracked.insert(utf8_string((root / path_from_utf8(relative)).lexically_normal()));
            }
            else if (dropped_by_dot_rule)
            {
                root_dot_dropped.push_back(utf8_string((root / path_from_utf8(relative)).lexically_normal()));
            }
        }

        // Nested submodule boundaries each need their own invocation (see
        // the header comment on --recurse-submodules). A boundary that
        // fails (e.g. an uninitialized submodule directory whose .git file
        // points nowhere real) is skipped, not treated as a reason to
        // abandon the whole result — losing that boundary's files is the
        // safe direction to fail in; falling all the way back to the
        // cruder heuristic for the entire tree because one nested
        // submodule had a problem would be worse, not better.
        //
        // Inside a boundary
        // the ls-files paths are relative to the BOUNDARY, so neither the
        // dot-prefix rule nor git's own tracked tag can notice that the
        // boundary is a second checkout of this very repo. Two boundary
        // kinds are therefore skipped here, before their ls-files call:
        //   (a) a linked worktree of the same repository (same
        //       git_common_dir as `root` — the rule
        //       resolve_walk_against_recorded_root applies), and
        //   (b) a boundary at or under a dot-prefixed directory (e.g.
        //       `.agents/worktrees/x`) — the same rule the untracked-file
        //       filter applies to paths, applied to the boundary's path
        //       relative to `root`.
        // Boundaries nested INSIDE a skipped boundary come out of the same
        // recursive scan, so they are filtered by path prefix too.
        //
        // Every remaining TOP-LEVEL boundary is reported
        // in report.boundaries with its kind, .gitmodules url and file count,
        // and gets its mode from `nested_modes`; only Full keeps its files.
        // A boundary nested inside a top-level one (the recursive scan
        // yields the outer directory first) follows the outer one's mode and
        // adds to its count — it is not listed on its own.
        std::optional<std::filesystem::path> root_common_dir;
        bool root_common_dir_resolved = false;
        std::vector<std::filesystem::path> skipped_boundaries;
        std::optional<std::unordered_map<std::string, std::string>> gitmodules_urls;
        const std::vector<std::filesystem::path> found_boundaries = find_nested_git_boundaries(root);
        std::unordered_set<std::string> all_boundary_paths;
        for (const auto& found : found_boundaries)
        {
            all_boundary_paths.insert(utf8_string(found.lexically_normal()));
        }
        for (const auto& found_boundary : found_boundaries)
        {
            const std::filesystem::path boundary = found_boundary.lexically_normal();
            bool inside_skipped = false;
            for (const auto& skipped : skipped_boundaries)
            {
                const auto relative_to_skipped = boundary.lexically_relative(skipped);
                if (!relative_to_skipped.empty() && *relative_to_skipped.begin() != "..")
                {
                    inside_skipped = true;
                    break;
                }
            }
            if (inside_skipped)
            {
                continue; // reported via its skipped ancestor
            }

            bool skip = has_excluded_dot_component(utf8_string(boundary.lexically_relative(root).generic_string()));
            if (!skip)
            {
                if (!root_common_dir_resolved)
                {
                    root_common_dir = git_common_dir(root);
                    root_common_dir_resolved = true;
                }
                if (root_common_dir)
                {
                    const auto boundary_common_dir = git_common_dir(boundary);
                    if (boundary_common_dir)
                    {
                        std::error_code equivalent_ec;
                        skip = std::filesystem::equivalent(*boundary_common_dir, *root_common_dir, equivalent_ec) && !equivalent_ec;
                    }
                }
            }
            if (skip)
            {
                skipped_boundaries.push_back(boundary);
                if (skipped_worktrees != nullptr)
                {
                    skipped_worktrees->push_back(utf8_string(found_boundary));
                }
                continue;
            }

            // The top-level boundary this one belongs to (itself when
            // it is not inside any already-listed boundary).
            std::size_t owner_index = report.boundaries.size();
            for (std::size_t i = 0; i < report.boundaries.size(); ++i)
            {
                if (is_inside(boundary, report.boundaries[i].absolute))
                {
                    owner_index = i;
                    break;
                }
            }
            if (owner_index == report.boundaries.size())
            {
                if (!gitmodules_urls)
                {
                    gitmodules_urls = read_gitmodules_urls(root);
                }
                NestedBoundary listed;
                listed.absolute = boundary;
                // utf8_string, then '/': generic_string() would go through
                // the ANSI codepage (the throw hazard noted above).
                listed.relative = utf8_string(boundary.lexically_relative(root.lexically_normal()));
                std::replace(listed.relative.begin(), listed.relative.end(), '\\', '/');
                const auto url = gitmodules_urls->find(listed.relative);
                listed.kind = classify_boundary_kind(boundary, url != gitmodules_urls->end());
                if (url != gitmodules_urls->end() && !url->second.empty())
                {
                    listed.url = url->second;
                }
                const auto mode = nested_modes.modes.find(listed.relative);
                listed.mode = mode != nested_modes.modes.end() ? mode->second : nested_modes.default_mode;
                // `partial` keeps the boundary's files in the answer too; the
                // planner/job index them declarations-only (IndexDepth::Declarations).
                listed.files_included = listed.mode == NestedMode::Full || listed.mode == NestedMode::Partial;
                report.boundaries.push_back(std::move(listed));
            }
            NestedBoundary& owner = report.boundaries[owner_index];

            auto boundary_files = run_git_ls_files(boundary);
            if (!boundary_files)
            {
                if (failed_boundaries != nullptr)
                {
                    failed_boundaries->push_back(utf8_string(found_boundary)); // .string() risks the same throw-on-unrepresentable-codepoint hazard fixed above
                }
                if (owner.absolute == boundary)
                {
                    owner.broken = true;
                }
                continue;
            }
            for (const auto& tagged_line : *boundary_files)
            {
                std::string relative;
                bool dropped_by_dot_rule = false;
                if (should_include_tagged_line(tagged_line, relative, dropped_by_dot_rule))
                {
                    const std::string absolute = utf8_string((boundary / path_from_utf8(relative)).lexically_normal());
                    // Not a file: an untracked nested repo shows up as one
                    // "dir/" entry, a submodule's gitlink as its path. Never
                    // matched by the walk (it lists files only), so only the
                    // count has to skip them.
                    if (!relative.ends_with('/') && !all_boundary_paths.contains(absolute))
                    {
                        ++owner.file_count;
                    }
                    if (owner.files_included)
                    {
                        tracked.insert(absolute);
                    }
                }
                else if (dropped_by_dot_rule && owner.files_included)
                {
                    report.dot_rule_dropped.push_back(utf8_string((boundary / path_from_utf8(relative)).lexically_normal()));
                }
            }
        }

        // A boundary whose files are left out also takes with it any
        // path the ROOT's own listing placed under it (a parent that tracks
        // files inside a nested clone's directory) — "excluded" means
        // nothing under that directory reaches the index from git's answer.
        const auto under_excluded_boundary = [&](const std::string& absolute_utf8) {
            for (const auto& listed : report.boundaries)
            {
                if (!listed.files_included && is_inside(path_from_utf8(absolute_utf8), listed.absolute))
                {
                    return true;
                }
            }
            return false;
        };
        if (std::any_of(report.boundaries.begin(), report.boundaries.end(), [](const NestedBoundary& b) { return !b.files_included; }))
        {
            std::erase_if(tracked, under_excluded_boundary);
        }
        for (auto& dropped : root_dot_dropped)
        {
            if (!under_excluded_boundary(dropped))
            {
                report.dot_rule_dropped.push_back(std::move(dropped));
            }
        }

        return tracked;
    }

    std::optional<std::filesystem::path> git_common_dir(const std::filesystem::path& path)
    {
#ifdef _WIN32
        auto result = run_process(L"git rev-parse --path-format=absolute --git-common-dir", path);
#else
        auto result = run_process({"git", "-C", path.string(), "rev-parse", "--path-format=absolute", "--git-common-dir"});
#endif
        if (!result || result->first != 0)
        {
            return std::nullopt;
        }
        std::string output = result->second;
        while (!output.empty() && (output.back() == '\n' || output.back() == '\r'))
        {
            output.pop_back();
        }
        if (output.empty())
        {
            return std::nullopt;
        }
        return path_from_utf8(output).lexically_normal();
    }

    std::optional<std::filesystem::path> git_top_level(const std::filesystem::path& path)
    {
        // The same `--show-toplevel` answer, read from the one
        // rev-parse git_checkout_position runs (one platform branch, not two).
        auto position = git_checkout_position(path);
        if (!position)
        {
            return std::nullopt;
        }
        return std::move(position->top_level);
    }

    std::optional<CheckoutPosition> git_checkout_position(const std::filesystem::path& directory)
    {
#ifdef _WIN32
        auto result = run_process(L"git rev-parse --path-format=absolute --show-toplevel --git-common-dir --show-prefix", directory);
#else
        auto result = run_process({"git", "-C", directory.string(), "rev-parse", "--path-format=absolute", "--show-toplevel", "--git-common-dir",
            "--show-prefix"});
#endif
        if (!result || result->first != 0)
        {
            return std::nullopt;
        }
        // Three lines in argument order; --show-prefix prints an EMPTY
        // line at the top level, so split on newlines without dropping empties.
        std::vector<std::string> lines;
        std::string current;
        for (const char c : result->second)
        {
            if (c == '\n')
            {
                lines.push_back(std::move(current));
                current.clear();
            }
            else if (c != '\r')
            {
                current.push_back(c);
            }
        }
        if (!current.empty())
        {
            lines.push_back(std::move(current));
        }
        if (lines.size() < 2 || lines[0].empty() || lines[1].empty())
        {
            return std::nullopt;
        }
        std::string prefix = lines.size() >= 3 ? lines[2] : std::string{};
        std::replace(prefix.begin(), prefix.end(), '\\', '/');
        while (!prefix.empty() && prefix.back() == '/')
        {
            prefix.pop_back();
        }
        return CheckoutPosition{
            .top_level = path_from_utf8(lines[0]).lexically_normal(),
            .common_dir = path_from_utf8(lines[1]).lexically_normal(),
            .prefix = std::move(prefix),
        };
    }
} // namespace kaarne::Discovery
