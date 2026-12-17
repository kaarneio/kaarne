// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Orchestrator/Worktree.hpp"
#include "kaarne/Brand.hpp"

#include "kaarne/BuildProfile/BuildProfileDetector.hpp"
#include "kaarne/ClaudeMdSection.hpp"
#include "kaarne/Env.hpp"
#include "kaarne/HomeMigration.hpp"
#include "kaarne/Hash.hpp" // The profile fingerprint
#include "kaarne/KaarneInitHooks.hpp"
#include "kaarne/KaarneInitMcpJson.hpp"
#include "kaarne/LogPath.hpp" // write_reap_log's own shared root resolver
#include "kaarne/Orchestrator/CacheBackendProbe.hpp"
#include "kaarne/Orchestrator/DirManifest.hpp" // .kaarne-dir.json at the build-dir creation sites
#include "kaarne/Orchestrator/FolderCensus.hpp" // census.json's `folders` key
#include "kaarne/Orchestrator/ReclaimTick.hpp"  // census.json's `reclaim` key
#include "kaarne/Orchestrator/ProcessSupervisor.hpp"
#include "kaarne/Orchestrator/RootsConfig.hpp"
#include "kaarne/Platform/Paths.hpp"
#include "kaarne/Platform/Process.hpp"
#include "kaarne/Platform/ProcessTable.hpp" // is_local_pid_alive
#include "kaarne/Platform/Time.hpp"
#include "kaarne/Utf8Path.hpp"

#include <nlohmann/json.hpp>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <Windows.h>
#include <winioctl.h> // FSCTL_SET_REPARSE_POINT (the junction helper, create_junction below)
#else
#include <fcntl.h>    // ::open (lock_file_is_held)
#include <sys/file.h> // ::flock
#include <unistd.h>   // ::close
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fstream>
#include <functional>
#include <iomanip>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace kaarne::Orchestrator
{
    namespace
    {
        // sccache reads SCCACHE_DIR only at the moment its own persistent
        // server process spawns; exactly one server runs per port. If a
        // server is already alive on the default port 4226 (the user's IDE,
        // or a manual build), every Kaarne build just talks to THAT server
        // and inherits ITS cache dir for its whole lifetime -- Kaarne's own
        // SCCACHE_DIR/SCCACHE_CACHE_SIZE below are silently ignored.
        // Pinning Kaarne's builds to their own port forces a
        // Kaarne-owned server to spawn (or be reused across Kaarne builds)
        // with Kaarne's own env, without ever stopping or touching the
        // user's server on the default port.
        //
        // This USED to be a bare compile-time constant
        // ("4227"), which meant no test could ever pin an isolated port
        // and exercise cache_stats()/provision_worktree() end-to-end with
        // a real fork binary without risking a probe/restart of the
        // actual shared port-4227 server. Now resolved the same way every
        // other root/setting in RootsConfig.hpp is: env
        // (KAARNE_SCCACHE_SERVER_PORT) > config.json > this same "4227"
        // default -- see RootsConfig::resolve_sccache_server_port().
        // sccache_environment() below is the ONE place this is read from;
        // every consumer (write_cmake_user_presets, generate_kaarne_
        // build_bat/.sh, cache_stats) already derives SCCACHE_SERVER_PORT
        // from sccache_env.server_port rather than this constant, so
        // removing the constant here changes zero bytes of their output
        // as long as the env var/config.json stay unset.
        [[nodiscard]] std::string kaarne_sccache_server_port()
        {
            return std::to_string(resolve_sccache_server_port().port);
        }
        // This file's spawns are Platform::CommandSpec
        // argvs. The hand-written quote_arg they used (wrap when empty or
        // holding space/tab/quote, \" for a quote, backslashes never
        // doubled) lives on as WindowsQuoting::escape_quotes for the
        // compiler-cache spawns, so their command lines stay byte-identical
        // (src/kaarne/Platform/COMMANDSPEC.md).
        [[nodiscard]] Platform::CommandSpec legacy_quoted_command(std::string program, const std::vector<std::string>& args = {})
        {
            Platform::CommandSpec spec;
            spec.program = std::move(program);
            spec.windows_quoting = Platform::WindowsQuoting::escape_quotes;
            for (const auto& arg : args)
            {
                spec.args.emplace_back(arg);
            }
            return spec;
        }

        // `git <args...>` as an argv with
        // the CommandLineToArgvW-exact quoting (WindowsQuoting::argv), so git
        // receives every argument verbatim on both OSes with no caller-side
        // help. This retires the escape_quotes + ToolsGit
        // prepare_for_run_git_quoting pair: that compensator pre-doubled the
        // backslashes escape_quotes forgets, which on POSIX (an argv, no
        // quoting at all) corrupted every commit message / path holding a
        // backslash before a quote or at the end. On Windows the line is
        // byte-identical to the old one for every argument the old pair
        // already handled; it differs only where the old one was wrong (a
        // quoted argument with a backslash before a quote or at its end that
        // no caller pre-doubled) or harmlessly quotes more (\n / \v).
        [[nodiscard]] Platform::CommandSpec git_command(const std::vector<std::string>& args)
        {
            Platform::CommandSpec spec;
            spec.program = "git";
            spec.windows_quoting = Platform::WindowsQuoting::argv;
            for (const auto& arg : args)
            {
                spec.args.emplace_back(arg);
            }
            return spec;
        }

        // One-shot `git <args...>` in `cwd`, capturing combined
        // stdout+stderr and the exit code — GitDiscovery.cpp's own
        // documented shape ("wait-for-EOF-then-read-once, correct for a
        // one-shot git call"), reached here through AgentProcess
        // (ProcessSupervisor.hpp) rather than a second private
        // CreateProcessW dance: AgentProcess::spawn already applies the
        // same NoDefaultCurrentDirectoryInExePath fix GitDiscovery.cpp's
        // own comment explains, and wait()+
        // read_output() together give exactly "run to completion, then
        // hand back everything captured" — nothing here needs the
        // continuous-streaming half of AgentProcess that GitDiscovery's
        // own helper doesn't have.
        // The label ScopedGitLogLabel
        // (Worktree.hpp) installs for the current thread; null or empty = none.
        // A pointer to the innermost live ScopedGitLogLabel's own string, never
        // an owned std::string. MSVC builds a namespace-scope thread_local that needs a dynamic initializer on EVERY
        // thread at thread start (foreign ones too) and destroys it when that thread exits -- also after exit() deleted
        // the STL's locks, where the debug runtime's std::string destructor faults in std::_Lockit. A pointer is
        // constant-initialized and trivially destructible.
        thread_local const std::string* t_git_log_label = nullptr; // NOLINT(cppcoreguidelines-avoid-non-const-global-variables)

        void write_reap_log(std::string_view line); // defined below (same anonymous namespace)

        // The spawn census
        // (git_spawn_counts, Worktree.hpp). The map's mutex is a leaf: held
        // only for one increment / one copy, never across a spawn, IO or any
        // other lock. The thread-local counter lets a background pass
        // measure exactly its own spawns (git_spawns_on_this_thread).
        std::mutex& git_spawn_count_mutex()
        {
            static std::mutex mutex;
            return mutex;
        }
        std::map<std::string, std::uint64_t>& git_spawn_count_map()
        {
            static std::map<std::string, std::uint64_t> counts;
            return counts;
        }
        thread_local std::uint64_t t_git_spawns_on_thread = 0; // NOLINT(cppcoreguidelines-avoid-non-const-global-variables)

        // The ScopedGitRunnerOverride
        // slot (Worktree.hpp). The mutex is a leaf: held only to copy or swap
        // the shared_ptr, never while the runner runs.
        struct GitRunnerOverrideSlot
        {
            std::string label;
            GitRunner runner;
        };
        std::mutex& git_runner_override_mutex()
        {
            static std::mutex mutex;
            return mutex;
        }
        std::shared_ptr<const GitRunnerOverrideSlot>& git_runner_override()
        {
            static std::shared_ptr<const GitRunnerOverrideSlot> slot;
            return slot;
        }
        [[nodiscard]] std::shared_ptr<const GitRunnerOverrideSlot> current_git_runner_override()
        {
            const std::lock_guard lock(git_runner_override_mutex());
            return git_runner_override();
        }

        // The fallback label for a spawn no caller labelled: "run_git:" + the
        // git subcommand (the first argument that is not a global option;
        // `-c key=value` / `-C dir` pairs are skipped), so even an
        // unlabelled caller is attributable by what it runs.
        [[nodiscard]] std::string fallback_git_label(const std::vector<std::string>& args)
        {
            for (std::size_t i = 0; i < args.size(); ++i)
            {
                const std::string& arg = args[i];
                if (arg == "-c" || arg == "-C")
                {
                    ++i;
                    continue;
                }
                if (arg.starts_with("-"))
                {
                    continue;
                }
                return "run_git:" + arg;
            }
            return "run_git";
        }

        // git's own repository discovery,
        // done on the filesystem (no git spawn): the nearest `.git` entry at
        // or above `path` (a directory for a main checkout, a `gitdir:` file
        // for a linked worktree or submodule). Empty = none found.
        [[nodiscard]] std::filesystem::path locate_dot_git(const std::filesystem::path& path)
        {
            std::error_code ec;
            std::filesystem::path dir = path.is_absolute() ? path : std::filesystem::absolute(path, ec);
            if (ec)
            {
                return {};
            }
            dir = dir.lexically_normal();
            if (!dir.empty() && !dir.has_filename())
            {
                dir = dir.parent_path(); // "C:/x/" -> "C:/x"
            }
            for (int depth = 0; depth < 128 && !dir.empty(); ++depth)
            {
                std::error_code status_ec;
                const std::filesystem::path candidate = dir / ".git";
                const auto status = std::filesystem::status(candidate, status_ec);
                if (!status_ec && (std::filesystem::is_directory(status) || std::filesystem::is_regular_file(status)))
                {
                    return candidate;
                }
                const std::filesystem::path parent = dir.parent_path();
                if (parent == dir)
                {
                    break;
                }
                dir = parent;
            }
            return {};
        }

        [[nodiscard]] std::string first_line_of(const std::filesystem::path& file)
        {
            std::ifstream in(file, std::ios::binary);
            std::string line;
            std::getline(in, line);
            while (!line.empty() && (line.back() == '\r' || line.back() == '\n' || line.back() == ' ' || line.back() == '\t'))
            {
                line.pop_back();
            }
            return line;
        }

        // The git dir's own `commondir` pointer (a linked worktree's admin
        // dir has one; a main `.git` does not), else the git dir itself.
        [[nodiscard]] std::filesystem::path common_dir_from_git_dir(const std::filesystem::path& git_dir)
        {
            std::error_code ec;
            const std::filesystem::path pointer = git_dir / "commondir";
            if (!std::filesystem::is_regular_file(pointer, ec) || ec)
            {
                return git_dir.lexically_normal();
            }
            const std::string target = first_line_of(pointer);
            if (target.empty())
            {
                return git_dir.lexically_normal();
            }
            std::filesystem::path common = path_from_utf8(target);
            if (common.is_relative())
            {
                common = git_dir / common;
            }
            return common.lexically_normal();
        }

        void count_git_spawn(const std::string& label)
        {
            ++t_git_spawns_on_thread;
            const std::string key = label.substr(0, label.find(' '));
            const std::lock_guard lock(git_spawn_count_mutex());
            ++git_spawn_count_map()[key];
        }

        // `timeout_ms` was already a bounded
        // wait on the child's own process handle with a kill of that same
        // child on expiry; beyond that, (a) the spawn is labelled
        // (ScopedGitLogLabel, else "run_git" -- never "unknown"), (b) the
        // timeout path leaves a `run_git timeout` server.log line naming
        // the label, pid, cwd and argv, and (c) `on_spawned` (the
        // run_git_bounded test seam, Worktree.hpp).
        //
        // `stdin_feed` (run_git_bounded_with_input,
        // Worktree.hpp; nullptr for every other caller, whose spawn, wait
        // and result are unchanged): the same ONE spawn, with `input`
        // written whole and stdin closed inside the same `timeout_ms`, and
        // stderr captured apart from stdout into `error_output`.
        struct GitStdinFeed
        {
            const std::string& input;
            std::string& error_output;
        };
        [[nodiscard]] std::expected<std::pair<int, std::string>, Error> run_git(const std::filesystem::path& cwd,
            const std::vector<std::string>& args, int timeout_ms = 30000,
            const std::function<void(long long pid)>& on_spawned = {}, const GitStdinFeed* stdin_feed = nullptr)
        {
            Platform::CommandSpec command = git_command(args);
            command.cwd = cwd;
            command.separate_stderr = stdin_feed != nullptr; // that caller parses stdout: no warning may land in it
            const std::string command_line = Platform::native_command_line(command); // log and error text

            // An unlabelled caller is named
            // by its git subcommand ("run_git:config"), never a bare "run_git".
            const std::string label = t_git_log_label == nullptr || t_git_log_label->empty() ? fallback_git_label(args) : *t_git_log_label;
            // The test seam (ScopedGitRunnerOverride, Worktree.hpp) -- never for a stdin caller.
            if (stdin_feed == nullptr)
            {
                if (const auto override_slot = current_git_runner_override();
                    override_slot && override_slot->label == label.substr(0, label.find(' ')))
                {
                    if (auto replaced = override_slot->runner(cwd, args, timeout_ms); replaced)
                    {
                        return std::move(*replaced);
                    }
                }
            }
            auto process = AgentProcess::spawn(command, label);
            if (!process)
            {
                return std::unexpected(process.error());
            }
            count_git_spawn(label);
            if (on_spawned)
            {
                on_spawned((*process)->pid().value_or(-1));
            }
            int wait_ms = timeout_ms;
            std::string input_error;
            if (stdin_feed != nullptr)
            {
                // One bound for the write, the close and the wait. A write
                // that fails (the deadline, or a child that died before
                // reading everything) is remembered, not returned at once:
                // the child is still waited for and reaped below.
                const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
                if (!stdin_feed->input.empty())
                {
                    if (auto written = (*process)->write_input(stdin_feed->input, deadline); !written)
                    {
                        input_error = written.error().message;
                    }
                }
                if (auto closed = (*process)->close_input(); !closed && input_error.empty())
                {
                    input_error = closed.error().message;
                }
                const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
                wait_ms = static_cast<int>(std::clamp<long long>(remaining, 0, timeout_ms));
            }
            auto exit_code = (*process)->wait(wait_ms);
            if (!exit_code)
            {
                // Identity-proven: kill() acts on THIS AgentProcess's own
                // process handle (and the exact-PID descendants / job
                // members it created) -- never a name-based kill.
                (*process)->kill();
                const bool reaped = (*process)->wait(5000).has_value();
                write_reap_log("run_git timeout label=" + label + " pid=" + std::to_string((*process)->pid().value_or(-1)) +
                    " timeoutMs=" + std::to_string(timeout_ms) + " killed=" + (reaped ? "yes" : "no-still-exiting") +
                    " cwd=" + utf8_string(cwd) + " args=" + command_line);
                return std::unexpected(Error{.code = 0, .message = "run_git: `" + command_line + "` timed out after " + std::to_string(timeout_ms) + "ms"});
            }
            std::string output = (*process)->read_output();
            if (stdin_feed != nullptr)
            {
                stdin_feed->error_output = (*process)->read_error();
                if (!input_error.empty())
                {
                    // An answer to half a question is never handed back, whatever git's exit code.
                    return std::unexpected(Error{.code = *exit_code,
                        .message = "run_git: `" + command_line + "` did not take its whole input (" + input_error + "); exit " +
                            std::to_string(*exit_code) + (stdin_feed->error_output.empty() ? std::string() : ": " + stdin_feed->error_output)});
                }
            }
            return std::make_pair(*exit_code, std::move(output));
        }

        // run_git's own "and treat a
        // non-zero exit as failure too" variant, for the handful of new
        // create_worktree call sites (below) that have no use for a
        // non-zero exit code the way `config --get` does (an unset key is
        // an expected, non-error outcome there, so that ONE call site
        // still uses plain run_git directly). `what` becomes the message
        // prefix, same convention every existing call site in this file
        // already hand-writes per call ("git worktree add failed: ",
        // "git worktree remove failed: ", ...) — centralized here only
        // because the sparse-checkout branch chains four of them
        // in a row and hand-writing the same boilerplate four times would
        // drift.
        [[nodiscard]] std::expected<std::pair<int, std::string>, Error> run_git_ok(
            const std::filesystem::path& cwd, const std::vector<std::string>& args, const char* what)
        {
            auto result = run_git(cwd, args);
            if (!result)
            {
                return std::unexpected(result.error());
            }
            if (result->first != 0)
            {
                return std::unexpected(Error{.code = result->first, .message = std::string(what) + " failed: " + result->second});
            }
            return result;
        }

        // git branch names and directory names share the same practical
        // alphabet here on purpose (a worktree's directory name IS its
        // `<name>` half — see central_worktrees_root's own callers): keep
        // only characters that are unambiguously safe in both, replace
        // everything else with '-', then trim/collapse the punctuation
        // git's own check-ref-format additionally forbids at the edges
        // (leading/trailing '.'/'-', "..") so the result is never a
        // git-rejected ref even before git gets a chance to say so.
        [[nodiscard]] std::string sanitize_identifier(std::string_view raw)
        {
            std::string out;
            out.reserve(raw.size());
            for (char c : raw)
            {
                const bool safe = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.';
                out += safe ? c : '-';
            }

            std::string collapsed;
            collapsed.reserve(out.size());
            for (char c : out)
            {
                if (c == '.' && !collapsed.empty() && collapsed.back() == '.')
                {
                    continue; // collapse ".." (git check-ref-format forbids it anywhere in a ref)
                }
                collapsed += c;
            }

            std::size_t begin = collapsed.find_first_not_of("-.");
            std::size_t end = collapsed.find_last_not_of("-.");
            if (begin == std::string::npos)
            {
                return {};
            }
            return collapsed.substr(begin, end - begin + 1);
        }

        // MAX_PATH sensitivity --
        // a fixed-size internal buffer in this codebase's own vendored
        // git-for-windows, inside
        // git's own worktree-admin code (and, independently, inside its
        // own cwd-resolution code -- hit by ANY run_git/run_git_ok call
        // whose `cwd` is long, not only `worktree add`'s own destination
        // argument) fails once the absolute path involved crosses roughly
        // 210-220 characters: "fatal: '$GIT_DIR' too big",
        // "fatal: cannot change to '...': Filename too long". This is
        // entirely inside the git.exe binary itself -- a `\\?\`-prefixed
        // argument does NOT help (git's own
        // mingw compat layer mangles that prefix into a broken `/?/...`
        // form instead of accepting it) -- so the only lever Kaarne's own
        // code has is keeping the path components IT generates as short
        // as it reasonably can, regardless of how long the caller's own
        // central_worktrees_root()/build_root() happen to be. That's a
        // legitimate deployment choice (redirecting KAARNE_WORKTREES_ROOT/
        // KAARNE_BUILD_ROOT under a deep CI scratch root), not just a test
        // artifact -- a scratch TMPDIR whose length alone can push
        // KAARNE_WORKTREES_ROOT well past this ceiling.
        //
        // fnv1a_hex8/shorten_dir_component below collapse a single path
        // component down to `max_len` characters ONLY when it's already
        // longer than that -- the original text survives byte-for-byte
        // whenever there's headroom. This must be deterministic (the same
        // input always produces the same output) -- which is also exactly
        // why this is a hand-rolled hash rather than std::hash<std::string>:
        // the standard never promises std::hash is stable across separate
        // process launches (only within one), and a worktree directory
        // created by one daemon run must still resolve correctly the next
        // time Kaarne starts.
        //
        // Deliberately NOT wired into repo_worktree_subdir_name itself
        // (this function's own most natural-looking home): that function is a pure
        // function of `repo_root` ALONE, shared by eight call sites across
        // this file, several of which (reap_worktrees' own sweep,
        // orchestrator_tool_test.cpp's "worktree's parent directory is
        // literally named after repo_root's own filename" test)
        // depend on its output matching repo_root's filename
        // EXACTLY, unconditionally -- an unconditional cap there would
        // silently change that contract for every caller, for ANY repo whose own
        // directory name (very commonly 30-70 characters for this
        // codebase's own ScratchGitRepo test fixture, e.g.
        // "kaarne_scratch_git_repo_<name>_<pid>") exceeds the cap, with or
        // without a long central_worktrees_root() ever being involved
        // (orchestrator_tool_test.cpp's exact-equality assertion pins it).
        // create_worktree below instead
        // applies shorten_dir_component to its OWN two locally-scoped
        // copies of the repo-dir-name/worktree-name strings, and ONLY
        // when the actual combined destination length -- computed from
        // the REAL central_worktrees_root() in effect right now -- would
        // otherwise risk the git ceiling above. Every other caller of
        // repo_worktree_subdir_name keeps its full, uncapped
        // behavior untouched.
        [[nodiscard]] std::string fnv1a_hex8(std::string_view data)
        {
            std::uint32_t hash = 2166136261u;
            for (unsigned char c : data)
            {
                hash ^= c;
                hash *= 16777619u;
            }
            std::ostringstream out;
            out << std::hex << std::setfill('0') << std::setw(8) << hash;
            return out.str();
        }

        // 9 = 1 ('-') + 8 (hex digest) -- the shortest shape that's still
        // useful (a bare digest, no room left for any legible prefix).
        // `max_len < 9` is treated as "no shortening possible" rather than
        // producing a component shorter than the digest itself.
        [[nodiscard]] std::string shorten_dir_component(std::string_view raw, std::size_t max_len)
        {
            if (raw.size() <= max_len || max_len < 9)
            {
                return std::string(raw);
            }
            return std::string(raw.substr(0, max_len - 9)) + "-" + fnv1a_hex8(raw);
        }

        // The target ceiling create_worktree keeps its OWN generated
        // `central_worktrees_root() / repo_dir_name / name` destination
        // under, and the floor neither shortened component is ever pushed
        // below (a bare 8-hex-digit digest plus a one-character prefix is
        // still a valid, if unlovely, directory name) -- see create_worktree's
        // own comment at the point these are used for how the two combine.
        // 200 leaves a good ~10-20 character margin under the
        // ~210-220 character git-for-windows ceiling (which applies to
        // the FULL destination before git's own internal
        // "/.git" suffix), without shortening anything for the
        // overwhelmingly common short/moderate-root case this whole
        // codebase's existing test suite already exercises.
        constexpr std::size_t kWorktreeDestSafeLen = 200;
        constexpr std::size_t kMinShortenedComponentLen = 16;

        // The repo-dir-name half of
        // create_worktree's own `central_worktrees_root() / repo_dir_name
        // / name` derivation, pulled out so reap_worktrees (below) can
        // recompute the SAME "this repo's own worktree-root slot" a
        // stray-directory scan needs, without threading it through as a
        // caller-supplied parameter that could silently drift from what
        // create_worktree itself actually used. utf8_string, not
        // path::string() — same non-ASCII-safety reasoning as
        // create_worktree's own comment on this exact call, just factored
        // out alongside it.
        [[nodiscard]] std::string repo_worktree_subdir_name(const std::filesystem::path& repo_root)
        {
            std::string repo_dir_name = sanitize_identifier(utf8_string(repo_root.filename()));
            if (repo_dir_name.empty())
            {
                // A root path like "C:\\" or "/" has no usable filename() —
                // fall back to sanitizing the whole path rather than
                // collapsing every such repo into one shared directory.
                repo_dir_name = sanitize_identifier(utf8_string(repo_root));
            }
            if (repo_dir_name.empty())
            {
                repo_dir_name = "repo";
            }
            return repo_dir_name;
        }

#ifdef _WIN32
        // The raw NTFS mount-point-reparse-
        // buffer layout `FSCTL_SET_REPARSE_POINT` expects for a directory
        // junction (`IO_REPARSE_TAG_MOUNT_POINT`). This is a WDK-only type
        // (`ntifs.h`, not shipped in the ordinary Windows SDK Kaarne builds
        // against) — defined by hand here, the layout is the documented,
        // stable on-disk format (unchanged since NT4), the same technique
        // every user-mode junction-creation snippet uses in the absence of
        // ntifs.h.
#pragma pack(push, 1)
        struct KaarneMountPointReparseBuffer
        {
            ULONG ReparseTag;
            USHORT ReparseDataLength;
            USHORT Reserved;
            USHORT SubstituteNameOffset;
            USHORT SubstituteNameLength;
            USHORT PrintNameOffset;
            USHORT PrintNameLength;
            WCHAR PathBuffer[1];
        };
#pragma pack(pop)

        constexpr ULONG kIoReparseTagMountPoint = 0xA0000003L;

        // Creates `link_path` as an NTFS directory junction pointing at
        // `target_path`, via the reparse-point IOCTL directly rather than
        // `CreateSymbolicLinkW` — a junction needs no admin privilege and
        // no Developer Mode toggle, unlike a real symlink, which is
        // exactly why `mklink /J` (this function's own moral equivalent,
        // just called through the Win32 API instead of shelling out) is
        // the standard no-privilege way to alias a directory on Windows.
        // `link_path` must not already exist. Best-effort cleanup (removes
        // the empty directory it just created) on any failure partway
        // through, so a failed attempt never leaves a half-finished
        // reparse point behind for a caller to trip over.
        [[nodiscard]] bool create_junction(const std::filesystem::path& link_path, const std::filesystem::path& target_path)
        {
            std::error_code ec;
            std::filesystem::create_directory(link_path, ec);
            if (ec)
            {
                return false;
            }

            std::wstring target_native = std::filesystem::absolute(target_path).wstring();
            while (!target_native.empty() && (target_native.back() == L'\\' || target_native.back() == L'/'))
            {
                target_native.pop_back();
            }
            // `\??\` NT-namespace prefix -- the documented junction
            // substitute-name form (identical to what `mklink /J` itself
            // writes); the print name (what Explorer/`dir` shows) is the
            // plain path.
            const std::wstring substitute_name = L"\\??\\" + target_native;
            const std::wstring print_name = target_native;

            const std::size_t substitute_bytes = substitute_name.size() * sizeof(wchar_t);
            const std::size_t print_bytes = print_name.size() * sizeof(wchar_t);
            const std::size_t path_buffer_bytes = substitute_bytes + sizeof(wchar_t) + print_bytes + sizeof(wchar_t);

            std::vector<unsigned char> raw(offsetof(KaarneMountPointReparseBuffer, PathBuffer) + path_buffer_bytes, 0);
            auto* buf = reinterpret_cast<KaarneMountPointReparseBuffer*>(raw.data());
            buf->ReparseTag = kIoReparseTagMountPoint;
            buf->Reserved = 0;
            buf->SubstituteNameOffset = 0;
            buf->SubstituteNameLength = static_cast<USHORT>(substitute_bytes);
            buf->PrintNameOffset = static_cast<USHORT>(substitute_bytes + sizeof(wchar_t));
            buf->PrintNameLength = static_cast<USHORT>(print_bytes);
            // ReparseDataLength = everything AFTER `Reserved` -- the four
            // USHORT offset/length fields plus the path buffer itself.
            buf->ReparseDataLength = static_cast<USHORT>(4 * sizeof(USHORT) + path_buffer_bytes);

            auto* path_buffer_bytes_ptr = reinterpret_cast<unsigned char*>(buf->PathBuffer);
            std::memcpy(path_buffer_bytes_ptr, substitute_name.c_str(), substitute_bytes + sizeof(wchar_t));
            std::memcpy(path_buffer_bytes_ptr + substitute_bytes + sizeof(wchar_t), print_name.c_str(), print_bytes + sizeof(wchar_t));

            HANDLE dir_handle = CreateFileW(
                link_path.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
            if (dir_handle == INVALID_HANDLE_VALUE)
            {
                std::filesystem::remove(link_path, ec);
                return false;
            }

            DWORD bytes_returned = 0;
            const DWORD total_size = static_cast<DWORD>(offsetof(KaarneMountPointReparseBuffer, PathBuffer) + path_buffer_bytes);
            const BOOL ok = DeviceIoControl(dir_handle, FSCTL_SET_REPARSE_POINT, raw.data(), total_size, nullptr, 0, &bytes_returned, nullptr);
            CloseHandle(dir_handle);

            if (!ok)
            {
                std::filesystem::remove(link_path, ec);
                return false;
            }
            return true;
        }

        // Whether write_build_presets_for_
        // checkout links a plain checkout's own `build` to its central dir.
        // Windows keeps exactly what it did before (no link); see that
        // function's own comment and the off-Windows twin below.
        [[nodiscard]] constexpr bool presets_checkout_links_build() { return false; }
#else
        // The off-Windows twin of the
        // flag above -- the generated kaarne-build.sh needs the alias.
        [[nodiscard]] constexpr bool presets_checkout_links_build() { return true; }

        // Off Windows, a plain symlink needs no elevated privilege at all
        // — the exact functional equivalent of the junction above (an
        // existing-directory alias any tool can transparently walk
        // through).
        [[nodiscard]] bool create_junction(const std::filesystem::path& link_path, const std::filesystem::path& target_path)
        {
            std::error_code ec;
            std::filesystem::create_directory_symlink(target_path, link_path, ec);
            return !ec;
        }
#endif

        // A freshly provisioned worktree's own .mcp.json
        // used to hard-code the literal command "kaarne", trusting PATH to
        // resolve it -- the SAME ambient-resolution trust
        // ProcessSupervisor.cpp's own interrupt_helper_path() comment
        // explicitly rejects ("never PATH, never the working directory")
        // for the sibling kaarne-interrupt-helper.exe. On a dev box that
        // never ran the installer step that would put "kaarne" on PATH
        // (kaarne setup's own path_has_kaarne_binary() check exists
        // precisely because that step is optional/easy to skip), every
        // nested Claude session spawned from that worktree's .mcp.json
        // fails to even start the child process -- surfacing to the MCP
        // client as a connection that closes immediately and never
        // recovers, not a loud "command not found." This resolves the
        // absolute path of the CURRENTLY RUNNING kaarne.exe (the very
        // process doing the provisioning) via GetModuleFileNameW instead,
        // the same thing a hand-maintained .mcp.json (e.g. the main
        // checkout's own, gitignored and never regenerated) already gets
        // right by hand. Falls back to the bare command name (kaarne) only
        // if self-resolution itself fails -- never worse than the prior
        // behavior.
        [[nodiscard]] std::string resolve_kaarne_command()
        {
            const std::filesystem::path self = Platform::self_exe();
            if (self.empty())
            {
                return std::string(Brand::kBinaryName); // the bare command is the new name
            }
            return utf8_string(self);
        }

        // A short, readable fallback when neither an explicit name nor a
        // work-item slug was given — same entropy tier as
        // AgentSessionRegistry::generate_agent_session_id (opaque lookup
        // key, not an auth credential), just prefixed for readability
        // since this one also becomes a directory/branch name a human
        // might actually look at (`git branch -a`, `~/.kaarne/worktrees/`).
        [[nodiscard]] std::string generate_session_slug()
        {
            std::random_device rd;
            std::ostringstream oss;
            oss << "session-";
            for (int i = 0; i < 6; ++i)
            {
                oss << std::hex << std::setw(2) << std::setfill('0') << static_cast<int>(rd() & 0xFFu);
            }
            return oss.str();
        }

        // Normalizes path separators to '/' for substring comparisons
        // against `git`'s own porcelain output (itself UTF-8, same as
        // every other byte AgentProcess::read_output() hands back — see
        // ProcessSupervisor.cpp's own MultiByteToWideChar(CP_UTF8, ...)
        // comment), which renders with
        // forward slashes regardless of platform — Utf8Path.hpp's
        // utf8_string (not path::string(), which goes through the ANSI
        // codepage on Windows and would silently mismatch a non-ASCII
        // path) is what keeps this comparison correct either way.
        [[nodiscard]] std::string generic_separators(const std::filesystem::path& path)
        {
            std::string text = utf8_string(path.lexically_normal());
            for (char& c : text)
            {
                if (c == '\\')
                {
                    c = '/';
                }
            }
            return text;
        }

        // build_session_lookup's own join
        // key normalization: generic_separators (above) already converts
        // backslashes and lexically-normalizes, but leaves a trailing
        // separator as a trailing "." element (std::filesystem's own
        // lexically_normal algorithm) rather than stripping it outright —
        // a session's persisted working_dir and a freshly walked worktree
        // path aren't guaranteed to agree on trailing-slash style, so
        // this additionally trims one (beyond a bare root) so both sides
        // of the join compare equal either way.
        // normalize_for_join calls made on this thread, ever -- the counting seam the
        // linear-lookup case reads (path_normalizations_on_this_thread, Worktree.hpp). Constant-initialised, trivially
        // destructible (same reasoning as t_git_log_label above).
        thread_local std::uint64_t t_path_normalizations = 0; // NOLINT(cppcoreguidelines-avoid-non-const-global-variables)

        [[nodiscard]] std::string normalize_for_join(const std::filesystem::path& path)
        {
            ++t_path_normalizations;
            std::string text = generic_separators(path);
            while (text.size() > 1 && text.back() == '/')
            {
                text.pop_back();
            }
            // Same fix, same
            // reasoning, as resolves_under's own fix
            // just applied to a sibling
            // path-identity compare: Windows paths are case-insensitive
            // (NTFS/ReFS preserve case but never distinguish on it), so two
            // spellings of the identical working_dir that differ only in
            // case (a drive letter typed differently by one call site than
            // another, e.g.) must still join as "the same worktree" here —
            // every caller of normalize_for_join (any_running_session_for_
            // working_dir, build_session_lookup, the worktree-clean cache
            // key, the git-config-drift baseline key) is a "does this path
            // already refer to a live session's worktree" identity check,
            // never a display string, so folding case is strictly more
            // correct, never lossy. Without this, a live Verifier's
            // working_dir spelled with different case than the working_dir
            // a delete/reap call resolves for the exact same directory
            // would silently miss the running-sibling guard below and reap
            // out from under it — the false-accept resolves_under's own fix
            // was written to prevent, on a different function reachable
            // from the same delete path. Same
            // std::tolower(unsigned char) idiom as normalize_for_basedir_
            // compare/resolves_under elsewhere in this file — ASCII-only
            // fold (locale-independent), a non-ASCII UTF-8 continuation
            // byte is never in the a-z/A-Z range so it always passes
            // through unchanged.
            return Platform::path_key(std::move(text));
        }

        [[nodiscard]] std::expected<bool, Error> is_worktree_registered(
            const std::filesystem::path& repo_root, const std::filesystem::path& worktree_path)
        {
            auto result = run_git(repo_root, {"worktree", "list", "--porcelain"});
            if (!result)
            {
                return std::unexpected(result.error());
            }
            const auto& [exit_code, output] = *result;
            if (exit_code != 0)
            {
                return std::unexpected(Error{.code = exit_code, .message = "git worktree list --porcelain failed: " + output});
            }
            const std::string needle = "worktree " + generic_separators(worktree_path);
            std::string normalized_output = output;
            for (char& c : normalized_output)
            {
                if (c == '\\')
                {
                    c = '/';
                }
            }
            return normalized_output.find(needle) != std::string::npos;
        }

        // The provisioning manifest: every
        // known untracked-but-necessary relative path a fresh worktree
        // needs, paired with a generator that reuses the install
        // wizard's own writer when one applies to that path. `generate`
        // is empty (not set) for paths nothing in this codebase knows
        // how to fabricate honestly (`.claude/settings.local.json`
        // holds per-user permission grants, CLAUDE.local.md/`.env` hold
        // arbitrary local content/secrets) — those are copy-only.
        //
        // CLAUDE.md's own <kaarne> section (ClaudeMdSection.hpp) is
        // deliberately NOT in this manifest: it is ordinarily a TRACKED
        // file, so a fresh worktree
        // already has it from `git worktree add` itself in the common
        // case, and wiring its generator in here would require adding
        // ClaudeMdSection.cpp's compiled object to every executable that
        // can reach this module (kaarne-index does not compile it today
        // — see CMakeLists.txt) for a case that's already covered when
        // it matters. If a repo genuinely doesn't track CLAUDE.md, its
        // worktrees simply won't have one.
        struct ProvisionEntry
        {
            std::string relative_path;
            // Two-variable split (worktree isolation for KAARNE_PROJECT_ROOT):
            // `worktree_path` is where the session is
            // actually working (becomes KAARNE_PROJECT_ROOT); `repo_root`
            // is the SHARED repo it was created from (becomes
            // KAARNE_REPO_ROOT). resolve_database_path (ProjectRoot.cpp)
            // does no upward search — it needs repo_root specifically, not
            // conflated with wherever the session's own files happen to
            // sit, or every provisioned worktree silently opens a
            // brand-new, isolated `.kaarne/kaarne.db` instead of the real
            // shared one (that conflation, in both directions, is exactly
            // what this split exists to stop happening again).
            std::function<std::expected<void, std::string>(
                const std::string& dest_path, const std::string& worktree_path, const std::string& repo_root)>
                generate;
            // true ONLY for
            // `.claude/settings.json`: when the worktree already has the
            // file, re-copy it from repo_root whenever repo_root's copy has
            // different bytes (refresh_claude_settings_from_source, below)
            // instead of skipping it forever. Every other entry stays
            // copy-once: `.claude/settings.local.json`, CLAUDE.local.md and
            // `.env` are per-worktree/local content by design, and
            // `.mcp.json`/`.codex/config.toml`/AGENTS.md carry worktree-
            // specific content of their own.
            bool refresh_when_source_differs = false;
        };

        // Deliberately unchanged: daemon
        // coordinates are handed down via write_daemon_sidecar
        // (KaarneInitMcpJson.hpp), called separately by provision_worktree
        // below, never through this manifest's own `.mcp.json` entry —
        // see write_daemon_sidecar's own doc comment for why `.mcp.json`'s
        // content stays exactly what it always was.
        [[nodiscard]] std::vector<ProvisionEntry> provisioning_manifest()
        {
            return {
                {".mcp.json",
                    [](const std::string& dest, const std::string& worktree_path, const std::string& repo_root) {
                        return write_mcp_json_stdio(dest, worktree_path, resolve_kaarne_command(), repo_root);
                    }},
                {".claude/settings.json",
                    [](const std::string& dest, const std::string&, const std::string&) -> std::expected<void, std::string> {
                        // Empty workspace/repo scope is the hooks writer's
                        // own documented honest degrade (KaarneInitHooks.hpp)
                        // — this generic layer has no workspace/repo
                        // context of its own to bake in. `include_guard=
                        // false`: the guard used to be registered HERE, but this
                        // generator only runs when the primary checkout has
                        // no settings.json to copy — which in practice it
                        // always has, so the guard never reached a single
                        // worker. The guards now have ONE unconditional home,
                        // ensure_worktree_guard_hooks (settings.local.json),
                        // called by provision_worktree after this loop.
                        if (write_claude_settings_hooks(dest, "", "", /*include_guard=*/false) != 0)
                        {
                            return std::unexpected("write_claude_settings_hooks failed for " + dest);
                        }
                        return {};
                    },
                    /*refresh_when_source_differs=*/true},
                {".claude/settings.local.json", nullptr},
                {".codex/config.toml", nullptr},
                {"AGENTS.md", nullptr},
                {"CLAUDE.local.md", nullptr},
                {".env", nullptr},
            };
        }

        // Registers the PreToolUse guard hooks (kaarne-guard-git, kaarne-guard-
        // kill) in `<worktree_path>/.claude/settings.local.json`, merged into
        // whatever is already there (KaarneInitHooks.hpp's
        // write_claude_guard_hooks). Role-agnostic on purpose: provisioning
        // happens before, and independently of, the role that launches into
        // the worktree, and both scripts decide at hook-fire time from
        // KAARNE_AGENT_ROLE (git guard: Chief exempt, Verifier only an
        // attested `merge --ff-only`, every other role denied; kill guard: no
        // exemption at all).
        //
        // Two honest skips, never failures:
        //   - `<worktree_path>/.git` is a DIRECTORY: this is a primary
        //     checkout, not a linked worktree (ToolsBuild.cpp's launcher
        //     self-heal calls provision_worktree(working_path, working_path),
        //     and working_path can be the primary). A human's own checkout is
        //     never guarded against itself (KaarneInitHooks.hpp's include_guard
        //     comment — same rule).
        //   - a guard's script is not checked out in this worktree
        //     (packaging/hooks/<script> missing: a foreign repo, or a ref from
        //     before the script existed) — registering a command that cannot
        //     run would only fail OPEN with a "hook error" on every Bash call,
        //     so that guard is left out rather than faked.
        [[nodiscard]] std::expected<void, std::string> ensure_worktree_guard_hooks(const std::filesystem::path& worktree_path)
        {
            std::error_code ec;
            if (std::filesystem::is_directory(worktree_path / ".git", ec) && !ec)
            {
                return {};
            }
            const std::filesystem::path hooks_dir = worktree_path / "packaging" / "hooks";
            // The kaarne-* file name only; a checkout holding only an other-brand hook file
            // was refused before this runs (refuse_checkout_without_hook_files, provision_worktree's first step).
            const auto present = [&](const char* name) {
                std::error_code file_ec;
                return std::filesystem::is_regular_file(hooks_dir / name, file_ec) && !file_ec;
            };
            const bool git_guard = present("kaarne-guard-git.sh");
            const bool kill_guard = present("kaarne-guard-kill.sh");
            if (!git_guard && !kill_guard)
            {
                return {};
            }
            return write_claude_guard_hooks((worktree_path / ".claude" / "settings.local.json").string(), git_guard, kill_guard);
        }

        // Same shape as
        // ensure_worktree_guard_hooks just above (same two honest skips:
        // a primary checkout's own `.git` DIRECTORY is never guarded/
        // reported against itself; the script not being checked out in
        // this worktree at all means registering a command that can't run
        // would only fail OPEN with a "hook error" on every denial,
        // rather than actually reporting anything), registering the
        // PermissionDenied hook (KaarneInitHooks.cpp's own
        // write_claude_denial_hook) instead of the PreToolUse guards.
        // Kept as its own function rather than folded into
        // ensure_worktree_guard_hooks: that function's git_guard/
        // kill_guard booleans are each keyed off a DIFFERENT script's own
        // presence, and this is a third, independent script/condition —
        // adding a third boolean there would blur what is already a
        // slightly overloaded name.
        [[nodiscard]] std::expected<void, std::string> ensure_worktree_denial_hook(const std::filesystem::path& worktree_path)
        {
            std::error_code ec;
            if (std::filesystem::is_directory(worktree_path / ".git", ec) && !ec)
            {
                return {};
            }
            ec.clear();
            const bool denial_script = std::filesystem::is_regular_file(worktree_path / "packaging" / "hooks" / "kaarne-report-denial.sh", ec) && !ec;
            if (!denial_script)
            {
                return {};
            }
            return write_claude_denial_hook((worktree_path / ".claude" / "settings.local.json").string());
        }

        // ============================================================
        // The build-dir LIFECYCLE rule,
        // consolidated in one place. Every function below this point
        // that creates, resolves, or deletes a central build directory
        // (`build_root()/<repo-slug>/<branch-slug>`)
        // implements exactly this rule; nothing here is new behavior —
        // this comment exists because the rule was previously scattered
        // across four separate header comments (provision_worktree,
        // remove_worktree, reap_one_worktree, reap_worktrees) with no
        // single place confirming they actually agree.
        //
        //   CREATE: provision_worktree (below, via ensure_worktree_build_
        //   link) is the ONLY call site that ever creates
        //   `<worktree>/build` as a junction — one call, every worktree,
        //   unconditional (never clobbers a real dir or an existing link
        //   already there).
        //
        //   DELETE — three real call sites, one shared mechanism:
        //     1. `Server::try_cleanup_worktree` (ApiRoutes.cpp, the
        //        /stop, /kill, /delete and cascade routes' own cleanup)
        //        calls reap_one_worktree, which
        //        unlinks the junction ONLY if the worktree
        //        itself is going away (junction first, then the CENTRAL
        //        content); a surviving worktree keeps its junction, and
        //        the startup reconcile also keeps its central content.
        //     2. `--reap-worktrees` (AdminCli.cpp) and the daemon's own
        //        daily background tick (Server.cpp's worktree-reap-tick
        //        thread) both call reap_worktrees, which delegates each
        //        registered worktree's own build/ to reap_one_worktree —
        //        the identical two-step delete just above, not a second
        //        implementation.
        //     3. The `git` MCP tool's `worktree_remove` action
        //        (ToolsGit.cpp) calls remove_worktree DIRECTLY, not
        //        reap_one_worktree — this is the ONE path that removes
        //        only the junction ENTRY (remove_worktree's own doc
        //        comment) and deliberately does NOT delete the central
        //        directory's content. This is intentional, not a gap:
        //        that action is a manual, immediate "get rid of this one
        //        worktree" operator command with no session-lifecycle
        //        context to decide whether the build output is worth
        //        keeping for a future worktree on the same branch-slug;
        //        leaving the central content behind is the same "when in
        //        doubt, don't delete" bias as everything else in this
        //        file, and the RECONCILE step below closes it out on its
        //        own on the next sweep.
        //
        //   RECONCILE (dangling either direction): reap_worktrees' own
        //   THIRD pass (see its header comment) lists every immediate
        //   subdirectory of `build_root()/<repo-slug>` and reclaims any
        //   whose branch-slug name doesn't match a worktree it just
        //   processed (registered or stray) in the first two passes —
        //   this is what closes the gap case 3 above leaves open, AND
        //   the case of a worktree removed by some OTHER means entirely
        //   (`git worktree remove` called directly, bypassing this
        //   module). The daily background tick means this reconciliation
        //   runs unattended, not only when an operator happens to run
        //   `--reap-worktrees` by hand. A dangling `<worktree>/build`
        //   junction whose target has already been removed (the reverse
        //   direction: content gone, link still present) is not a
        //   separate case needing its own repair — the junction is
        //   detected (is_reparse_point) and read (read_symlink) exactly
        //   the same whether or not its target currently exists;
        //   worktree_disk_usage_bytes of a missing target is an honest
        //   0, and the launch/build heal (ensure_worktree_build_link_if_
        //   provisioned) recreates the target directory -- or, when the
        //   link names another place than this worktree's central dir
        //   (a build root that moved), re-points the link instead.
        // ============================================================

        // The deterministic "where would
        // this worktree's build dir live centrally" candidate:
        // `build_root() / repo-slug / branch-slug`, computed purely from
        // `worktree_path`'s own shape (see worktree_build_dir's — the
        // ONLY other caller — own header comment for the full reasoning).
        // Factored out so reap_worktrees' own stray-central-dir sweep can
        // ask "what branch-slug would THIS worktree claim" without
        // duplicating the derivation a second time and risking drift.
        //
        // The folder name is capped at
        // kMaxCentralBuildDirNameLen. central_build_dir_uncapped is the name
        // without the cap -- what a worktree built before it has on disk.
        [[nodiscard]] std::filesystem::path central_build_dir_uncapped(const std::filesystem::path& worktree_path)
        {
            std::string repo_slug = sanitize_identifier(utf8_string(worktree_path.parent_path().filename()));
            if (repo_slug.empty())
            {
                repo_slug = "repo";
            }
            std::string branch_slug = sanitize_identifier(utf8_string(worktree_path.filename()));
            if (branch_slug.empty())
            {
                branch_slug = "worktree";
            }
            return build_root() / repo_slug / branch_slug;
        }

        // Pure function of the name: <= 27 unchanged, else its first 18
        // characters + '-' + fnv1a_hex8 of the whole name (= 27), so two names
        // that share their first 27 characters get different folders. Hashed
        // in path_key form: another spelling of the same folder (Windows) is
        // the same build dir.
        [[nodiscard]] std::filesystem::path central_build_dir_candidate(const std::filesystem::path& worktree_path)
        {
            std::filesystem::path dir = central_build_dir_uncapped(worktree_path);
            const std::string name = utf8_string(dir.filename());
            if (name.size() <= kMaxCentralBuildDirNameLen)
            {
                return dir;
            }
            constexpr std::size_t kHashSuffixLen = 9; // '-' + 8 hex digits
            dir.replace_filename(
                path_from_utf8(name.substr(0, kMaxCentralBuildDirNameLen - kHashSuffixLen) + "-" + fnv1a_hex8(Platform::path_key(name))));
            return dir;
        }

        [[nodiscard]] std::string normalize_for_link_compare(const std::filesystem::path& path); // defined with the age reaper below

        // Two spellings of one folder (separators, case on Windows, the NT
        // prefix of a junction target, a symlinked parent); neither has to exist.
        [[nodiscard]] bool same_build_dir(const std::filesystem::path& a, const std::filesystem::path& b)
        {
            if (normalize_for_link_compare(a.lexically_normal()) == normalize_for_link_compare(b.lexically_normal()))
            {
                return true;
            }
            std::error_code a_ec;
            std::error_code b_ec;
            const auto resolved_a = std::filesystem::weakly_canonical(a, a_ec);
            const auto resolved_b = std::filesystem::weakly_canonical(b, b_ec);
            return !a_ec && !b_ec && normalize_for_link_compare(resolved_a) == normalize_for_link_compare(resolved_b);
        }

        // What sits at <worktree>/build, when it is a link whose target can be
        // read; `target` empty otherwise (nothing, a real directory, an
        // unreadable link -- all left alone).
        struct WorktreeBuildLink
        {
            std::filesystem::path target;
            bool target_exists = false;
            // The target is not this worktree's central dir under the CURRENT
            // build_root() (roots moved by configuration). A
            // live folder under the name without the cap still counts as its
            // central dir: it was built before the cap and keeps working.
            bool stale = false;
        };

        [[nodiscard]] WorktreeBuildLink read_worktree_build_link(const std::filesystem::path& worktree_path)
        {
            WorktreeBuildLink link;
            const std::filesystem::path link_path = worktree_path / "build";
            if (!is_reparse_point(link_path))
            {
                return link;
            }
            std::error_code read_ec;
            const std::filesystem::path target = std::filesystem::read_symlink(link_path, read_ec);
            if (read_ec || target.empty())
            {
                return link;
            }
            link.target = target.is_absolute() ? target : (worktree_path / target).lexically_normal();
            std::error_code exists_ec;
            link.target_exists = std::filesystem::exists(link.target, exists_ec) && !exists_ec;
            link.stale = !same_build_dir(link.target, central_build_dir_candidate(worktree_path)) &&
                !(link.target_exists && same_build_dir(link.target, central_build_dir_uncapped(worktree_path)));
            return link;
        }

        // Where this worktree's build dir is once its link was healed.
        [[nodiscard]] std::filesystem::path healed_worktree_build_dir(const std::filesystem::path& worktree_path)
        {
            return read_worktree_build_link(worktree_path).stale ? central_build_dir_candidate(worktree_path) : worktree_build_dir(worktree_path);
        }

        // The central dir the reapers may treat as this worktree's own: the one
        // without the cap when its link names that one, else the candidate.
        [[nodiscard]] std::filesystem::path owned_central_build_dir(const std::filesystem::path& worktree_path)
        {
            const std::filesystem::path uncapped = central_build_dir_uncapped(worktree_path);
            const WorktreeBuildLink link = read_worktree_build_link(worktree_path);
            return !link.target.empty() && same_build_dir(link.target, uncapped) ? uncapped : central_build_dir_candidate(worktree_path);
        }

        // Removes the link ENTRY at `link_path`, never what it points at: asked
        // to be a link right here, and std::filesystem::remove (never
        // remove_all) deletes the entry itself and refuses a directory with
        // content, should a real one have taken its place.
        [[nodiscard]] std::expected<void, Error> remove_link_entry(const std::filesystem::path& link_path)
        {
            if (!is_reparse_point(link_path))
            {
                return std::unexpected(Error{.code = 0, .message = utf8_string(link_path) + " is not a link -- not removed"});
            }
            std::error_code ec;
            std::filesystem::remove(link_path, ec);
            if (ec)
            {
                return std::unexpected(Error{.code = 0, .message = "could not remove the link " + utf8_string(link_path) + ": " + ec.message()});
            }
            return {};
        }

        // Re-points a stale <worktree>/build link at the candidate under the
        // current build root (created first). The old target is neither
        // created, written nor removed. No-op for anything that is not stale.
        [[nodiscard]] std::expected<void, Error> repoint_stale_build_link(const std::filesystem::path& worktree_path)
        {
            // Leaf lock (filesystem calls only): a launch and a build job may
            // heal the same worktree at once.
            static std::mutex repoint_mutex;
            const std::lock_guard<std::mutex> lock(repoint_mutex);
            if (!read_worktree_build_link(worktree_path).stale)
            {
                return {};
            }
            const std::filesystem::path link_path = worktree_path / "build";
            const std::filesystem::path central_dir = central_build_dir_candidate(worktree_path);
            std::error_code ec;
            std::filesystem::create_directories(central_dir, ec);
            if (ec)
            {
                return std::unexpected(
                    Error{.code = 0, .message = "repoint_stale_build_link: could not create " + utf8_string(central_dir) + ": " + ec.message()});
            }
            if (auto removed = remove_link_entry(link_path); !removed)
            {
                return std::unexpected(Error{.code = 0, .message = "repoint_stale_build_link: " + removed.error().message});
            }
            if (!create_junction(link_path, central_dir))
            {
                const WorktreeBuildLink now = read_worktree_build_link(worktree_path); // another process may have made it
                if (now.target.empty() || now.stale)
                {
                    return std::unexpected(Error{.code = 0,
                        .message = "repoint_stale_build_link: could not link " + utf8_string(link_path) + " -> " + utf8_string(central_dir)});
                }
            }
            return {};
        }

        // provision_worktree's own two new
        // steps (see provision_worktree's header comment). Never clobbers
        // a real directory at `<worktree_path>/build`, nor a link that
        // names this worktree's central dir — create_junction itself
        // already refuses to create a directory where one exists, but this
        // checks first so "already present" is an honest no-op, the same
        // convention provisioning_manifest() itself uses, rather than
        // surfacing create_junction's own failure as an error. A link that
        // names another place (the build root moved) is re-pointed first,
        // so the create_directories below never goes through it.
        [[nodiscard]] std::expected<void, Error> ensure_worktree_build_link(const std::filesystem::path& worktree_path)
        {
            if (auto repointed = repoint_stale_build_link(worktree_path); !repointed)
            {
                return std::unexpected(repointed.error());
            }
            const std::filesystem::path central_dir = worktree_build_dir(worktree_path);
            std::error_code ec;
            std::filesystem::create_directories(central_dir, ec);
            if (ec)
            {
                return std::unexpected(Error{
                    .code = 0, .message = "ensure_worktree_build_link: could not create " + utf8_string(central_dir) + ": " + ec.message()});
            }

            // The folder says who it is for --
            // kind session-build, owned by this worktree path (the session
            // join key). Best-effort and idempotent: a
            // re-entry (resume, heal) keeps an existing valid manifest, and
            // a failure is only logged -- it never fails provisioning.
            (void)record_dir_manifest(central_dir,
                DirManifestSpec{.kind = DirKind::SessionBuild,
                    .made_by = DirMadeBy::Daemon,
                    .owner_working_dir = worktree_path,
                    .repo = utf8_string(central_dir.parent_path().filename()),
                    .label = utf8_string(central_dir.filename())},
                "ensure_worktree_build_link");

            const std::filesystem::path link_path = worktree_path / "build";
            std::error_code link_ec;
            const auto link_status = std::filesystem::symlink_status(link_path, link_ec);
            if (!link_ec && std::filesystem::exists(link_status))
            {
                return {}; // already present (plain dir, prior link, ...) -- honest no-op
            }

            if (!create_junction(link_path, central_dir))
            {
                return std::unexpected(Error{
                    .code = 0,
                    .message = "ensure_worktree_build_link: could not link " + utf8_string(link_path) + " -> " + utf8_string(central_dir)});
            }
            return {};
        }

        // The two subdirectories cache_root() (Worktree.hpp)
        // promises exist: <root>/sccache (SCCACHE_DIR, sccache's own
        // on-disk object store) and <root>/cpm (CPM_SOURCE_CACHE, the 11
        // dependency sources shared across every worktree).
        // Called from provision_worktree on every provisioning pass, same
        // idempotent "create_directories is a no-op if already there"
        // shape as ensure_worktree_build_link's own central-dir creation
        // just above — a real mkdir failure (disk full, permissions) is a
        // genuine infrastructure problem and IS surfaced to the caller's
        // failures list, unlike sccache's own absence below.
        [[nodiscard]] std::expected<void, Error> ensure_cache_subdirs()
        {
            const std::filesystem::path root = cache_root();
            for (const char* leaf : {"sccache", "cpm"})
            {
                std::error_code ec;
                std::filesystem::create_directories(root / leaf, ec);
                if (ec)
                {
                    return std::unexpected(
                        Error{.code = 0, .message = "ensure_cache_subdirs: could not create " + utf8_string(root / leaf) + ": " + ec.message()});
                }
            }
            return {};
        }

        // The ONE well-known path Kaarne's own
        // `/d1trimfile`-patched sccache fork lives at when installed (see
        // the PROVENANCE.txt its installer, packaging/windows/install-sccache-fork.ps1,
        // writes beside it, for the fork/build history). Named `sccache.exe`, deliberately NOT
        // a suffixed name such as `sccache-kaarne.exe`: sccache's own cmdline.rs compares argv[0]'s
        // file_stem against its literal CARGO_PKG_NAME ("sccache") to
        // decide whether it's been copied/symlinked under a compiler's
        // own name, and a binary with a suffixed name fails that
        // check on EVERY invocation, sending it down the "I've been
        // renamed to impersonate a compiler" branch -- which for this
        // binary means it tries to compile using itself as the compiler,
        // recursing without bound (spawning more and more processes from
        // one `--version` call; the rename alone fixes it, same bytes). Shared by
        // resolve_sccache_executable() (prefers this path over PATH/
        // winget/cargo when it exists) and write_cmake_user_presets()
        // (gates the `/d1trimfile` CMAKE_C_FLAGS/CMAKE_CXX_FLAGS addition
        // and SCCACHE_BASEDIRS on the resolved sccache being EXACTLY this
        // binary -- stock sccache would refuse the `/d1trimfile` flag
        // outright, making every TU non-cacheable, worse than today).
        [[nodiscard]] std::filesystem::path kaarne_sccache_fork_path(const std::filesystem::path& cache_root_dir)
        {
            return cache_root_dir / "bin" / "sccache.exe";
        }

        // The per-worktree literal
        // SCCACHE_BASEDIRS pair (`{worktree_path, central_build_dir}`) only
        // ever helped a PRIVATE server started with both worktrees already
        // named in its own env; the shared, long-lived port-4227 server is
        // started once by whichever process gets there first (the
        // daemon's own cache_stats(), env carrying no basedirs at all)
        // and a static list can never cover a worktree created after that
        // server started. Kaarne's sccache fork (the d1trimfile branch)
        // accepts a `*` wildcard segment
        // in a basedir -- exactly one path COMPONENT, never crossing a
        // separator -- so `<worktrees_root>/*/*` matches every `<repo>/
        // <slug>` combination Kaarne ever provisions under `worktrees_root`,
        // present or future, with the SAME two basedir entries every single
        // worktree/build agrees on. `path / "*" / "*"` appends two literal
        // `*` path components -- std::filesystem::path never interprets
        // `*` itself, so this is exactly `<root>\*\*` on Windows, matching
        // the fork's own glob grammar byte-for-byte once generic_separators
        // formats it.
        [[nodiscard]] std::vector<std::filesystem::path> kaarne_sccache_basedir_globs()
        {
            return {central_worktrees_root() / "*" / "*", build_root() / "*" / "*"};
        }

        // Forward-declared here (defined below, next to the launcher-
        // rendering helpers that were its first users) so write_cmake_
        // user_presets can also use it for the Kaarne-fork-only
        // `/d1trimfile` CMAKE_C_FLAGS/CMAKE_CXX_FLAGS value:
        // that value must be backslash-form to match __FILE__'s own
        // resolved path text, unlike every other path in that preset
        // (which use generic_separators — see write_cmake_user_presets'
        // own comment on why the two must not be interchanged here).
        [[nodiscard]] std::string windows_path(const std::filesystem::path& p);

        // The generated, non-committed CMakePresets file —
        // `binaryDir` points at the SAME central directory the junction
        // above aliases `<worktree_path>/build` to, for any tool that
        // drives CMake via `--preset` rather than `-S . -B build`. Ninja
        // (principle: zero project edits — a generated, non-committed
        // CMakeUserPresets.json picks Ninja and the central build dir). Always rewritten (same "pure Kaarne-synthesized
        // infrastructure" reasoning as the daemon sidecar above) — a
        // hand-edited CMakeUserPresets.json isn't a thing this scheme
        // supports, same as `.mcp.json`.
        //
        // This extends it with the shared
        // compiler cache, entirely through the preset's own
        // `cacheVariables`/`environment` blocks (CMake ≥ 3.21, this
        // preset's own declared minimum) — never a project-file edit, per
        // the zero-project-edits principle. The preset route is chosen
        // over a `CMAKE_PROJECT_INCLUDE`-shipped `kaarne-cache.cmake`
        // because everything needed (a compiler launcher, one
        // policy default, two cache variables, two env vars) is expressed
        // natively by presets with no CMake script logic required; a
        // shipped .cmake include stays the documented fallback for
        // anything a future ecosystem needs that presets truly can't
        // express:
        //   - `CMAKE_C_COMPILER_LAUNCHER`/`CMAKE_CXX_COMPILER_LAUNCHER` =
        //     sccache's resolved ABSOLUTE path (resolve_sccache_executable
        //     above) — omitted entirely when sccache can't be found
        //     anywhere, so an unconfigured machine still builds, just
        //     uncached (it must never fail the launch; see
        //     provision_worktree's own comment for why this must never
        //     become a `failures` entry).
        //   - `CMAKE_MSVC_DEBUG_INFORMATION_FORMAT=Embedded` (/Z7,
        //     the one format both sccache and ccache accept;
        //     /Zi's compiler-written PDB is a side output neither cache
        //     can key on) plus `CMAKE_POLICY_DEFAULT_CMP0141=NEW`, since
        //     this project's own `cmake_minimum_required(VERSION
        //     3.12...4.0)` (CMakeLists.txt:7) sets the effective policy
        //     version to 3.12 — CMP0141 (introduced 3.24, this variable
        //     only takes effect under its NEW behavior, default as of
        //     3.25) would otherwise silently stay OLD and this variable
        //     would do nothing, on Kaarne's own repo AND on any foreign
        //     repo launched with an equally old minimum. Baked in as
        //     a cache variable exactly because this is "the flag-rewrite
        //     path that will be exercised on foreign repos" —
        //     general, not Kaarne-specific.
        //   - `CPM_SOURCE_CACHE` = `<cache-root>/cpm`, so the CPM
        //     dependency sources download and
        //     extract once for every worktree on this machine, not once
        //     per worktree.
        //   - `environment.SCCACHE_DIR`/`SCCACHE_CACHE_SIZE` = `<cache-
        //     root>/sccache` and `20G` — sccache reads
        //     these from its OWN process environment, not a CMake cache
        //     variable, so they belong in the preset's `environment`
        //     block rather than `cacheVariables`.
        // A second `kaarne-central-build-zi` preset configures into a
        // SIBLING directory (`<central_build_dir>-zi`) rather than the same
        // one, so switching between the two presets never forces a full
        // reconfigure/rebuild of the other. Originally this
        // overrode the debug-format variable to ProgramDatabase (/Zi); see
        // the comment right where this preset is built, below
        // — that format's shared, compiler-written PDB can hit
        // C1041 under Ninja's parallel compiles even with CMake's own
        // automatic /FS already applied, so it was switched to Embedded
        // (/Z7), same as the base preset, which has no shared PDB to race
        // over.
        // Split out of what
        // used to be write_cmake_user_presets' own body so refresh_
        // worktree_presets (below, PUBLIC — declared in Worktree.hpp) can
        // generate the exact same content write_cmake_user_presets would
        // write WITHOUT touching disk, compare it against whatever's
        // already on disk, and skip the write when nothing changed. Every
        // byte this returns (including the trailing "\n") is exactly what
        // write_cmake_user_presets used to hand `std::ofstream::operator<<`
        // directly — a diff against the file's own current bytes is a
        // sound "would this write change anything" test, no separate
        // canonicalization needed on either side.
        [[nodiscard]] std::expected<std::string, Error> build_cmake_user_presets_content(
            const std::filesystem::path& worktree_path, const std::filesystem::path& central_build_dir,
            const std::filesystem::path& cache_root_dir, const std::optional<std::filesystem::path>& sccache_path,
            bool log_sccache_resolution)
        {
            if (log_sccache_resolution)
            {
                if (sccache_path)
                {
                    std::cerr << "[kaarne] provision_worktree: sccache resolved at " << utf8_string(*sccache_path)
                              << " -- compiler cache enabled in the generated preset" << std::endl;
                }
                else
                {
                    std::cerr << "[kaarne] provision_worktree: sccache not found on PATH or any documented fallback location -- "
                                 "generating CMakeUserPresets.json WITHOUT a compiler launcher (build will work, just uncached)"
                              << std::endl;
                }
            }

            // true only when the resolved
            // sccache IS Kaarne's own /d1trimfile-patched fork at
            // kaarne_sccache_fork_path() -- never for a stock sccache found
            // on PATH/winget/cargo, which would refuse the `/d1trimfile`
            // flag outright (its MSVC arg parser doesn't recognize it,
            // misclassifying the call as "multiple input files" -- see
            // kaarne_sccache_fork_path()'s own comment) and turn every
            // single TU non-cacheable -- strictly worse than today's
            // baseline. Gates BOTH the CMAKE_C_FLAGS/CMAKE_CXX_FLAGS
            // `/d1trimfile` addition below and SCCACHE_BASEDIRS together,
            // since BASEDIRS alone (without the flags) has zero effect on
            // the underlying __FILE__-content leak.
#ifdef _WIN32
            const bool using_kaarne_sccache =
                sccache_path.has_value() && std::filesystem::absolute(*sccache_path).lexically_normal() ==
                                                 std::filesystem::absolute(kaarne_sccache_fork_path(cache_root_dir)).lexically_normal();
#else
            const bool using_kaarne_sccache = false;
            // off Windows there is no Kaarne
            // sccache fork, so no cross-worktree compile-cache sharing in v1.
            // Say so LOUDLY, once per process, in server.log and on stderr --
            // never silently build uncached-per-worktree.
            static std::atomic<bool> warned_no_shared_compile_cache{false};
            if (!warned_no_shared_compile_cache.exchange(true))
            {
                const std::string warning =
                    "WARNING compile-cache: cross-worktree compile-cache sharing is UNAVAILABLE on this platform (v1) -- each "
                    "worktree compiles with its own cache state; expect full rebuilds per worktree";
                std::cerr << "[kaarne] " << warning << std::endl;
                kaarne::append_server_log_line(warning);
            }
#endif

            nlohmann::json cache_variables{
                {"CMAKE_MSVC_DEBUG_INFORMATION_FORMAT", "Embedded"},
                {"CMAKE_POLICY_DEFAULT_CMP0141", "NEW"},
                {"CPM_SOURCE_CACHE", generic_separators(cache_root_dir / "cpm")},
                // opt-in guard for CPM.cmake's own local
                // patch (Cmake/CPM.cmake, "kaarne local patch").
                // Only Kaarne's own generated presets/launchers may set this ON --
                // never CMakeLists.txt/CMakePresets.json (zero-project-edits
                // principle) -- because it is only safe when Kaarne's own
                // reaper/provisioning are the sole writers of CPM_SOURCE_CACHE.
                // The new spelling only. A checkout from
                // before the CMake rename no longer trusts the source cache (slower,
                // not wrong); its build is refused anyway (refuse_checkout_with_old_preset).
                {"KAARNE_CPM_TRUST_SOURCE_CACHE", "ON"},
            };
            if (sccache_path)
            {
                const std::string launcher = generic_separators(*sccache_path);
                cache_variables["CMAKE_C_COMPILER_LAUNCHER"] = launcher;
                cache_variables["CMAKE_CXX_COMPILER_LAUNCHER"] = launcher;
            }

#ifdef _WIN32
            if (using_kaarne_sccache)
            {
                // The actual fix for the __FILE__-content leak --
                // MSVC's undocumented `/d1trimfile:
                // <match>=<replacement>` rewrites __FILE__ expansions
                // during preprocessing so the preprocessed text (what
                // sccache hashes for MSVC -- it has no direct mode) is
                // byte-identical across worktrees. The VALUE must be the
                // exact backslash-separated Windows path MSVC itself
                // resolves (windows_path(), NOT generic_separators()) --
                // it's matched textually against __FILE__'s own resolved
                // absolute path text, which is backslash-form (as in
                // cl.exe -EP output); a forward-slash value here
                // would simply never match and silently do nothing.
                // Trimmed to empty (trailing `=`, no replacement text).
                //
                // Set on CMAKE_C_FLAGS_INIT/CMAKE_CXX_FLAGS_INIT, NOT
                // CMAKE_C_FLAGS/CMAKE_CXX_FLAGS (doing that breaks a build
                // with doctest's own "Exceptions are
                // disabled!" static_assert).
                // A preset's `cacheVariables` entry seeds a cache variable
                // exactly like `-D` on the command line: setting the FINAL
                // `CMAKE_CXX_FLAGS` cache variable directly PREEMPTS
                // CMake's own Windows-MSVC platform module entirely, which
                // otherwise seeds that same cache variable's default from
                // `CMAKE_CXX_FLAGS_INIT` (CMakeCXXInformation.cmake) --
                // silently losing MSVC's own out-of-the-box `/EHsc` (and
                // `/DWIN32 /D_WINDOWS`) for every project using this
                // preset, a correctness break far worse than the leak this
                // fix exists to prevent, and one the "zero project
                // edits, works for any foreign repo" criterion
                // explicitly can't tolerate. `_INIT` variables are
                // exactly the mechanism CMake ships for additive seeding:
                // Windows-MSVC.cmake builds its own defaults via `string(
                // APPEND CMAKE_${lang}_FLAGS_INIT ...)`, so a value already
                // present there from this preset survives
                // (`CMAKE_CXX_FLAGS` ends up "/d1trimfile:...
                // /DWIN32 /D_WINDOWS /EHsc" -- both halves, not one).
                //
                // The
                // replacement text is EMPTY, which is the whole
                // point -- it makes the preprocessed text (and therefore
                // sccache's MSVC hash key, which has no direct mode) BYTE-
                // IDENTICAL across every worktree, so a compile in worktree
                // B can cache-HIT an entry a DIFFERENT worktree A originally
                // wrote. That's cheap, but a stock sccache replays
                // the ORIGINAL compile's captured stdout verbatim on every
                // hit (compiler.rs get_cached_or_compile, `stdout:
                // entry.get_stdout()`) -- including its `/showIncludes`
                // "Note: including file:" lines, which are NOT trimmed by
                // `/d1trimfile` (only __FILE__ macro expansions are). So a
                // hit born in worktree A hands worktree B's own ninja
                // invocation A's real
                // absolute header paths. Ninja (`deps = msvc`) records
                // exactly what it's told, so worktree B's deps log entry for
                // that object ends up pointing INTO WORKTREE A. If worktree
                // B later edits its own copy of that header, worktree A's
                // copy is untouched, ninja sees no newer input, and B's
                // object is silently never rebuilt ("ninja: no work to do",
                // the .obj NOT recompiled) -- a stale-header build or a
                // crash from a stale object.
                //
                // A WORKTREE-UNIQUE replacement text (this worktree's own
                // sanitized directory name) instead of shared-empty would
                // close the correctness gap too, but at the cost of most of
                // the cross-worktree cache-hit-rate gain
                // -- a compile could then only ever
                // cache-hit an entry THIS SAME worktree wrote.
                //
                // The shared-empty replacement is safe
                // because Kaarne's own sccache fork (the d1trimfile branch,
                // REQUIRES a build with the stdout fix, resolved via
                // using_kaarne_sccache above / kaarne_sccache_fork_path()) no
                // longer replays a cache hit's stdout verbatim for MSVC:
                // compiler.rs's get_cached_or_compile now splices THIS
                // invocation's own real `/showIncludes` notes into the
                // returned stdout on a hit, and forces a MISS instead of a
                // hit when it has no local `/showIncludes` output to splice
                // in (extends the .d-depfile guard upstream already had for
                // GCC/Clang to MSVC's stdout-embedded mechanism). A hit born
                // in worktree A can therefore no longer hand worktree B
                // A's own header paths -- B's ninja deps log always ends up
                // pointing at B's own real files, whether the object came
                // from a genuine local compile or a cross-worktree hit.
                // That keeps the cross-worktree hit rate
                // dependency-tracking-safe.
                //
                // This shared-empty choice is only correct paired with the fork install:
                // it must never ship to a machine whose `C:\Projects\ws\cache\
                // bin\sccache.exe` predates that fix (an unfixed fork would
                // silently reopen the exact stale-deps hazard
                // this comment describes above): install the fixed fork
                // first, then merge.
                const std::string trim_flags =
                    "/d1trimfile:" + windows_path(worktree_path) + "= /d1trimfile:" + windows_path(central_build_dir) + "=";
                cache_variables["CMAKE_C_FLAGS_INIT"] = trim_flags;
                cache_variables["CMAKE_CXX_FLAGS_INIT"] = trim_flags;
            }
#endif

            const SccacheEnvironment sccache_env = using_kaarne_sccache
                                                        ? sccache_environment(cache_root_dir, kaarne_sccache_basedir_globs())
                                                        : sccache_environment(cache_root_dir);
            nlohmann::json environment{
                {"SCCACHE_DIR", generic_separators(sccache_env.dir)},
                {"SCCACHE_CACHE_SIZE", sccache_env.cache_size},
                {"SCCACHE_SERVER_PORT", sccache_env.server_port},
            };
            if (sccache_env.basedirs)
            {
                // This originally put THIS worktree's own two literal
                // paths here -- what actually makes the `/d1trimfile`
                // flag's value (which embeds an absolute, per-worktree
                // path) cross-worktree-cacheable at all, by stripping it
                // back out of the hashed argument list (upstream).
                // SCCACHE_BASEDIRS is read by the
                // sccache SERVER at spawn time, not the client -- against
                // Kaarne's shared, long-lived port-4227 server (started once
                // by whichever process gets there first, almost never THIS
                // worktree's own build) a per-worktree literal pair is a
                // client-side no-op. `kaarne_sccache_basedir_globs()` above
                // gives every worktree of every repo the SAME two glob
                // entries instead, so on the rare path where this build's
                // own client ends up being the one to spawn the server (the
                // daemon's own ensure_kaarne_sccache_server, is the
                // primary mechanism -- see cache_stats()/provision_worktree
                // below), it still spawns with a genuinely useful value
                // instead of a wrong one.
                //
                // With `trim_flags` above shared-empty (see its own
                // comment), BASEDIRS does its original job:
                // stripping the flag's own per-worktree absolute-path
                // VALUE back out of the hashed argument list is exactly
                // what makes a `/d1trimfile`-bearing compile cross-worktree-
                // cacheable at all (upstream). It also does
                // its other job -- stripping worktree-specific `-I<path>`
                // entries out of the preprocessor-cache mode's own hash
                // key.
                environment["SCCACHE_BASEDIRS"] = *sccache_env.basedirs;
            }
            if (sccache_env.used_s3_backend)
            {
                // opt-in shared backend, on top of (never
                // instead of) the local SCCACHE_DIR already set above --
                // see sccache_environment()'s own comment for why an
                // unreachable endpoint leaves these fields unset instead
                // of being written anyway.
                environment["SCCACHE_BUCKET"] = *sccache_env.s3_bucket;
                environment["SCCACHE_ENDPOINT"] = *sccache_env.s3_endpoint;
                if (sccache_env.s3_region)
                {
                    environment["SCCACHE_REGION"] = *sccache_env.s3_region;
                }
                environment["SCCACHE_S3_KEY_PREFIX"] = *sccache_env.s3_key_prefix;
                environment["SCCACHE_S3_USE_SSL"] = *sccache_env.s3_use_ssl ? "true" : "false";
            }

            // The first CLion
            // run against this preset configured it with CLion's own
            // bundled MinGW c++.exe instead of MSVC -- this repo (and the
            // launcher's own vcvars64 assumption baked into every /Z7 /
            // sccache /cl.exe flag above) only ever builds with MSVC.
            // CLion's own CMakePresets docs (jetbrains.com/help/clion/
            // cmake-presets.html) document a `vendor` block exactly for
            // this: `{"jetbrains.com/clion": {"toolchain": "<name>"}}`
            // names one of the IDE's own already-configured toolchains to
            // use for this preset, bypassing its own generic-CMakePresets
            // auto-detection (which has no way to know this repo needs
            // MSVC specifically). "Visual Studio" is CLion's own default
            // name for its auto-detected MSVC toolchain -- not a Kaarne
            // invention. Every other CMake implementation that doesn't
            // recognize `vendor` (raw cmake, VS Code's CMake Tools) just
            // ignores an unknown top-level key per the CMakePresets spec,
            // so this is additive, never a behavior change for anyone
            // else already building from this same preset.
            const nlohmann::json vendor{{"jetbrains.com/clion", nlohmann::json{{"toolchain", "Visual Studio"}}}};

            nlohmann::json base_preset{
                {"name", "kaarne-central-build"},
                {"displayName", "Kaarne central build dir + shared compiler cache"},
                {"generator", "Ninja"},
                {"binaryDir", generic_separators(central_build_dir)},
                {"cacheVariables", cache_variables},
                {"environment", environment},
                {"vendor", vendor},
            };

            const std::filesystem::path zi_build_dir =
                central_build_dir.parent_path() / (utf8_string(central_build_dir.filename()) + "-zi");
            nlohmann::json zi_preset = base_preset;
            zi_preset["name"] = "kaarne-central-build-zi";
            // This preset sets
            // CMAKE_MSVC_DEBUG_INFORMATION_FORMAT=Embedded (/Z7), exactly
            // what the base preset above already uses, for the exact same
            // reason the base preset's own comment gives ("/Z7, the one
            // format both sccache and ccache accept; /Zi's compiler-written
            // PDB is a side output neither cache can key on"). It used to
            // set ProgramDatabase (/Zi) -- a SIBLING binaryDir, same cache
            // wiring, opting INTO a compiler-written PDB shared across every
            // TU of a target, meant to be "/Zi reachable behind an option"
            // for richer post-mortem debugging. That shared PDB hits C1041
            // "cannot open program database ... multiple CL.EXE write to the
            // same .PDB" under Ninja's parallel compiles at this machine's
            // default -j (std::thread::hardware_concurrency()), even though
            // the compiler's own error text suggests adding /FS ("force
            // synchronous PDB writes", routes every writer through
            // mspdbsrv.exe instead of writing directly).
            //
            // /FS does not help: CMake's own Windows-MSVC-CXX.cmake / -C.cmake
            // (`_FS_${lang}`, any compiler >= MSVC 18.0/VS2013) already
            // bakes ` /FS` directly into the CMAKE_<LANG>_COMPILE_OBJECT
            // rule right after `/Fd<TARGET_COMPILE_PDB>`, for EVERY MSVC
            // compile, completely independent of this preset's own
            // CMAKE_C_FLAGS_INIT/CMAKE_CXX_FLAGS_INIT, and C1041 still
            // happens. So /FS is not missing; a second
            // CMAKE_CXX_FLAGS_INIT `/FS` appended by this generator would
            // be an inert duplicate, not a fix -- mspdbsrv.exe (one shared
            // instance, machine-wide) is the bottleneck at high
            // parallelism, /FS's own serialization notwithstanding.
            //
            // /Z7 embeds each TU's debug info directly
            // in its own .obj -- no shared PDB, no cross-TU write at all, so
            // there is nothing left for parallel compiles to race over.
            // This does make the -zi preset's own debug
            // format identical to the base preset's (both /Z7) -- the
            // preset is kept as a separate, named, sibling-binaryDir entry
            // regardless (its own reason to exist -- a second build dir
            // whose reconfigure/rebuild never forces a reconfigure/rebuild
            // of `kaarne-central-build` -- holds independent of debug
            // format), and its use as a load
            // generator depends on it continuing to exist and configure.
            zi_preset["displayName"] =
                "Kaarne central build dir (sibling dir), /Z7 (Embedded) -- switched from /Zi (ProgramDatabase) by "
                "/Zi's shared compiler PDB hit C1041 under Ninja's parallel compiles "
                "even with CMake's own automatic /FS already applied; /Z7 has no shared PDB to race over";
            zi_preset["binaryDir"] = generic_separators(zi_build_dir);

            // The Release configuration, in its
            // OWN sibling build dir (`<central>-release`, the directory the
            // launcher's `release` configuration builds with -- see
            // generate_kaarne_build_bat) so it never reconfigures or rebuilds
            // the default (Debug) dir. Same cache wiring as the base preset;
            // CMAKE_BUILD_TYPE is the only cache variable that differs, so the
            // default configuration's presets and sccache keys are untouched.
            // The MSVC /bigobj Release needs (C1128) lives in CMakeLists.txt.
            const std::filesystem::path release_build_dir =
                central_build_dir.parent_path() / (utf8_string(central_build_dir.filename()) + "-release");
            nlohmann::json release_preset = base_preset;
            release_preset["name"] = "kaarne-central-build-release";
            release_preset["displayName"] =
                "Kaarne central build dir (sibling dir), CMAKE_BUILD_TYPE=Release -- for measuring performance";
            release_preset["binaryDir"] = generic_separators(release_build_dir);
            release_preset["cacheVariables"]["CMAKE_BUILD_TYPE"] = "Release";

            // One family, the new names only. An earlier build wrote the same
            // three presets under the old names too, for checkouts whose .kaarne/build.json named them; such a checkout
            // is now refused before its build (refuse_checkout_with_old_preset), not configured into "no such preset".
            const nlohmann::json preset{
                {"version", 3},
                {"cmakeMinimumRequired", nlohmann::json{{"major", 3}, {"minor", 21}, {"patch", 0}}},
                {"configurePresets", nlohmann::json::array({base_preset, zi_preset, release_preset})},
            };

            return preset.dump(2) + "\n";
        }

        // Original entry point, unchanged behavior for every existing
        // caller in this TU (provision_worktree, write_build_presets_for_
        // checkout): always truncate-and-rewrite, log sccache resolution
        // every time — see provision_worktree's own "Idempotent by
        // construction" header comment for why an unconditional rewrite
        // here was always fine for THOSE two callers (both only ever run
        // once, at worktree/checkout creation, never on every relaunch).
        // refresh_worktree_presets below is the compare-then-write entry
        // point for the OTHER case: an already-
        // provisioned worktree being launched/resumed into, where an
        // unconditional rewrite on every single launch would force a full
        // CMake reconfigure every time even when nothing changed.
        [[nodiscard]] std::expected<void, Error> write_cmake_user_presets(
            const std::filesystem::path& worktree_path, const std::filesystem::path& central_build_dir,
            const std::filesystem::path& cache_root_dir, const std::optional<std::filesystem::path>& sccache_path)
        {
            auto content = build_cmake_user_presets_content(worktree_path, central_build_dir, cache_root_dir, sccache_path,
                /*log_sccache_resolution=*/true);
            if (!content)
            {
                return std::unexpected(content.error());
            }

            std::ofstream out(worktree_path / "CMakeUserPresets.json", std::ios::trunc);
            if (!out)
            {
                return std::unexpected(
                    Error{.code = 0, .message = "write_cmake_user_presets: could not open CMakeUserPresets.json for writing"});
            }
            out << *content;
            if (!out)
            {
                return std::unexpected(Error{.code = 0, .message = "write_cmake_user_presets: write failed"});
            }
            return {};
        }

        // Ensures `pattern` is present in this repo's own SHARED
        // `.git/info/exclude` (resolved via `git rev-parse --git-path
        // info/exclude`, run from `worktree_path` — works whether that's
        // the main checkout or a linked worktree, since `info/exclude`
        // lives in the COMMON .git dir either way: `git rev-parse
        // --path-format=absolute
        // --git-path info/exclude` from inside a linked worktree
        // resolves to the main checkout's own `.git/info/exclude`, never
        // a per-worktree copy). One entry here covers every worktree of
        // this repo, so this only actually WRITES the first time any
        // worktree is provisioned; every later call across every other
        // worktree is an idempotent no-op once the line is already there.
        // Best-effort: a failure here is reported like any other
        // provisioning step, but never prevents CMakeUserPresets.json
        // itself from working — an untracked file with no exclude entry
        // just shows up in `git status` as untracked, a cosmetic
        // annoyance, never data loss.
        [[nodiscard]] std::expected<void, Error> ensure_info_exclude_pattern(const std::filesystem::path& worktree_path, const std::string& pattern)
        {
            auto exclude_path_result = run_git(worktree_path, {"rev-parse", "--path-format=absolute", "--git-path", "info/exclude"});
            if (!exclude_path_result || exclude_path_result->first != 0)
            {
                return std::unexpected(Error{.code = 0, .message = "ensure_info_exclude_pattern: could not resolve info/exclude"});
            }
            std::string exclude_path_text = exclude_path_result->second;
            while (!exclude_path_text.empty() && (exclude_path_text.back() == '\n' || exclude_path_text.back() == '\r'))
            {
                exclude_path_text.pop_back();
            }
            const std::filesystem::path exclude_path = path_from_utf8(exclude_path_text);

            {
                std::ifstream existing(exclude_path);
                std::string line;
                while (existing && std::getline(existing, line))
                {
                    while (!line.empty() && line.back() == '\r')
                    {
                        line.pop_back();
                    }
                    if (line == pattern)
                    {
                        return {}; // already present -- idempotent no-op
                    }
                }
            }

            std::error_code dir_ec;
            std::filesystem::create_directories(exclude_path.parent_path(), dir_ec);
            std::ofstream out(exclude_path, std::ios::app);
            if (!out)
            {
                return std::unexpected(
                    Error{.code = 0, .message = "ensure_info_exclude_pattern: could not open " + utf8_string(exclude_path) + " for appending"});
            }
            out << pattern << "\n";
            if (!out)
            {
                return std::unexpected(Error{.code = 0, .message = "ensure_info_exclude_pattern: write failed"});
            }
            return {};
        }

        // The generated launcher pair is written as
        // kaarne-build.bat/.sh (the build tool spawns that name), so a worktree never shows an untracked launcher in
        // `git status` (is_worktree_clean, the reaper). The pair this build writes only. The
        // exclude file is the repository's own (info/exclude of the common git dir), so a repository a daemon of an
        // older build provisioned keeps the old-pair lines it already holds; nothing removes them.
        [[nodiscard]] std::expected<void, Error> ensure_launcher_exclude_patterns(const std::filesystem::path& worktree_path)
        {
            for (const char* pattern : {"kaarne-build.bat", "kaarne-build.sh"})
            {
                if (auto excluded = ensure_info_exclude_pattern(worktree_path, pattern); !excluded)
                {
                    return excluded;
                }
            }
            return {};
        }

        // The two generated launcher scripts
        // below turn a resolved kaarne::Build::BuildProfile into
        // something a worker can just run, with zero rediscovery of the
        // MSVC/vcvars/cache recipe.
        // Everything below is pure string rendering — no filesystem I/O,
        // no process spawning — so it's cheap to unit-test by asserting on
        // the returned text directly, same convention format_reap_report_
        // table (this file) already uses.

        // Backslash form for a Windows batch file — the reverse of this
        // file's own generic_separators: cmd.exe accepts forward slashes
        // in many contexts but not reliably in every one (`if exist`,
        // `call`, quoted paths passed to another .bat all behave best with
        // native backslashes), so every path embedded in kaarne-build.bat
        // goes through this rather than being trusted as-is from a
        // profile field that's normally forward-slash (JSON-shaped) text.
        [[nodiscard]] std::string windows_path(const std::filesystem::path& p)
        {
            std::string text = utf8_string(p);
            for (char& c : text)
            {
                if (c == '/')
                {
                    c = '\\';
                }
            }
            return text;
        }

        // A bare, unquoted `echo <text>` in cmd.exe treats several
        // characters specially: '%' starts a variable reference (doubling
        // it is the documented escape), and '^ & < > |' are the shell's
        // own command-separator/redirection metacharacters (a caret-escape
        // makes each one literal). Used for the ONE place this file echoes
        // genuinely arbitrary, caller-controlled text — a resolved
        // BuildProfile's own JSON dump (system=none's degrade message),
        // which could contain any of these inside a warning string or a
        // foreign repo's own command text — never for the fixed,
        // hand-written strings elsewhere in the generated script, which
        // don't need it.
        [[nodiscard]] std::string escape_bat_echo_text(const std::string& text)
        {
            std::string out;
            out.reserve(text.size());
            for (char c : text)
            {
                if (c == '^' || c == '&' || c == '<' || c == '>' || c == '|')
                {
                    out += '^';
                }
                out += c;
                if (c == '%')
                {
                    out += c;
                }
            }
            return out;
        }

        // A profile step's own command, or a documented, honest no-op line
        // when the step is legitimately empty — BuildProfile.hpp's own
        // doc comment: "an empty command is an honest fact, never a
        // reason to fail" (Godot has no compile step; `system=none` has
        // nothing to build at all).
        [[nodiscard]] std::string bat_step_or_noop(const std::string& command, const char* label)
        {
            if (command.empty())
            {
                return std::string("echo [kaarne-build] no ") + label + " step for this profile (empty by design)";
            }
            return command;
        }

        [[nodiscard]] std::string sh_step_or_noop(const std::string& command, const char* label)
        {
            if (command.empty())
            {
                return std::string("echo \"[kaarne-build] no ") + label + " step for this profile (empty by design)\"";
            }
            return command;
        }

        // Splits a resolved BuildProfile command string (profile.configure/
        // build/test, or a cargo secondary's own copies of the same) into
        // its first token -- the program being invoked -- and everything
        // after it, INCLUDING the separating whitespace, so `first + rest`
        // always reproduces `command` exactly. Respects a double-quoted
        // first token (a path containing a space) the way both cmd.exe and
        // a POSIX shell would parse one; every command string this
        // codebase's own detectors emit today is plain unquoted argv text,
        // but a `.kaarne/build.json` override (Kaarne's own committed one)
        // is free-form and could quote
        // its first token, so this handles that defensively rather than
        // assuming it never will.
        [[nodiscard]] std::pair<std::string, std::string> split_first_command_token(const std::string& command)
        {
            if (command.empty())
            {
                return {std::string(), std::string()};
            }
            if (command.front() == '"')
            {
                const auto close = command.find('"', 1);
                if (close != std::string::npos)
                {
                    return {command.substr(1, close - 1), command.substr(close + 1)};
                }
            }
            const auto space = command.find_first_of(" \t");
            if (space == std::string::npos)
            {
                return {command, std::string()};
            }
            return {command.substr(0, space), command.substr(space)};
        }

        // True when `first_token` -- the resolved program half of a
        // profile.build/test/configure command -- is a path relative to
        // the worktree root rather than a bare program name meant to
        // resolve off PATH (`ninja`, `cmake`, `ctest`, `npm`, `cargo`,
        // `gradle`, ...): it contains a path separator, and isn't already
        // absolute (a drive-letter or UNC path on Windows; a POSIX-rooted
        // one elsewhere). This test covers every
        // configure/build/test line, so a repo-relative override like
        // Kaarne's own committed `.kaarne/build.json` test command
        // (`build/kaarne_tests.exe -d`) gets the same `.\`/`./` treatment
        // instead of being run bare, which this fleet's cmd.exe (running
        // with NoDefaultCurrentDirectoryInExePath=1) flatly refuses to
        // resolve. Deliberately narrower than the bare-
        // repo-local-script case (e.g. a bare `gradlew.bat` sitting in
        // cwd with no separator at all) -- that case stays hand-resolved
        // per build system (only gradle has ever shown it) rather than
        // folded into this general, separator-driven rule.
        [[nodiscard]] bool is_repo_relative_program(std::string_view first_token)
        {
            if (first_token.find('/') == std::string_view::npos && first_token.find('\\') == std::string_view::npos)
            {
                return false;
            }
            return !std::filesystem::path(first_token).is_absolute();
        }

        // Rewrites `command`'s first token into the `.\`-prefixed,
        // backslash-normalized form cmd.exe needs for a repo-relative
        // program (see is_repo_relative_program) -- quoted if the token
        // itself contains whitespace -- and leaves everything else
        // (a bare program name already on PATH, or the trailing argument
        // text) untouched.
        [[nodiscard]] std::string normalize_command_for_bat(const std::string& command)
        {
            auto [first, rest] = split_first_command_token(command);
            if (!is_repo_relative_program(first))
            {
                return command;
            }
            for (char& c : first)
            {
                if (c == '/')
                {
                    c = '\\';
                }
            }
            std::string token = ".\\" + first;
            if (token.find_first_of(" \t") != std::string::npos)
            {
                token = "\"" + token + "\"";
            }
            return token + rest;
        }

        // POSIX mirror of normalize_command_for_bat: `./`-prefixed,
        // forward-slash form, never double-prefixed when the detector
        // already emitted one (gradle's own non-Windows `./gradlew`
        // default).
        [[nodiscard]] std::string normalize_command_for_sh(const std::string& command)
        {
            auto [first, rest] = split_first_command_token(command);
            if (!is_repo_relative_program(first))
            {
                return command;
            }
            for (char& c : first)
            {
                if (c == '\\')
                {
                    c = '/';
                }
            }
            std::string token = first.rfind("./", 0) == 0 ? first : "./" + first;
            if (token.find_first_of(" \t") != std::string::npos)
            {
                token = "\"" + token + "\"";
            }
            return token + rest;
        }

        // The seam that lets the gate's CONCURRENT phase
        // run in shards (scripts/run-tests.{ps1,sh} --gate) while every other
        // test run keeps today's serial line. Only a repo whose test step is
        // exactly `<repo-relative>/kaarne_tests[.exe] -d` (Kaarne's own
        // committed .kaarne/build.json override) AND which carries the runner
        // (`runner_script` under scripts/) plus tests/shard-map.json gets the
        // branch at all; any other repo's launcher is byte-for-byte what it
        // was. Returns the test program's first token (as the profile wrote
        // it) when the seam applies. The runtime predicate itself (the
        // phase env, KAARNE_TEST_SHARDS, the files still being there, a
        // working python) lives in the generated text below.
        [[nodiscard]] std::optional<std::string> sharded_concurrent_test_program(
            const kaarne::Build::BuildProfile& profile, const std::filesystem::path& worktree_path, std::string_view runner_script)
        {
            if (profile.system != kaarne::Build::BuildSystem::CMake)
            {
                return std::nullopt;
            }
            auto [first, rest] = split_first_command_token(profile.test);
            const auto rest_begin = rest.find_first_not_of(" \t");
            const auto rest_end = rest.find_last_not_of(" \t");
            if (rest_begin == std::string::npos || rest.substr(rest_begin, rest_end - rest_begin + 1) != "-d")
            {
                return std::nullopt;
            }
            if (!is_repo_relative_program(first))
            {
                return std::nullopt;
            }
            if (!kaarne::is_test_binary_name(first))
            {
                return std::nullopt;
            }
            std::error_code ec;
            if (!std::filesystem::is_regular_file(worktree_path / "scripts" / std::string(runner_script), ec) ||
                !std::filesystem::is_regular_file(worktree_path / "tests" / "shard-map.json", ec))
            {
                return std::nullopt;
            }
            return first;
        }

        // The test step runs the test binary through KAARNE_TEST_BINARY (the sharded concurrent phase passes it on to the
        // runner). One name -- the variable is the profile's own file, kaarne_tests; the run-time fallback
        // to the other spelling is gone (the build makes no old-named link, and a stale one left in a build dir must never
        // run in place of a missing new binary). Applies only to a repo-relative test binary of this product under CMake;
        // any other repo's launcher keeps its literal test line.
        struct TestBinaryResolution
        {
            std::string named;
            std::string rest; // what follows the program, leading space included
        };

        [[nodiscard]] std::optional<TestBinaryResolution> test_binary_resolution(const kaarne::Build::BuildProfile& profile)
        {
            if (profile.system != kaarne::Build::BuildSystem::CMake)
            {
                return std::nullopt;
            }
            auto [first, rest] = split_first_command_token(profile.test);
            if (!is_repo_relative_program(first))
            {
                return std::nullopt;
            }
            if (!kaarne::is_test_binary_name(first))
            {
                return std::nullopt;
            }
            return TestBinaryResolution{first, rest};
        }

        // The FIRST `cargo` entry in `profile.secondary`, re-resolved into
        // its own full BuildProfile (build/test/env) by running detection
        // rooted at that subdirectory — v1's documented "keep it simple"
        // scope: exactly one secondary Cargo
        // system is wired into the generated launcher's `--system cargo`
        // escape hatch; a repo with more than one, or a non-Cargo
        // secondary, is a fuller story this function doesn't
        // attempt. Returns the secondary's absolute path alongside its own
        // resolved profile so the caller never has to re-derive `path`
        // from a re-walked `profile.secondary` a second time.
        [[nodiscard]] std::optional<std::pair<std::filesystem::path, kaarne::Build::BuildProfile>> find_cargo_secondary(
            const kaarne::Build::BuildProfile& profile, const std::filesystem::path& worktree_path)
        {
            for (const auto& secondary : profile.secondary)
            {
                if (secondary.system == kaarne::Build::BuildSystem::Cargo)
                {
                    const std::filesystem::path secondary_path = worktree_path / secondary.path;
                    return std::make_pair(secondary_path, kaarne::Build::detect_build_profile(secondary_path));
                }
            }
            return std::nullopt;
        }

        // The ONE vswhere/vcvars64
        // discovery block, shared by BOTH the default CMake path and the
        // `--system cargo` branch of generate_kaarne_build_bat below (the
        // two branches used to carry independently-hand-duplicated copies
        // of this same sequence, which is exactly how they drifted). The
        // `'vswhere.exe' is not recognized` line in a build log does not
        // come from either branch calling a bare vswhere.exe; both
        // already resolve the full path correctly. Its source is
        // `call vcvars64.bat` itself, with no Kaarne script involved: on a
        // machine where vswhere.exe exists only at its documented full
        // path and is not on PATH, Microsoft's OWN vcvars64.bat/
        // vcvarsall.bat shells out to a BARE `vswhere.exe` as part of ITS
        // OWN internal initialization and prints exactly that line
        // (non-fatally -- it still finishes and initializes correctly).
        // That means this function's own discovery succeeding was never
        // going to be enough on its own; see the PATH-prepend at the top
        // of this function's body for what actually keeps the
        // line out of the log, for a `toolchainInit`-driven `call` AND
        // this function's own vswhere-driven discovery below alike (both
        // end in a `call` to a real vcvars64.bat, subject to the same
        // internal behavior).
        //
        // Emitted twice into the SAME generated script, so every goto
        // label is qualified by `label_prefix` (batch labels are global to
        // the file — reusing bare names across both emissions would
        // collide). Discovery order, cheapest/most-specific first:
        //   1. `VSINSTALLDIR` already defined (i.e. this shell is already
        //      inside a VS Developer Prompt) — reuse it, no vswhere call
        //      at all.
        //   2. vswhere's own documented full install path
        //      (`%ProgramFiles(x86)%\...\Installer\vswhere.exe`) — what
        //      every VS installer actually places, independent of PATH.
        //   3. Bare `vswhere.exe` on PATH, as a last-resort fallback for a
        //      nonstandard install — probed with `where` FIRST so a miss
        //      degrades to this function's own WARNING text rather than
        //      cmd's own noisy "'vswhere.exe' is not recognized..." line.
        // No output at all on the happy path; every failure mode degrades
        // to a single WARNING + continue (never a hard failure) — a
        // missing/broken MSVC toolchain is this function's caller's own
        // problem to surface via a real build error, not this block's.
        void emit_vcvars64_discovery_block(std::ostringstream& out, const kaarne::Build::BuildProfile& profile, const std::string& label_prefix)
        {
            // Microsoft's OWN vcvars64.bat/vcvarsall.bat
            // shells out to a BARE `vswhere.exe` as part of ITS OWN
            // internal initialization, independent of anything this
            // function does below — calling vcvars64.bat
            // directly, with no Kaarne script involved at all, on a machine
            // where vswhere.exe exists only at its documented full path
            // and is NOT on PATH, it still prints `'vswhere.exe' is not
            // recognized as an internal or external command` (non-fatally
            // -- vcvars64.bat still finishes and initializes the
            // environment correctly) before its own success banner. This
            // means the discovery logic below succeeding is NOT enough to
            // keep that line out of a real build log whenever
            // `toolchainInit` is set and bypasses discovery to `call` an
            // explicit vcvars64.bat directly (the common case once a
            // profile has ever resolved one) — vcvars64.bat hits the same
            // internal bug regardless of how Kaarne itself got to it. Fixed
            // at the source: if vswhere.exe exists at its documented full
            // path, prepend its OWN directory to PATH unconditionally,
            // before anything else below runs (including the explicit-
            // toolchainInit `call`) -- a plain, idempotent PATH prepend,
            // harmless if the directory is already on PATH or if
            // vswhere.exe doesn't exist there at all (nothing added). This
            // is the ONE thing that actually keeps the error text out of
            // the log for both a `toolchainInit`-driven call AND this
            // function's own vswhere-driven discovery below (which also
            // ends in a `call` to a real vcvars64.bat, subject to the
            // exact same internal behavior).
            out << "if exist \"%ProgramFiles(x86)%\\Microsoft Visual Studio\\Installer\\vswhere.exe\" set \"PATH=%ProgramFiles(x86)%\\Microsoft "
                   "Visual Studio\\Installer;%PATH%\"\n";
            out << "set \"KBLD_TOOLCHAIN_INIT=" << windows_path(path_from_utf8(profile.toolchainInit)) << "\"\n";
            out << "if \"%KBLD_TOOLCHAIN_INIT%\"==\"\" goto " << label_prefix << "_vswhere_discover\n";
            out << "if exist \"%KBLD_TOOLCHAIN_INIT%\" goto " << label_prefix << "_toolchain_call\n";
            out << "echo [kaarne-build] WARNING: toolchainInit \"%KBLD_TOOLCHAIN_INIT%\" not found -- continuing without it 1>&2\n";
            out << "goto " << label_prefix << "_toolchain_done\n";
            out << ":" << label_prefix << "_toolchain_call\n";
            out << "call \"%KBLD_TOOLCHAIN_INIT%\"\n";
            out << "goto " << label_prefix << "_toolchain_done\n";
            out << ":" << label_prefix << "_vswhere_discover\n";
            out << "if not defined VSINSTALLDIR goto " << label_prefix << "_vswhere_probe\n";
            out << "if not exist \"%VSINSTALLDIR%\\VC\\Auxiliary\\Build\\vcvars64.bat\" goto " << label_prefix << "_vswhere_probe\n";
            out << "call \"%VSINSTALLDIR%\\VC\\Auxiliary\\Build\\vcvars64.bat\"\n";
            out << "goto " << label_prefix << "_toolchain_done\n";
            out << ":" << label_prefix << "_vswhere_probe\n";
            out << "set \"KBLD_VSWHERE=%ProgramFiles(x86)%\\Microsoft Visual Studio\\Installer\\vswhere.exe\"\n";
            out << "if exist \"!KBLD_VSWHERE!\" goto " << label_prefix << "_vswhere_run\n";
            out << "where /q vswhere.exe 2>nul\n";
            out << "if errorlevel 1 goto " << label_prefix << "_no_vswhere\n";
            out << "set \"KBLD_VSWHERE=vswhere.exe\"\n";
            out << ":" << label_prefix << "_vswhere_run\n";
            out << "set \"KBLD_VSINSTALLDIR=\"\n";
            out << "for /f \"usebackq tokens=*\" %%I in (`\"!KBLD_VSWHERE!\" -latest -products * -requires "
                   "Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set \"KBLD_VSINSTALLDIR=%%I\"\n";
            out << "if not defined KBLD_VSINSTALLDIR goto " << label_prefix << "_no_vcvars\n";
            out << "set \"KBLD_VCVARS=!KBLD_VSINSTALLDIR!\\VC\\Auxiliary\\Build\\vcvars64.bat\"\n";
            out << "if not exist \"!KBLD_VCVARS!\" goto " << label_prefix << "_no_vcvars\n";
            out << "call \"!KBLD_VCVARS!\"\n";
            out << "goto " << label_prefix << "_toolchain_done\n";
            out << ":" << label_prefix << "_no_vswhere\n";
            out << "echo [kaarne-build] WARNING: vswhere.exe not found (checked the documented full path and PATH) -- MSVC toolchain not "
                   "initialized, build may fail 1>&2\n";
            out << "goto " << label_prefix << "_toolchain_done\n";
            out << ":" << label_prefix << "_no_vcvars\n";
            out << "echo [kaarne-build] WARNING: vswhere found no VC.Tools.x86.x64 installation -- MSVC toolchain not initialized, build may "
                   "fail 1>&2\n";
            out << ":" << label_prefix << "_toolchain_done\n";
        }

        // The profile's `desktop`
        // block as launcher text. The output directory: `output` (token
        // `{buildRoot}` = the Kaarne build root; relative = under the worktree),
        // default `{buildRoot}/desktop` -- ONE known place for every worktree,
        // beside (never inside) the per-repo build tree the stray-reconcile
        // sweep owns. The artifact keeps its file name there.
        [[nodiscard]] std::filesystem::path desktop_output_dir(const kaarne::Build::BuildProfileDesktop& desktop, const std::filesystem::path& worktree_path)
        {
            std::string text = desktop.output.empty() ? std::string("{buildRoot}/desktop") : desktop.output;
            constexpr std::string_view kToken = "{buildRoot}";
            const std::string root = utf8_string(build_root());
            for (std::size_t at = text.find(kToken); at != std::string::npos; at = text.find(kToken, at + root.size()))
            {
                text.replace(at, kToken.size(), root);
            }
            const std::filesystem::path path = path_from_utf8(text);
            return path.is_absolute() ? path : worktree_path / path;
        }

        [[nodiscard]] std::filesystem::path desktop_artifact_name(const kaarne::Build::BuildProfileDesktop& desktop)
        {
            return path_from_utf8(desktop.artifact).filename();
        }

        // The stamp file beside the artifact: <artifact stem>.stamp.txt.
        [[nodiscard]] std::string desktop_stamp_name(const kaarne::Build::BuildProfileDesktop& desktop)
        {
            return utf8_string(desktop_artifact_name(desktop).stem()) + ".stamp.txt";
        }

        // A variable a launcher hands on has ONE spelling, the new one. The old spelling is
        // neither read (no fold) nor cleared: a set old root reaches the program, which refuses it at
        // its read. Script-local names (KBLD_*) carry neither product prefix: nothing outside the launcher reads them,
        // and a KAARNE_* name in the test process would look like a product setting.
        [[nodiscard]] std::string new_env(std::string_view suffix) { return std::string(Brand::kEnvPrefix) + std::string(suffix); }

        // The gate's concurrent phase: the one spelling of the test flag. The old
        // spelling left this list; nothing passes it any more (the gate hands the launcher the profile's
        // gate.phases.concurrentArgs, and the test program refuses the old flag), so under it the launcher runs the
        // plain test step, which refuses it.
        inline constexpr std::array<std::string_view, 1> kConcurrentPhaseFlags{"--kaarne-phase=concurrent"};

        // The roots kaarne_ensure_test_isolation owns: variable (without its
        // prefix) and its directory under TEST_ROOT. QUICK_CHAT_ROOT has no
        // default here -- the test binary picks its own when it is unset.
        struct IsolationRoot
        {
            std::string_view suffix;
            std::string_view dir; // "" = never filled
        };
        inline constexpr std::array<IsolationRoot, 7> kIsolationRoots{{
            {"HOME", "home"},
            {"PROJECT_ROOT", "project"},
            {"REPO_ROOT", "repo"},
            {"WORKTREES_ROOT", "wt"},
            {"BUILD_ROOT", "build"},
            {"CACHE_ROOT", "cache"},
            {"QUICK_CHAT_ROOT", ""},
        }};

        // `:kaarne_do_desktop` (.bat). Reached by `kaarne-build.bat desktop` (explicit:
        // a skip exits 3) and by the build tool's `all` chain as `desktop optional`
        // (a skip exits 0). Probes cargo + rustc FIRST (nothing is built or touched
        // without them), then the MSVC toolchain discovery, then runs `command` in
        // `dir` with KAARNE_BUILD_SHA exported (build.rs bakes it into the shell),
        // copies the artifact to the output dir and writes the stamp file.
        void emit_bat_desktop_mode(std::ostringstream& out, const kaarne::Build::BuildProfile& profile, const std::filesystem::path& worktree_path)
        {
            const kaarne::Build::BuildProfileDesktop& desktop = *profile.desktop;
            const std::filesystem::path dir = worktree_path / path_from_utf8(desktop.dir);
            const std::filesystem::path output = desktop_output_dir(desktop, worktree_path);
            const std::string name = utf8_string(desktop_artifact_name(desktop));
            std::string artifact = desktop.artifact;
            std::replace(artifact.begin(), artifact.end(), '/', '\\');
            out << ":kaarne_do_desktop\n";
            out << "set \"KBLD_DESKTOP_OPTIONAL=0\"\n";
            out << "if /I \"!KBLD_TARGETS!\"==\" optional\" set \"KBLD_DESKTOP_OPTIONAL=1\"\n";
            out << "where /q cargo 2>nul\n";
            out << "if errorlevel 1 goto kaarne_desktop_no_cargo\n";
            out << "where /q rustc 2>nul\n";
            out << "if errorlevel 1 goto kaarne_desktop_no_rustc\n";
            out << "set \"KBLD_DESKTOP_DIR=" << windows_path(dir) << "\"\n";
            out << "if not exist \"%KBLD_DESKTOP_DIR%\" goto kaarne_desktop_no_dir\n";
            emit_vcvars64_discovery_block(out, profile, "kaarne_desktop");
            out << "set \"KBLD_DESKTOP_OUT=" << windows_path(output) << "\"\n";
            out << "set \"KBLD_DESKTOP_SRC=%KBLD_DESKTOP_DIR%\\" << artifact << "\"\n";
            out << "set \"KAARNE_BUILD_SHA=\"\n";
            out << "for /f \"delims=\" %%S in ('git rev-parse HEAD 2^>nul') do set \"KAARNE_BUILD_SHA=%%S\"\n";
            out << "if not defined KAARNE_BUILD_SHA set \"KAARNE_BUILD_SHA=unknown\"\n";
            // The artifact path is relative to `dir`, so cargo must build into <dir>\target.
            out << "set \"CARGO_TARGET_DIR=\"\n";
            out << "echo [kaarne-build] desktop: building in %KBLD_DESKTOP_DIR% at sha !KAARNE_BUILD_SHA!\n";
            out << "pushd \"%KBLD_DESKTOP_DIR%\"\n";
            out << bat_step_or_noop(normalize_command_for_bat(desktop.command), "desktop") << "\n";
            out << "set \"KBLD_RC=!errorlevel!\"\n";
            out << "popd\n";
            out << "if !KBLD_RC! neq 0 goto kaarne_desktop_failed\n";
            out << "if not exist \"%KBLD_DESKTOP_SRC%\" goto kaarne_desktop_no_artifact\n";
            out << "if not exist \"%KBLD_DESKTOP_OUT%\" mkdir \"%KBLD_DESKTOP_OUT%\"\n";
            out << "copy /Y \"%KBLD_DESKTOP_SRC%\" \"%KBLD_DESKTOP_OUT%\\" << name << "\" >nul\n";
            out << "if errorlevel 1 goto kaarne_desktop_copy_failed\n";
            out << "set \"KBLD_DESKTOP_SIZE=0\"\n";
            out << "for %%F in (\"%KBLD_DESKTOP_OUT%\\" << name << "\") do set \"KBLD_DESKTOP_SIZE=%%~zF\"\n";
            out << "> \"%KBLD_DESKTOP_OUT%\\" << desktop_stamp_name(desktop) << "\" echo sha=!KAARNE_BUILD_SHA!\n";
            out << ">> \"%KBLD_DESKTOP_OUT%\\" << desktop_stamp_name(desktop) << "\" echo size=!KBLD_DESKTOP_SIZE!\n";
            out << ">> \"%KBLD_DESKTOP_OUT%\\" << desktop_stamp_name(desktop) << "\" echo worktree=" << windows_path(worktree_path) << "\n";
            out << "echo [kaarne-build] desktop: ARTIFACT %KBLD_DESKTOP_OUT%\\" << name << " size=!KBLD_DESKTOP_SIZE! sha=!KAARNE_BUILD_SHA!\n";
            out << "exit /b 0\n";
            out << ":kaarne_desktop_no_cargo\n";
            out << "echo [kaarne-build] desktop: SKIPPED -- cargo was not found on PATH (install Rust with rustup to build the desktop shell)\n";
            out << "goto kaarne_desktop_skipped\n";
            out << ":kaarne_desktop_no_rustc\n";
            out << "echo [kaarne-build] desktop: SKIPPED -- rustc was not found on PATH (install Rust with rustup to build the desktop shell)\n";
            out << "goto kaarne_desktop_skipped\n";
            out << ":kaarne_desktop_no_dir\n";
            out << "echo [kaarne-build] desktop: SKIPPED -- directory %KBLD_DESKTOP_DIR% does not exist in this checkout\n";
            out << ":kaarne_desktop_skipped\n";
            out << "if \"%KBLD_DESKTOP_OPTIONAL%\"==\"1\" exit /b 0\n";
            out << "exit /b 3\n";
            out << ":kaarne_desktop_failed\n";
            out << "echo [kaarne-build] desktop: FAILED -- the desktop command exited !KBLD_RC! 1>&2\n";
            out << "exit /b !KBLD_RC!\n";
            out << ":kaarne_desktop_no_artifact\n";
            out << "echo [kaarne-build] desktop: FAILED -- the command succeeded but %KBLD_DESKTOP_SRC% does not exist 1>&2\n";
            out << "exit /b 1\n";
            out << ":kaarne_desktop_copy_failed\n";
            out << "echo [kaarne-build] desktop: FAILED -- could not copy the artifact to %KBLD_DESKTOP_OUT% (is the shell running from there?) 1>&2\n";
            out << "exit /b 1\n";
            out << "\n";
        }

        // `desktop)` case arm (.sh) -- the POSIX mirror of emit_bat_desktop_mode.
        void emit_sh_desktop_mode(std::ostringstream& out, const kaarne::Build::BuildProfile& profile, const std::filesystem::path& worktree_path)
        {
            const kaarne::Build::BuildProfileDesktop& desktop = *profile.desktop;
            const std::filesystem::path dir = worktree_path / path_from_utf8(desktop.dir);
            const std::filesystem::path output = desktop_output_dir(desktop, worktree_path);
            const std::string name = utf8_string(desktop_artifact_name(desktop));
            const std::string stamp = desktop_stamp_name(desktop);
            out << "    desktop)\n";
            out << "        KBLD_DESKTOP_DIR=\"" << generic_separators(dir) << "\"\n";
            out << "        KBLD_DESKTOP_OUT=\"" << generic_separators(output) << "\"\n";
            out << "        KBLD_DESKTOP_SKIP=\"\"\n";
            out << "        if ! command -v cargo >/dev/null 2>&1; then KBLD_DESKTOP_SKIP=\"cargo was not found on PATH (install Rust with rustup)\"; "
                   "elif ! command -v rustc >/dev/null 2>&1; then KBLD_DESKTOP_SKIP=\"rustc was not found on PATH (install Rust with rustup)\"; "
                   "elif [ ! -d \"$KBLD_DESKTOP_DIR\" ]; then KBLD_DESKTOP_SKIP=\"directory $KBLD_DESKTOP_DIR does not exist in this checkout\"; fi\n";
            out << "        if [ -n \"$KBLD_DESKTOP_SKIP\" ]; then\n";
            out << "            echo \"[kaarne-build] desktop: SKIPPED -- $KBLD_DESKTOP_SKIP\"\n";
            out << "            if [ \"$KBLD_TARGETS\" = \"optional\" ]; then exit 0; fi\n";
            out << "            exit 3\n";
            out << "        fi\n";
            out << "        KAARNE_BUILD_SHA=\"$(git rev-parse HEAD 2>/dev/null || true)\"\n";
            out << "        if [ -z \"$KAARNE_BUILD_SHA\" ]; then KAARNE_BUILD_SHA=unknown; fi\n";
            out << "        export KAARNE_BUILD_SHA\n";
            out << "        unset CARGO_TARGET_DIR\n";
            out << "        echo \"[kaarne-build] desktop: building in $KBLD_DESKTOP_DIR at sha $KAARNE_BUILD_SHA\"\n";
            out << "        cd \"$KBLD_DESKTOP_DIR\"\n";
            out << "        " << sh_step_or_noop(normalize_command_for_sh(desktop.command), "desktop") << "\n";
            out << "        if [ ! -f \"$KBLD_DESKTOP_DIR/" << desktop.artifact << "\" ]; then\n";
            out << "            echo \"[kaarne-build] desktop: FAILED -- the command succeeded but $KBLD_DESKTOP_DIR/" << desktop.artifact
                << " does not exist\" 1>&2\n";
            out << "            exit 1\n";
            out << "        fi\n";
            out << "        mkdir -p \"$KBLD_DESKTOP_OUT\"\n";
            out << "        cp -f \"$KBLD_DESKTOP_DIR/" << desktop.artifact << "\" \"$KBLD_DESKTOP_OUT/" << name << "\"\n";
            out << "        KBLD_DESKTOP_SIZE=\"$(wc -c < \"$KBLD_DESKTOP_OUT/" << name << "\" | tr -d ' ')\"\n";
            out << "        printf 'sha=%s\\nsize=%s\\nworktree=%s\\n' \"$KAARNE_BUILD_SHA\" \"$KBLD_DESKTOP_SIZE\" \"" << generic_separators(worktree_path)
                << "\" > \"$KBLD_DESKTOP_OUT/" << stamp << "\"\n";
            out << "        echo \"[kaarne-build] desktop: ARTIFACT $KBLD_DESKTOP_OUT/" << name << " size=$KBLD_DESKTOP_SIZE sha=$KAARNE_BUILD_SHA\"\n";
            out << "        ;;\n";
        }

        // The profile's named configurations
        // (BuildProfile::configurations; names are re-validated here because a
        // profile can also be built in code) with the sibling build dir each
        // one builds into: `<central build dir>-<name>`.
        [[nodiscard]] std::vector<std::pair<std::string, std::filesystem::path>> configuration_build_dirs(
            const kaarne::Build::BuildProfile& profile, const std::filesystem::path& central_build_dir)
        {
            std::vector<std::pair<std::string, std::filesystem::path>> result;
            for (const auto& [name, configuration] : profile.configurations)
            {
                if (!kaarne::Build::is_valid_configuration_name(name) || configuration.configure.empty())
                {
                    continue;
                }
                result.emplace_back(name, central_build_dir.parent_path() / (utf8_string(central_build_dir.filename()) + "-" + name));
            }
            return result;
        }

        [[nodiscard]] std::string configuration_names_text(const std::vector<std::pair<std::string, std::filesystem::path>>& configurations)
        {
            if (configurations.empty())
            {
                return "none";
            }
            std::string text;
            for (const auto& entry : configurations)
            {
                text += (text.empty() ? "" : ", ") + entry.first;
            }
            return text;
        }

        // `{buildDir}` in a configuration's configure command = its own build dir.
        [[nodiscard]] std::string expand_build_dir_token(std::string command, const std::string& build_dir)
        {
            constexpr std::string_view kToken = "{buildDir}";
            for (std::size_t at = command.find(kToken); at != std::string::npos; at = command.find(kToken, at + build_dir.size()))
            {
                command.replace(at, kToken.size(), build_dir);
            }
            return command;
        }

        // Renders `kaarne-build.bat` — deliberately GOTO/LABEL-based rather
        // than nested parenthesized `if (...) else (...)` blocks: a
        // parenthesized batch block is unbalanced (and silently
        // mis-parses) the instant its body contains an unescaped `(` or
        // `)`, which a foreign repo's own arbitrary configure/build/test
        // command string is exactly the kind of caller-controlled content
        // that could contain — goto/label control flow has no such
        // failure mode. Structure: `--system cargo` is dispatched away
        // FIRST, before the default path's own target-collection step (a
        // Cargo-only invocation never has ninja targets to collect) — but
        // NOT before toolchain init: a real build failure proved Cargo can need the MSVC environment
        // exactly like CMake/Ninja does (Kaarne's own kaarne-desktop crate's
        // tauri-winres build dependency shells out to RC.EXE), so the
        // cargo branch runs its own copy of the same toolchainInit-then-
        // vswhere-discovery sequence before invoking cargo. A `system=none`
        // profile prints its own resolved JSON and exits 2 before even attempting toolchain init; otherwise
        // toolchain init (an explicit `toolchainInit`, or vswhere-driven
        // vcvars64 discovery, degrading to a warning — never a hard
        // failure — when neither resolves) runs, then the shared cache
        // env, then the requested mode.
        // Each generated launcher
        // records what it was rendered from -- .kaarne/build.json and
        // the three roots it carries as literal text -- as a
        // comment line check_worktree_launcher_profile (below) reads back.
        // This build writes and reads this marker and tag only: a launcher that does not carry the marker is
        // not ours (check_worktree_launcher_profile: NotEligible).
        inline constexpr std::string_view kLauncherGeneratedMarkerNext = "Generated by kaarne provisioning";
        inline constexpr std::string_view kLauncherProfileFingerprintTagNext = "kaarne-profile-sha256: ";
        inline constexpr std::string_view kNoProfileFingerprint = "none"; // this checkout has no .kaarne/build.json

        [[nodiscard]] std::optional<std::string> read_file_bytes(const std::filesystem::path& path)
        {
            std::ifstream in(path, std::ios::binary);
            if (!in)
            {
                return std::nullopt;
            }
            std::stringstream buffer;
            buffer << in.rdbuf();
            return buffer.str();
        }

        [[nodiscard]] std::string launcher_profile_fingerprint(const std::filesystem::path& worktree_path)
        {
            const auto bytes = read_file_bytes(kaarne::project_config_file(worktree_path, "build.json"));
            // Roots in path_key form: another spelling of the same root (a
            // config value against an env value) is not a change.
            return kaarne::sha256_hex("profile=" + (bytes ? kaarne::sha256_hex(*bytes) : std::string(kNoProfileFingerprint)) +
                "\nbuild_root=" + normalize_for_link_compare(build_root()) + "\ncache_root=" + normalize_for_link_compare(cache_root()) +
                "\nworktrees_root=" + normalize_for_link_compare(central_worktrees_root()) + "\n");
        }

        [[nodiscard]] std::string generate_kaarne_build_bat(
            const kaarne::Build::BuildProfile& profile, const std::filesystem::path& worktree_path, const std::filesystem::path& central_build_dir)
        {
            std::ostringstream out;
            out << "@echo off\n";
            out << "setlocal EnableExtensions EnableDelayedExpansion\n";
            out << "rem " << kLauncherGeneratedMarkerNext << " -- DO NOT EDIT BY HAND.\n";
            out << "rem Re-run provisioning (or relaunch a session into this worktree) to regenerate.\n";
            out << "rem Derived from this repo's resolved BuildProfile (system=" << kaarne::Build::to_string(profile.system) << ").\n";
            out << "rem " << kLauncherProfileFingerprintTagNext << launcher_profile_fingerprint(worktree_path) << "\n";
            out << "rem Usage: kaarne-build.bat [configure^|build^|test^|all] [ninja-target...]\n";
            out << "rem        kaarne-build.bat --system cargo [configure^|build^|test^|all]\n";
            out << "\n";
            out << "set \"KBLD_MODE=%~1\"\n";
            out << "if \"%KBLD_MODE%\"==\"\" set \"KBLD_MODE=all\"\n";
            out << "if /I \"%KBLD_MODE%\"==\"--system\" goto kaarne_system_dispatch\n";
            out << "\n";
            out << "if not \"%~1\"==\"\" shift\n";
            out << "set \"KBLD_TARGETS=\"\n";
            out << ":kaarne_collect_targets\n";
            out << "if \"%~1\"==\"\" goto kaarne_done_targets\n";
            out << "set \"KBLD_TARGETS=!KBLD_TARGETS! %~1\"\n";
            out << "shift\n";
            out << "goto kaarne_collect_targets\n";
            out << ":kaarne_done_targets\n";
            out << "\n";

            if (profile.system == kaarne::Build::BuildSystem::None)
            {
                out << "echo [kaarne-build] no known build system detected for this repo -- resolved profile:\n";
                out << "echo " << escape_bat_echo_text(profile.to_json().dump()) << "\n";
                out << "exit /b 2\n";
                out << "\n";
            }

            // vswhere/vcvars64 is an MSVC
            // concept -- only CMake and Cargo (Kaarne's own kaarne-desktop
            // Cargo crate needs RC.EXE off vcvars64's PATH)
            // have ever been shown to need it. Gradle/Maven/Npm/Pnpm/Godot
            // never call into an MSVC toolchain at all; running this block
            // for them is pure unnecessary overhead at best, and is not what
            // makes gradle/npm dispatch work (the unconditional-ninja and
            // bare-script-name handling below does).
            const bool needs_toolchain_init =
                profile.system == kaarne::Build::BuildSystem::CMake || profile.system == kaarne::Build::BuildSystem::Cargo;
            if (needs_toolchain_init)
            {
                out << "rem --- toolchain init (vcvars64 discovery) ---\n";
                emit_vcvars64_discovery_block(out, profile, "kaarne");
                out << "\n";
            }

            // Computed here, ahead of the
            // profile.cache.root block below, so BOTH the SCCACHE_
            // BASEDIRS line and the existing identity check can use it
            // -- a stock sccache found on PATH/winget/cargo has no "+kaarne"
            // marker to check for and no use for a glob it doesn't
            // understand (harmless no-op if set, but pointless).
            const bool launcher_is_kaarne_fork =
                !profile.cache.launcher.empty() &&
                std::filesystem::absolute(path_from_utf8(profile.cache.launcher)).lexically_normal() ==
                    std::filesystem::absolute(kaarne_sccache_fork_path(path_from_utf8(profile.cache.root))).lexically_normal();

            out << "rem --- shared cache / build env ---\n";
            out << "set \"KBLD_COMPILER_LAUNCHER=" << windows_path(path_from_utf8(profile.cache.launcher)) << "\"\n";
            out << "set \"CPM_SOURCE_CACHE=" << windows_path(path_from_utf8(profile.cache.sourceCache)) << "\"\n";
            if (!profile.cache.root.empty())
            {
                const SccacheEnvironment sccache_env = launcher_is_kaarne_fork
                                                            ? sccache_environment(path_from_utf8(profile.cache.root), kaarne_sccache_basedir_globs())
                                                            : sccache_environment(path_from_utf8(profile.cache.root));
                out << "set \"SCCACHE_DIR=" << windows_path(sccache_env.dir) << "\"\n";
                out << "set \"SCCACHE_CACHE_SIZE=" << sccache_env.cache_size << "\"\n";
                out << "set \"SCCACHE_SERVER_PORT=" << sccache_env.server_port << "\"\n";
                if (sccache_env.basedirs)
                {
                    // A client-side no-op against the shared
                    // port-4227 server in the common case (the daemon's own
                    // ensure_kaarne_sccache_server, below, is what actually
                    // keeps that server's env correct) -- kept here as a
                    // backstop for the rarer path where THIS launcher's own
                    // build is what ends up spawning it fresh.
                    out << "set \"SCCACHE_BASEDIRS=" << *sccache_env.basedirs << "\"\n";
                }
                if (sccache_env.used_s3_backend)
                {
                    // raw values, deliberately NOT routed
                    // through windows_path() -- SCCACHE_ENDPOINT is a URL
                    // ("http://host:port"), and windows_path() rewrites
                    // every '/' to '\', which would corrupt it into an
                    // invalid endpoint. SCCACHE_BUCKET/REGION/KEY_PREFIX
                    // aren't filesystem paths either.
                    out << "set \"SCCACHE_BUCKET=" << *sccache_env.s3_bucket << "\"\n";
                    out << "set \"SCCACHE_ENDPOINT=" << *sccache_env.s3_endpoint << "\"\n";
                    if (sccache_env.s3_region)
                    {
                        out << "set \"SCCACHE_REGION=" << *sccache_env.s3_region << "\"\n";
                    }
                    out << "set \"SCCACHE_S3_KEY_PREFIX=" << *sccache_env.s3_key_prefix << "\"\n";
                    out << "set \"SCCACHE_S3_USE_SSL=" << (*sccache_env.s3_use_ssl ? "true" : "false") << "\"\n";
                }
            }
            for (const auto& [key, value] : profile.env)
            {
                out << "set \"" << key << "=" << windows_path(path_from_utf8(value)) << "\"\n";
            }
            out << "\n";

            // Only meaningful when the
            // resolved compiler-cache launcher IS Kaarne's own
            // d1trimfile-patched fork -- a stock sccache found on PATH/
            // winget/cargo has no "+kaarne" marker to check for, and
            // stopping ITS server would just let another stock invocation
            // restart it. Mirrors write_cmake_user_presets' own
            // `using_kaarne_sccache` comparison. (`launcher_is_kaarne_fork`
            // itself is computed further up, ahead of the SCCACHE_BASEDIRS
            // line above, which needs it too.)
            if (launcher_is_kaarne_fork)
            {
                // sccache's SERVER (not the client) does the argument
                // parsing/hashing -- whichever binary first spawned it on
                // this port owns it until stopped. A response without
                // "+kaarne" in its reported version (server.rs's Kaarne
                // patch) means a stock binary got there
                // first. A "Base directories"
                // line reading "(none)" is the OTHER wrong-server signature
                // (the shared port-4227 server started by
                // cache_stats() with no basedirs at all). This is a
                // lightweight textual check (not exact
                // glob-string matching -- that precise comparison lives in
                // the daemon's own ensure_kaarne_sccache_server, the primary
                // mechanism this launcher-level check backstops), but it
                // catches exactly that failure mode.
                // Either signal being wrong restarts the same way: stop it
                // (THIS port only -- never 4226) so the very next client
                // call on this port spawns Kaarne's own fork instead. No
                // response at all degrades safely to "do nothing" (findstr
                // no-match) -- the next compile still starts the fork
                // correctly since KBLD_COMPILER_LAUNCHER above already is
                // the fork, and SCCACHE_BASEDIRS above already is set.
                //
                // Race safety: writing ONE shared file, %TEMP%\kaarne-
                // sccache-check-<port>.txt, and stopping the server whenever
                // findstr failed -- including "cannot open" -- would let
                // every concurrent launcher on the machine share that name,
                // so two builds starting together would truncate/lock/delete
                // each other's file and stop a HEALTHY shared server.
                // Instead: (1) each invocation claims its OWN
                // directory -- `mkdir` is atomic, a name another launcher
                // already holds just fails and the next !RANDOM! is tried
                // (bounded; no claim -> no check, never a stop); (2) a stop
                // needs POSITIVE evidence -- a non-empty answer that lacks
                // "+kaarne" or reads "(none)". An empty/failed query (busy
                // server, timeout) is not evidence, so it never stops a
                // shared server. !TEMP! (delayed) inside the loop body so a
                // %TEMP% containing parentheses can't break the block.
                out << "rem --- Kaarne's own sccache server must be served by the fork with the right Base directories ---\n";
                out << "set \"KBLD_SCCACHE_CHECK_DIR=\"\n";
                out << "for /L %%i in (1,1,20) do if not defined KBLD_SCCACHE_CHECK_DIR (\n";
                out << "    set \"KBLD_SCCACHE_CHECK_TRY=!TEMP!\\kaarne-sccache-check-%SCCACHE_SERVER_PORT%-!RANDOM!!RANDOM!\"\n";
                out << "    mkdir \"!KBLD_SCCACHE_CHECK_TRY!\" >nul 2>&1 && set \"KBLD_SCCACHE_CHECK_DIR=!KBLD_SCCACHE_CHECK_TRY!\"\n";
                out << ")\n";
                out << "if not defined KBLD_SCCACHE_CHECK_DIR goto kaarne_sccache_server_ok\n";
                out << "\"%KBLD_COMPILER_LAUNCHER%\" --show-stats >\"!KBLD_SCCACHE_CHECK_DIR!\\stats.txt\" 2>nul\n";
                out << "findstr /R /C:\".\" \"!KBLD_SCCACHE_CHECK_DIR!\\stats.txt\" >nul 2>&1\n";
                out << "if !errorlevel! neq 0 goto kaarne_sccache_server_ok\n";
                out << "findstr /C:\"+kaarne\" \"!KBLD_SCCACHE_CHECK_DIR!\\stats.txt\" >nul\n";
                out << "if !errorlevel! neq 0 goto kaarne_sccache_server_restart\n";
                out << "findstr /C:\"Base directories                (none)\" \"!KBLD_SCCACHE_CHECK_DIR!\\stats.txt\" >nul\n";
                out << "if !errorlevel! neq 0 goto kaarne_sccache_server_ok\n";
                out << ":kaarne_sccache_server_restart\n";
                out << "echo [kaarne-build] sccache server on port %SCCACHE_SERVER_PORT% is not Kaarne's fork or has no Base directories -- stopping it (this port only)\n";
                out << "\"%KBLD_COMPILER_LAUNCHER%\" --stop-server >nul 2>&1\n";
                out << ":kaarne_sccache_server_ok\n";
                out << "if defined KBLD_SCCACHE_CHECK_DIR rmdir /s /q \"!KBLD_SCCACHE_CHECK_DIR!\" >nul 2>&1\n";
                out << "\n";
            }

            // gradlew.bat is a REPO-LOCAL
            // script, not something on PATH -- this fleet runs with
            // NoDefaultCurrentDirectoryInExePath=1, under which cmd.exe
            // flatly refuses to find a bare script name sitting in cwd,
            // so the invocation must be `.\`-prefixed and
            // quoted. It must also go through `call` -- invoking one batch
            // file from inside another WITHOUT `call` transfers control
            // away permanently and never returns to run the lines after it
            // (the classic cmd.exe gotcha `all` mode's build-then-test
            // chain would otherwise hit). Resolved into KBLD_GRADLE_CMD
            // ONCE, ahead of the mode dispatch below, and reused by
            // build/test/all alike; a repo with neither wrapper file falls
            // back to `gradle` on PATH with an explicit warning -- never a
            // silent, possibly-wrong guess.
            if (profile.system == kaarne::Build::BuildSystem::Gradle)
            {
                out << "if exist \"gradlew.bat\" goto kaarne_gradle_wrapper_found\n";
                out << "echo [kaarne-build] gradlew.bat not found -- falling back to \"gradle\" on PATH 1>&2\n";
                out << "set \"KBLD_GRADLE_CMD=gradle\"\n";
                out << "goto kaarne_gradle_cmd_done\n";
                out << ":kaarne_gradle_wrapper_found\n";
                out << "set KBLD_GRADLE_CMD=call \".\\gradlew.bat\"\n";
                out << ":kaarne_gradle_cmd_done\n";
                out << "\n";
            }

            // Every command that reaches
            // bat_step_or_noop here is first run through
            // normalize_command_for_bat, which `.\`-prefixes and
            // backslash-normalizes a repo-relative first token (e.g. the
            // committed `.kaarne/build.json` test override
            // `build/kaarne_tests.exe -d`) and leaves a bare PATH-resolved
            // program name (ninja, cmake, ctest, npm, cargo, gradle, ...)
            // untouched -- see that function's own comment.
            const std::string configure_step = bat_step_or_noop(normalize_command_for_bat(profile.configure), "configure");
            std::string build_step;
            std::string test_step;
            if (profile.system == kaarne::Build::BuildSystem::CMake)
            {
                // The only system with a real ninja build tree -- running
                // this line for EVERY other system, regardless of what it
                // actually resolved to build with, would break those
                // systems' builds.
                //
                // Priority classes: ninja is the throughput job, so it
                // runs BELOW_NORMAL (every cl.exe/link.exe it spawns inherits
                // the class) while the gate's kaarne_tests shards run
                // ABOVE_NORMAL (scripts/run-tests.sh) -- 68+ compilers from two
                // lanes' ninjas no longer starve the latency-sensitive shards.
                // `start /BELOWNORMAL /B /WAIT` keeps this launcher's console
                // and redirected stdout/stderr (/B = no new window, same
                // handles) and its `/WAIT` makes %errorlevel% the ninja exit
                // code. The first token after the switches is the unquoted
                // `ninja`, so `start` never mistakes a quoted arg for a title.
                build_step = "start /BELOWNORMAL /B /WAIT ninja -C \"" + windows_path(central_build_dir) + "\" !KBLD_TARGETS!";
                test_step = bat_step_or_noop(normalize_command_for_bat(profile.test), "test");
                if (const auto resolution = test_binary_resolution(profile))
                {
                    const bool has_space = resolution->named.find_first_of(" \t") != std::string::npos;
                    test_step = (has_space ? std::string("\"!KAARNE_TEST_BINARY!\"") : std::string("!KAARNE_TEST_BINARY!")) + resolution->rest;
                }
            }
            else if (profile.system == kaarne::Build::BuildSystem::Gradle)
            {
                build_step = "!KBLD_GRADLE_CMD! build";
                test_step = "!KBLD_GRADLE_CMD! test";
            }
            else
            {
                // Cargo (primary), Maven, Npm/Pnpm, Godot -- the detector's
                // OWN resolved command string, verbatim (modulo the same
                // repo-relative normalization above), never a hardcoded
                // guess (the npm rule; Godot's empty
                // strings degrade to bat_step_or_noop's honest no-op, same
                // as always).
                build_step = bat_step_or_noop(normalize_command_for_bat(profile.build), "build");
                test_step = bat_step_or_noop(normalize_command_for_bat(profile.test), "test");
            }

            // The build tool's `config` argument
            // exports BUILD_CONFIG=<name>; a set value routes configure/
            // build to that configuration's own labels below (its own configure
            // command, its own `<central>-<name>` ninja dir). Unset = everything
            // after this line is the default path, byte for byte.
            const auto configuration_dirs = profile.system == kaarne::Build::BuildSystem::CMake
                ? configuration_build_dirs(profile, central_build_dir)
                : std::vector<std::pair<std::string, std::filesystem::path>>{};
            out << "if defined KAARNE_BUILD_CONFIG goto kaarne_config_dispatch\n";
            out << "if /I \"%KBLD_MODE%\"==\"configure\" goto kaarne_do_configure\n";
            out << "if /I \"%KBLD_MODE%\"==\"build\" goto kaarne_do_build\n";
            out << "if /I \"%KBLD_MODE%\"==\"test\" goto kaarne_do_test\n";
            out << "if /I \"%KBLD_MODE%\"==\"all\" goto kaarne_do_all\n";
            if (profile.desktop.has_value())
            {
                out << "if /I \"%KBLD_MODE%\"==\"desktop\" goto kaarne_do_desktop\n";
            }
            out << "echo [kaarne-build] unknown mode \"%KBLD_MODE%\" -- expected configure^|build^|test^|all 1>&2\n";
            out << "exit /b 2\n";
            out << "\n";
            out << ":kaarne_config_dispatch\n";
            for (const auto& [name, dir] : configuration_dirs)
            {
                out << "if /I \"%KAARNE_BUILD_CONFIG%\"==\"" << name << "\" if /I \"%KBLD_MODE%\"==\"configure\" goto kaarne_do_configure_" << name
                    << "\n";
                out << "if /I \"%KAARNE_BUILD_CONFIG%\"==\"" << name << "\" if /I \"%KBLD_MODE%\"==\"build\" goto kaarne_do_build_" << name << "\n";
            }
            out << "echo [kaarne-build] KAARNE_BUILD_CONFIG \"%KAARNE_BUILD_CONFIG%\" with mode \"%KBLD_MODE%\" is not offered by this profile "
                   "(configurations: "
                << configuration_names_text(configuration_dirs) << "; modes: configure^|build) 1>&2\n";
            out << "exit /b 2\n";
            out << "\n";
            for (const auto& [name, dir] : configuration_dirs)
            {
                const std::string config_configure = bat_step_or_noop(
                    normalize_command_for_bat(expand_build_dir_token(profile.configurations.at(name).configure, windows_path(dir))), "configure");
                out << ":kaarne_do_configure_" << name << "\n";
                out << config_configure << "\n";
                out << "exit /b !errorlevel!\n";
                out << "\n";
                out << ":kaarne_do_build_" << name << "\n";
                out << config_configure << "\n";
                out << "if !errorlevel! neq 0 exit /b !errorlevel!\n";
                out << "start /BELOWNORMAL /B /WAIT ninja -C \"" << windows_path(dir) << "\" !KBLD_TARGETS!\n";
                out << "exit /b !errorlevel!\n";
                out << "\n";
            }
            out << ":kaarne_do_configure\n";
            out << configure_step << "\n";
            out << "exit /b !errorlevel!\n";
            out << "\n";
            out << ":kaarne_do_build\n";
            out << configure_step << "\n";
            out << "if !errorlevel! neq 0 exit /b !errorlevel!\n";
            out << build_step << "\n";
            out << "exit /b !errorlevel!\n";
            out << "\n";
            // See sharded_concurrent_test_program. The predicate: the
            // build tool's phase env is EXACTLY the gate's concurrent phase
            // (a quick/touched scope carries --kaarne-quick/--kaarne-files
            // there too, the exclusive phase --kaarne-phase=exclusive, a
            // manual run nothing -- all of them keep the serial line), in
            // the flag's one spelling, and TEST_SHARDS is not 1. `!VAR!`
            // (delayed) so a value with quotes/specials can't break the `if`. Then the runner, its
            // map, powershell and a working python must all be there, else
            // the serial line runs after one NOTE. The shard count itself
            // (TEST_SHARDS > .kaarne/build.json gate.phases.
            // concurrentShards > 4) is resolved by the runner; 1 makes it
            // exec the serial command with inherited output (no byte of
            // its own). The python runs under powershell.exe only as the
            // wrapper scripts/run-tests.ps1 is: its output goes straight to
            // this launcher's stdout handle (no re-encoding), and the shard
            // processes stay in this launcher's Job Object, so the build
            // tool's cancel/linger kill of the tree reaches them.
            const auto sharded_program = sharded_concurrent_test_program(profile, worktree_path, "run-tests.ps1");
            const auto test_binary = test_binary_resolution(profile);
            out << ":kaarne_do_test\n";
            out << "call :kaarne_ensure_test_isolation\n";
            if (test_binary)
            {
                out << "call :kaarne_resolve_test_binary\n";
            }
            if (sharded_program)
            {
                for (const std::string_view flag : kConcurrentPhaseFlags)
                {
                    out << "if \"!KAARNE_TEST_ARGS!\"==\"" << flag
                        << "\" if not \"!KAARNE_TEST_SHARDS!\"==\"1\" goto kaarne_do_test_sharded\n";
                }
            }
            out << test_step << "\n";
            out << "exit /b !errorlevel!\n";
            out << "\n";
            if (sharded_program)
            {
                // sharded_program implies test_binary: both need a repo-relative test binary under CMake.
                const std::string binary = "\"!KAARNE_TEST_BINARY!\"";
                out << "rem --- the gate's concurrent phase in shards (scripts\\run-tests.ps1 --gate, one merged doctest-shaped log) ---\n";
                out << ":kaarne_do_test_sharded\n";
                out << "if not exist \"scripts\\run-tests.ps1\" goto kaarne_do_test_unsharded\n";
                out << "if not exist \"tests\\shard-map.json\" goto kaarne_do_test_unsharded\n";
                out << "where powershell >nul 2>&1 || goto kaarne_do_test_unsharded\n";
                out << "python -c \"\" >nul 2>&1 || python3 -c \"\" >nul 2>&1 || goto kaarne_do_test_unsharded\n";
                out << "powershell -NoProfile -ExecutionPolicy Bypass -File \"scripts\\run-tests.ps1\" --gate --binary " << binary << "\n";
                out << "exit /b !errorlevel!\n";
                out << ":kaarne_do_test_unsharded\n";
                out << "echo [kaarne-shards] NOTE: scripts\\run-tests.ps1, tests\\shard-map.json, powershell or a working python is "
                       "missing -- the concurrent phase runs unsharded\n";
                out << test_step << "\n";
                out << "exit /b !errorlevel!\n";
                out << "\n";
            }
            out << ":kaarne_do_all\n";
            out << configure_step << "\n";
            out << "if !errorlevel! neq 0 exit /b !errorlevel!\n";
            out << build_step << "\n";
            out << "if !errorlevel! neq 0 exit /b !errorlevel!\n";
            out << "call :kaarne_ensure_test_isolation\n";
            if (test_binary)
            {
                out << "call :kaarne_resolve_test_binary\n";
            }
            out << test_step << "\n";
            if (profile.desktop.has_value() && profile.desktop->inAll)
            {
                // The profile opted the desktop shell into `all`.
                out << "if !errorlevel! neq 0 exit /b !errorlevel!\n";
                out << "set \"KBLD_TARGETS= optional\"\n";
                out << "goto kaarne_do_desktop\n";
            }
            else
            {
                out << "exit /b !errorlevel!\n";
            }
            out << "\n";
            if (profile.desktop.has_value())
            {
                emit_bat_desktop_mode(out, profile, worktree_path);
            }
            // Called (never fallen into -- both call sites above
            // `exit /b` right after their own test_step) ahead of every
            // test_step invocation. Fills in any of the six KAARNE_*
            // isolation roots the caller didn't already export with a
            // fresh throwaway tree under %TEMP%, so a bare `kaarne-build.bat
            // test`/`all` run -- from a developer's own shell, a CLion run
            // configuration with no environment block, or any other caller
            // that forgot the documented export recipe
            // -- can never let a real root fall through to whatever test
            // binary this repo's own test step runs (the doctest-global
            // guard, tests/support/env_isolation_guard.hpp, is the actual
            // safety backstop if even THIS still leaves something unset;
            // this is the self-heal convenience layer). `if "%VAR%"==""` (rather
            // than `if not defined VAR`) only fills GAPS -- deliberately
            // treats a var that is DEFINED-BUT-EMPTY the same as truly
            // unset (an env-override mechanism that replaces-in-place with
            // an empty value, rather than removing the entry outright, is
            // exactly how this codebase's own AgentProcess::spawn
            // env_overrides work -- ProcessSupervisor.cpp's
            // environment_block_without_serving_config never deletes an
            // entry, it always rewrites "NAME=value" in place -- so
            // `not defined` alone could not be trusted to catch that
            // shape). An explicit caller export of any one of these with a
            // REAL, non-empty value always wins, same as every other env
            // line this generator emits.
            //
            // Gap-filling alone let a
            // worker's OWN session roots through -- a Kaarne agent shell
            // carries KAARNE_PROJECT_ROOT/KAARNE_WORKTREES_ROOT/KAARNE_BUILD_
            // ROOT/KAARNE_CACHE_ROOT pointed at real machine roots, none of
            // them "unset", so a bare `kaarne-build.bat test` from that shell
            // handed them straight to the test binary (TEST-
            // ESCAPE guard "ABORT: KAARNE_PROJECT_ROOT=... exit=3").
            // KAARNE_TEST_ROOT is the opt-in every isolation recipe sets
            // (the build tool's own job env included): with
            // it EMPTY the caller never isolated anything, so every one of
            // the six roots in this env belongs to the launching session and
            // is dropped before the gap-fill below replaces it. With it SET,
            // the caller's explicit exports still win, exactly as before.
            //
            // KAARNE_TEST_ROOT is the one spelling taken here.
            out << ":kaarne_ensure_test_isolation\n";
            out << "if not \"%KAARNE_TEST_ROOT%\"==\"\" goto kaarne_test_isolation_fill\n";
            out << "set \"KAARNE_TEST_ROOT=%TEMP%\\kaarne-test-root-%RANDOM%%RANDOM%\"\n";
            for (const auto& root : kIsolationRoots)
            {
                out << "set \"" << new_env(root.suffix) << "=\"\n";
            }
            out << "goto kaarne_test_isolation_fill\n";
            out << ":kaarne_test_isolation_fill\n";
            for (const auto& root : kIsolationRoots)
            {
                if (!root.dir.empty())
                {
                    out << "if \"%" << new_env(root.suffix) << "%\"==\"\" set \"" << new_env(root.suffix) << "=%KAARNE_TEST_ROOT%\\" << root.dir
                        << "\"\n";
                }
            }
            out << "goto :eof\n";
            out << "\n";
            if (test_binary)
            {
                // See test_binary_resolution (the named file only).
                const auto bat_path = [](std::string path) {
                    std::replace(path.begin(), path.end(), '/', '\\');
                    return ".\\" + path;
                };
                out << ":kaarne_resolve_test_binary\n";
                out << "set \"KAARNE_TEST_BINARY=" << bat_path(test_binary->named) << "\"\n";
                out << "goto :eof\n";
                out << "\n";
            }

            out << ":kaarne_system_dispatch\n";
            out << "set \"KBLD_SUBSYSTEM=%~2\"\n";
            out << "set \"KBLD_SUBMODE=%~3\"\n";
            out << "if \"%KBLD_SUBMODE%\"==\"\" set \"KBLD_SUBMODE=all\"\n";
            out << "if /I \"%KBLD_SUBSYSTEM%\"==\"cargo\" goto kaarne_cargo_ok\n";
            out << "echo [kaarne-build] --system %KBLD_SUBSYSTEM% is not wired in v1 -- only \"cargo\" secondary systems are supported 1>&2\n";
            out << "exit /b 2\n";
            out << ":kaarne_cargo_ok\n";

            auto cargo_secondary = find_cargo_secondary(profile, worktree_path);
            if (!cargo_secondary)
            {
                out << "echo [kaarne-build] no cargo secondary system detected in this repo's BuildProfile 1>&2\n";
                out << "exit /b 2\n";
            }
            else
            {
                const auto& [cargo_dir, cargo_profile] = *cargo_secondary;
                out << "set \"KBLD_CARGO_DIR=" << windows_path(cargo_dir) << "\"\n";
                // toolchain init for cargo
                // too. The original design dispatched `--system
                // cargo` away BEFORE the toolchain-init block specifically
                // because "a Cargo-only invocation doesn't need" it
                // (this function's own header comment) — true for a bare
                // Rust crate, false for Kaarne's own kaarne-desktop: its
                // tauri-winres build dependency shells out to RC.EXE (the
                // Windows resource compiler) to embed the app icon, which
                // only lives on PATH after vcvars64 runs; without it the
                // build fails with `tauri-winres: "Are you sure you
                // have RC.EXE in your $PATH..."`.
                // This used to be a
                // hand-duplicated copy of the default (non-cargo) path's
                // own toolchain-init sequence, under its own labels (goto
                // targets must be unique per generated file) — exactly the
                // kind of drift that let this branch fall behind the
                // default path's own full-path vswhere resolution. Now
                // both branches emit from the SAME generator function
                // (emit_vcvars64_discovery_block, above), just with a
                // different label prefix so the two emissions coexist in
                // one generated script without goto collisions.
                emit_vcvars64_discovery_block(out, profile, "kaarne_cargo");
                // Target-dir decision: SHARED
                // across every worktree of THIS repo, not the per-
                // secondary-subdirectory value BuildProfileDetector's own
                // detect_cargo() computed above (it was resolved rooted at
                // `cargo_dir`, e.g. `<worktree>/desktop/src-tauri` — every
                // worktree of this repo shares that same relative
                // subdirectory name, so a value derived from it is
                // meaningless as a per-worktree OR per-repo key). Cargo's
                // own target dir is safe to share between checkouts of the
                // SAME crate graph (content/flag-hashed fingerprints, not
                // absolute-path-keyed the way MSVC's own debug info is —
                // the documented MSVC/sccache cross-worktree-hit-rate
                // caveat does not apply here), and sharing it means a
                // rebuild in a SECOND worktree can reuse already-linked
                // artifacts, not just sccache's own object-level hits.
                // Deliberately placed as a SIBLING of build_root()/
                // <repo-slug>/, never INSIDE it: that inner level is
                // exactly what reap_worktrees' own stray-
                // reconciliation sweep enumerates and reclaims (this
                // file's own reap_worktrees doc comment: "a SECOND pass
                // lists build_root()/repo_worktree_subdir_name(repo_root)'s
                // own immediate subdirectories and reclaims any whose name
                // doesn't match... any worktree... just processed") — a
                // same-level "cargo-target-<repo>" entry would look exactly
                // like an abandoned branch-slug to that sweep and could be
                // deleted out from under a build still running in another
                // worktree. A sibling of the repo-slug directory itself is
                // never enumerated by that sweep, and is never touched by
                // any single worktree's own delete_build either
                // (worktree_build_dir/reap_one_worktree only ever delete
                // the branch-slug directory, never build_root() itself or
                // its other top-level entries).
                const std::filesystem::path shared_cargo_target_dir =
                    build_root() / (std::string("cargo-target-") + utf8_string(worktree_build_dir(worktree_path).parent_path().filename()));
                for (const auto& [key, value] : cargo_profile.env)
                {
                    if (key == "CARGO_TARGET_DIR")
                    {
                        continue; // overridden below with the shared, repo-level path
                    }
                    out << "set \"" << key << "=" << windows_path(path_from_utf8(value)) << "\"\n";
                }
                out << "set \"CARGO_TARGET_DIR=" << windows_path(shared_cargo_target_dir) << "\"\n";
                // The build tool's `desktop` gate phase gives
                // its cargo run a target dir of its own under the cache root.
                out << "if defined KAARNE_CARGO_TARGET_DIR set \"CARGO_TARGET_DIR=%KAARNE_CARGO_TARGET_DIR%\"\n";
                out << "pushd \"%KBLD_CARGO_DIR%\"\n";
                out << "if /I \"%KBLD_SUBMODE%\"==\"configure\" goto kaarne_cargo_configure\n";
                out << "if /I \"%KBLD_SUBMODE%\"==\"build\" goto kaarne_cargo_build\n";
                out << "if /I \"%KBLD_SUBMODE%\"==\"test\" goto kaarne_cargo_test\n";
                out << "if /I \"%KBLD_SUBMODE%\"==\"all\" goto kaarne_cargo_all\n";
                out << "echo [kaarne-build] unknown mode \"%KBLD_SUBMODE%\" for --system cargo 1>&2\n";
                out << "popd\n";
                out << "exit /b 2\n";
                out << "\n";
                out << ":kaarne_cargo_configure\n";
                out << "popd\n";
                out << "echo [kaarne-build] cargo has no separate configure step -- nothing to do\n";
                out << "exit /b 0\n";
                out << "\n";
                out << ":kaarne_cargo_build\n";
                out << bat_step_or_noop(normalize_command_for_bat(cargo_profile.build), "build") << "\n";
                out << "set \"KBLD_RC=!errorlevel!\"\n";
                out << "popd\n";
                out << "exit /b %KBLD_RC%\n";
                out << "\n";
                out << ":kaarne_cargo_test\n";
                out << bat_step_or_noop(normalize_command_for_bat(cargo_profile.test), "test") << "\n";
                out << "set \"KBLD_RC=!errorlevel!\"\n";
                out << "popd\n";
                out << "exit /b %KBLD_RC%\n";
                out << "\n";
                out << ":kaarne_cargo_all\n";
                out << bat_step_or_noop(normalize_command_for_bat(cargo_profile.build), "build") << "\n";
                out << "if !errorlevel! neq 0 goto kaarne_cargo_all_failed\n";
                out << bat_step_or_noop(normalize_command_for_bat(cargo_profile.test), "test") << "\n";
                out << "set \"KBLD_RC=!errorlevel!\"\n";
                out << "popd\n";
                out << "exit /b %KBLD_RC%\n";
                out << ":kaarne_cargo_all_failed\n";
                out << "set \"KBLD_RC=!errorlevel!\"\n";
                out << "popd\n";
                out << "exit /b %KBLD_RC%\n";
            }

            // cmd.exe's GOTO/CALL label scanner can miss a valid label at
            // particular byte offsets in an LF-only batch file. The same
            // generated script with native CRLF has no such offset failure.
            const std::string rendered = out.str();
            std::string crlf;
            crlf.reserve(rendered.size() + rendered.size() / 20);
            for (const char ch : rendered)
            {
                if (ch == '\n' && (crlf.empty() || crlf.back() != '\r'))
                    crlf.push_back('\r');
                crlf.push_back(ch);
            }
            return crlf;
        }

        // Renders `kaarne-build.sh` — the POSIX mirror of kaarne-build.bat
        // above. Untested on POSIX (the development box is Windows-only) but kept syntactically conservative
        // (plain POSIX `sh`, `case`/`if`, no bashisms) specifically so a
        // real POSIX box has a reasonable chance of it working as-is.
        // `set -e` does the same "stop on the first failing step" job the
        // .bat's own `if !errorlevel! neq 0` checks do explicitly. There
        // is no vcvars/MSVC-equivalent toolchain-discovery step here (vswhere/
        // vcvars64 is a Windows-only
        // concept) — an explicit `toolchainInit` command, if the profile
        // sets one, is still honored (sourced), for a foreign POSIX build
        // that genuinely needs one of its own.
        [[nodiscard]] std::string generate_kaarne_build_sh(
            const kaarne::Build::BuildProfile& profile, const std::filesystem::path& worktree_path, const std::filesystem::path& central_build_dir)
        {
            std::ostringstream out;
            out << "#!/bin/sh\n";
            out << "# " << kLauncherGeneratedMarkerNext << " -- DO NOT EDIT BY HAND.\n";
            out << "# Re-run provisioning (or relaunch a session into this worktree) to regenerate.\n";
            out << "# Derived from this repo's resolved BuildProfile (system=" << kaarne::Build::to_string(profile.system) << ").\n";
            out << "# " << kLauncherProfileFingerprintTagNext << launcher_profile_fingerprint(worktree_path) << "\n";
            out << "# Usage: ./kaarne-build.sh [configure|build|test|all] [ninja-target...]\n";
            out << "#        ./kaarne-build.sh --system cargo [configure|build|test|all]\n";
            out << "set -e\n";
            out << "\n";
            out << "KBLD_MODE=\"${1:-all}\"\n";
            out << "if [ \"$KBLD_MODE\" = \"--system\" ]; then\n";
            out << "    KBLD_SUBSYSTEM=\"$2\"\n";
            out << "    KBLD_SUBMODE=\"${3:-all}\"\n";
            out << "    if [ \"$KBLD_SUBSYSTEM\" != \"cargo\" ]; then\n";
            out << "        echo \"[kaarne-build] --system $KBLD_SUBSYSTEM is not wired in v1 -- only 'cargo' secondary systems are supported\" 1>&2\n";
            out << "        exit 2\n";
            out << "    fi\n";

            auto cargo_secondary = find_cargo_secondary(profile, worktree_path);
            if (!cargo_secondary)
            {
                out << "    echo \"[kaarne-build] no cargo secondary system detected in this repo's BuildProfile\" 1>&2\n";
                out << "    exit 2\n";
            }
            else
            {
                const auto& [cargo_dir, cargo_profile] = *cargo_secondary;
                out << "    KBLD_CARGO_DIR=\"" << generic_separators(cargo_dir) << "\"\n";
                // Same shared, repo-level
                // CARGO_TARGET_DIR override as generate_kaarne_build_bat's
                // own cargo branch; see that function's comment for the
                // full target-dir-sharing reasoning (POSIX mirror only,
                // untested on POSIX, like the rest of kaarne-build.sh).
                const std::filesystem::path shared_cargo_target_dir =
                    build_root() / (std::string("cargo-target-") + utf8_string(worktree_build_dir(worktree_path).parent_path().filename()));
                for (const auto& [key, value] : cargo_profile.env)
                {
                    if (key == "CARGO_TARGET_DIR")
                    {
                        continue; // overridden below with the shared, repo-level path
                    }
                    out << "    export " << key << "=\"" << value << "\"\n";
                }
                out << "    export CARGO_TARGET_DIR=\"" << generic_separators(shared_cargo_target_dir) << "\"\n";
                // See the .bat branch above.
                out << "    if [ -n \"${KAARNE_CARGO_TARGET_DIR:-}\" ]; then export CARGO_TARGET_DIR=\"$KAARNE_CARGO_TARGET_DIR\"; fi\n";
                out << "    cd \"$KBLD_CARGO_DIR\"\n";
                out << "    case \"$KBLD_SUBMODE\" in\n";
                out << "        configure)\n";
                out << "            echo \"[kaarne-build] cargo has no separate configure step -- nothing to do\"\n";
                out << "            ;;\n";
                out << "        build)\n";
                out << "            " << sh_step_or_noop(normalize_command_for_sh(cargo_profile.build), "build") << "\n";
                out << "            ;;\n";
                out << "        test)\n";
                out << "            " << sh_step_or_noop(normalize_command_for_sh(cargo_profile.test), "test") << "\n";
                out << "            ;;\n";
                out << "        all)\n";
                out << "            " << sh_step_or_noop(normalize_command_for_sh(cargo_profile.build), "build") << "\n";
                out << "            " << sh_step_or_noop(normalize_command_for_sh(cargo_profile.test), "test") << "\n";
                out << "            ;;\n";
                out << "        *)\n";
                out << "            echo \"[kaarne-build] unknown mode '$KBLD_SUBMODE' for --system cargo\" 1>&2\n";
                out << "            exit 2\n";
                out << "            ;;\n";
                out << "    esac\n";
            }
            out << "    exit 0\n";
            out << "fi\n";
            out << "\n";
            out << "if [ $# -gt 0 ]; then\n";
            out << "    shift\n";
            out << "fi\n";
            out << "KBLD_TARGETS=\"$*\"\n";
            out << "\n";

            if (profile.system == kaarne::Build::BuildSystem::None)
            {
                out << "echo \"[kaarne-build] no known build system detected for this repo -- resolved profile:\"\n";
                out << "echo '" << profile.to_json().dump() << "'\n";
                out << "exit 2\n";
                out << "\n";
            }

            // Same restriction as the .bat
            // mirror above -- only CMake/Cargo have ever needed an explicit
            // toolchainInit; gradle/maven/npm/pnpm/godot skip this block
            // entirely (their profiles never set toolchainInit anyway, but
            // an explicit skip documents the intent instead of relying on
            // that being an accident).
            const bool sh_needs_toolchain_init =
                profile.system == kaarne::Build::BuildSystem::CMake || profile.system == kaarne::Build::BuildSystem::Cargo;
            if (sh_needs_toolchain_init)
            {
                out << "# --- toolchain init (POSIX has no vcvars equivalent -- an explicit\n";
                out << "# profile-level toolchainInit, when set, is still honored) ---\n";
                out << "KBLD_TOOLCHAIN_INIT=\"" << generic_separators(path_from_utf8(profile.toolchainInit)) << "\"\n";
                out << "if [ -n \"$KBLD_TOOLCHAIN_INIT\" ]; then\n";
                out << "    if [ -f \"$KBLD_TOOLCHAIN_INIT\" ]; then\n";
                out << "        . \"$KBLD_TOOLCHAIN_INIT\"\n";
                out << "    else\n";
                out << "        echo \"[kaarne-build] WARNING: toolchainInit '$KBLD_TOOLCHAIN_INIT' not found -- continuing without it\" 1>&2\n";
                out << "    fi\n";
                out << "fi\n";
                out << "\n";
            }

            // Computed here (POSIX mirror of
            // the .bat generator's own move) so both the SCCACHE_
            // BASEDIRS line and the identity/basedirs check below can use
            // it.
            const bool sh_launcher_is_kaarne_fork =
                !profile.cache.launcher.empty() &&
                std::filesystem::absolute(path_from_utf8(profile.cache.launcher)).lexically_normal() ==
                    std::filesystem::absolute(kaarne_sccache_fork_path(path_from_utf8(profile.cache.root))).lexically_normal();

            out << "# --- shared cache / build env ---\n";
            out << "export KBLD_COMPILER_LAUNCHER=\"" << generic_separators(path_from_utf8(profile.cache.launcher)) << "\"\n";
            out << "export CPM_SOURCE_CACHE=\"" << generic_separators(path_from_utf8(profile.cache.sourceCache)) << "\"\n";
            if (!profile.cache.root.empty())
            {
                const SccacheEnvironment sccache_env = sh_launcher_is_kaarne_fork
                                                            ? sccache_environment(path_from_utf8(profile.cache.root), kaarne_sccache_basedir_globs())
                                                            : sccache_environment(path_from_utf8(profile.cache.root));
                out << "export SCCACHE_DIR=\"" << generic_separators(sccache_env.dir) << "\"\n";
                out << "export SCCACHE_CACHE_SIZE=\"" << sccache_env.cache_size << "\"\n";
                out << "export SCCACHE_SERVER_PORT=\"" << sccache_env.server_port << "\"\n";
                if (sccache_env.basedirs)
                {
                    // Same client-side-backstop reasoning as
                    // the .bat branch above.
                    out << "export SCCACHE_BASEDIRS=\"" << *sccache_env.basedirs << "\"\n";
                }
                if (sccache_env.used_s3_backend)
                {
                    // Same fields as the .bat branch above.
                    out << "export SCCACHE_BUCKET=\"" << *sccache_env.s3_bucket << "\"\n";
                    out << "export SCCACHE_ENDPOINT=\"" << *sccache_env.s3_endpoint << "\"\n";
                    if (sccache_env.s3_region)
                    {
                        out << "export SCCACHE_REGION=\"" << *sccache_env.s3_region << "\"\n";
                    }
                    out << "export SCCACHE_S3_KEY_PREFIX=\"" << *sccache_env.s3_key_prefix << "\"\n";
                    out << "export SCCACHE_S3_USE_SSL=\"" << (*sccache_env.s3_use_ssl ? "true" : "false") << "\"\n";
                }
            }
            for (const auto& [key, value] : profile.env)
            {
                out << "export " << key << "=\"" << value << "\"\n";
            }
            out << "\n";

            // POSIX mirror of the .bat
            // branch above -- see that block's own comment for the full
            // reasoning. Only emitted when the resolved launcher IS
            // Kaarne's own fork.
            {
                if (sh_launcher_is_kaarne_fork)
                {
                    // POSIX mirror of the .bat branch's
                    // own extended check; see that block's comment for the
                    // full reasoning (identity marker AND a non-"(none)"
                    // Base directories line, a lightweight backstop -- the
                    // daemon's own ensure_kaarne_sccache_server is the
                    // authoritative, exact check).
                    out << "# --- Kaarne's own sccache server must be served by the fork with the right Base directories ---\n";
                    // An EMPTY answer (busy server, timeout,
                    // any failed query) is not evidence of a wrong server
                    // and never stops the shared one -- same positive-
                    // evidence rule as the .bat branch above.
                    out << "KBLD_SCCACHE_CHECK=\"$(\"$KBLD_COMPILER_LAUNCHER\" --show-stats 2>/dev/null)\"\n";
                    out << "if [ -z \"$KBLD_SCCACHE_CHECK\" ]; then\n";
                    out << "    :\n";
                    out << "elif echo \"$KBLD_SCCACHE_CHECK\" | grep -q '+kaarne' && ! echo \"$KBLD_SCCACHE_CHECK\" | grep -q 'Base directories *(none)'; then\n";
                    out << "    :\n";
                    out << "else\n";
                    out << "    echo \"[kaarne-build] sccache server on port $SCCACHE_SERVER_PORT is not Kaarne's fork or has no Base directories -- stopping it (this port only)\" 1>&2\n";
                    out << "    \"$KBLD_COMPILER_LAUNCHER\" --stop-server >/dev/null 2>&1 || true\n";
                    out << "fi\n";
                    out << "\n";
                }
            }

            // The POSIX mirror of the
            // .bat's own KBLD_GRADLE_CMD resolution -- `./gradlew`
            // (quoted, `./`-prefixed -- never a bare repo-local script
            // name) when the unix wrapper exists, `gradle` on PATH as the
            // explicitly-warned fallback otherwise. Unlike cmd.exe, sh has
            // no "invoking a script without `call`" control-transfer
            // hazard (every command here already forks its own process),
            // so no `call`-equivalent is needed.
            if (profile.system == kaarne::Build::BuildSystem::Gradle)
            {
                out << "if [ -f gradlew ]; then\n";
                out << "    KBLD_GRADLE_CMD=\"./gradlew\"\n";
                out << "else\n";
                out << "    echo \"[kaarne-build] gradlew not found -- falling back to 'gradle' on PATH\" 1>&2\n";
                out << "    KBLD_GRADLE_CMD=\"gradle\"\n";
                out << "fi\n";
                out << "\n";
            }

            // POSIX mirror of the .bat
            // generator's own normalize_command_for_bat call -- see that
            // function's comment.
            const std::string configure_step = sh_step_or_noop(normalize_command_for_sh(profile.configure), "configure");
            std::string build_step;
            std::string test_step;
            if (profile.system == kaarne::Build::BuildSystem::CMake)
            {
                build_step = "ninja -C \"" + generic_separators(central_build_dir) + "\" $KBLD_TARGETS";
                test_step = sh_step_or_noop(normalize_command_for_sh(profile.test), "test");
                if (const auto resolution = test_binary_resolution(profile))
                {
                    test_step = "\"$KAARNE_TEST_BINARY\"" + resolution->rest;
                }
            }
            else if (profile.system == kaarne::Build::BuildSystem::Gradle)
            {
                build_step = "\"$KBLD_GRADLE_CMD\" build";
                test_step = "\"$KBLD_GRADLE_CMD\" test";
            }
            else
            {
                // Cargo (primary), Maven, Npm/Pnpm, Godot -- the detector's
                // own resolved command string, verbatim (modulo the same
                // repo-relative normalization above), never hardcoded.
                build_step = sh_step_or_noop(normalize_command_for_sh(profile.build), "build");
                test_step = sh_step_or_noop(normalize_command_for_sh(profile.test), "test");
            }

            // POSIX mirror of generate_kaarne_build_bat's own
            // :kaarne_ensure_test_isolation (see that function's comment for
            // the full reasoning): fills any of the six KAARNE_* isolation
            // roots the caller didn't already export with a fresh throwaway
            // tree under $TMPDIR (falling back to /tmp, same convention
            // std::filesystem::temp_directory_path() and every other POSIX
            // tool this repo shells out to already follows when TMPDIR is
            // unset), so a bare `./kaarne-build.sh test`/`all` run can never
            // let a real root fall through to whatever test binary the test
            // step runs -- the doctest-global guard, tests/support/
            // env_isolation_guard.hpp, is the actual safety backstop if
            // even THIS still leaves something unset; this is the self-heal
            // convenience layer. `[ -z "$VAR" ]` -- POSIX sh's own natural
            // equivalent of the .bat's `if "%VAR%"==""` -- already treats a
            // var that is exported-but-empty the same as truly unset,
            // matching that same fix's own documented reasoning (a
            // replace-in-place-with-empty env override, never a deleted
            // entry, is how this codebase's own AgentProcess::spawn
            // env_overrides work). An explicit caller export of any one of
            // these with a REAL, non-empty value always wins, same as every
            // other env line this generator emits. No $RANDOM (a bash/ksh
            // extension -- this script is `#!/bin/sh`, POSIX only): PID
            // ($$) plus a wall-clock timestamp keep this unique enough
            // against a sibling invocation without relying on a
            // non-portable builtin.
            // Same "no KAARNE_TEST_ROOT => the six roots in
            // this env are the launching SESSION's, drop them" rule as the
            // .bat's own :kaarne_ensure_test_isolation -- see its comment.
            const auto test_binary = test_binary_resolution(profile);
            if (test_binary)
            {
                // See test_binary_resolution (the named file only).
                const auto sh_path = [](std::string path) {
                    std::replace(path.begin(), path.end(), '\\', '/');
                    return path.rfind("./", 0) == 0 ? path : "./" + path;
                };
                out << "kaarne_resolve_test_binary() {\n";
                out << "    KAARNE_TEST_BINARY=\"" << sh_path(test_binary->named) << "\"\n";
                out << "}\n";
            }
            // The new spelling only, as in the .bat.
            out << "kaarne_ensure_test_isolation() {\n";
            out << "    if [ -n \"${KAARNE_TEST_ROOT:-}\" ]; then\n";
            out << "        :\n";
            out << "    else\n";
            out << "        KAARNE_TEST_ROOT=\"${TMPDIR:-/tmp}/kaarne-test-root-$$-$(date +%s 2>/dev/null || echo 0)\"\n";
            out << "        unset";
            for (const auto& root : kIsolationRoots)
            {
                out << " " << new_env(root.suffix);
            }
            out << "\n";
            out << "    fi\n";
            out << "    export KAARNE_TEST_ROOT\n";
            for (const auto& root : kIsolationRoots)
            {
                const std::string name = new_env(root.suffix);
                if (root.dir.empty())
                {
                    out << "    if [ -n \"${" << name << ":-}\" ]; then export " << name << "; else unset " << name << "; fi\n";
                    continue;
                }
                out << "    if [ -z \"${" << name << ":-}\" ]; then\n";
                out << "        " << name << "=\"$KAARNE_TEST_ROOT/" << root.dir << "\"\n";
                out << "    fi\n";
                out << "    export " << name << "\n";
            }
            out << "}\n";
            out << "\n";

            // POSIX mirror of the .bat's
            // :kaarne_config_dispatch: BUILD_CONFIG routes configure/build
            // to a named configuration; unset = the default case below, as before.
            if (profile.system == kaarne::Build::BuildSystem::CMake)
            {
                const auto configuration_dirs = configuration_build_dirs(profile, central_build_dir);
                out << "if [ -n \"${KAARNE_BUILD_CONFIG:-}\" ]; then\n";
                out << "    case \"$KAARNE_BUILD_CONFIG:$KBLD_MODE\" in\n";
                for (const auto& [name, dir] : configuration_dirs)
                {
                    const std::string config_configure = sh_step_or_noop(
                        normalize_command_for_sh(expand_build_dir_token(profile.configurations.at(name).configure, generic_separators(dir))),
                        "configure");
                    out << "        " << name << ":configure)\n";
                    out << "            " << config_configure << "\n";
                    out << "            ;;\n";
                    out << "        " << name << ":build)\n";
                    out << "            " << config_configure << "\n";
                    out << "            ninja -C \"" << generic_separators(dir) << "\" $KBLD_TARGETS\n";
                    out << "            ;;\n";
                }
                out << "        *)\n";
                out << "            echo \"[kaarne-build] KAARNE_BUILD_CONFIG '$KAARNE_BUILD_CONFIG' with mode '$KBLD_MODE' is not offered by this "
                       "profile (configurations: "
                    << configuration_names_text(configuration_dirs) << "; modes: configure|build)\" 1>&2\n";
                out << "            exit 2\n";
                out << "            ;;\n";
                out << "    esac\n";
                out << "    exit 0\n";
                out << "fi\n";
                out << "\n";
            }
            out << "case \"$KBLD_MODE\" in\n";
            out << "    configure)\n";
            out << "        " << configure_step << "\n";
            out << "        ;;\n";
            out << "    build)\n";
            out << "        " << configure_step << "\n";
            out << "        " << build_step << "\n";
            out << "        ;;\n";
            out << "    test)\n";
            out << "        kaarne_ensure_test_isolation\n";
            if (test_binary)
            {
                out << "        kaarne_resolve_test_binary\n";
            }
            // The POSIX mirror
            // of the .bat's :kaarne_do_test_sharded (see its comment): the
            // same predicate, scripts/run-tests.sh --gate; the shards stay in
            // this launcher's process group, which the build tool's kill
            // takes down as a whole.
            if (const auto sharded_program = sharded_concurrent_test_program(profile, worktree_path, "run-tests.sh"))
            {
                const std::string binary = "\"$KAARNE_TEST_BINARY\""; // sharded_program implies test_binary
                out << "        if [ \"${KAARNE_TEST_ARGS:-}\" = \"" << kConcurrentPhaseFlags[0] << "\" ] && [ \"${KAARNE_TEST_SHARDS:-}\" != \"1\" ]; then\n";
                out << "            if [ -f scripts/run-tests.sh ] && [ -f tests/shard-map.json ] && command -v bash >/dev/null 2>&1 && "
                       "{ python3 -c \"\" >/dev/null 2>&1 || python -c \"\" >/dev/null 2>&1; }; then\n";
                out << "                bash scripts/run-tests.sh --gate --binary " << binary << "\n";
                out << "                exit $?\n";
                out << "            fi\n";
                out << "            echo \"[kaarne-shards] NOTE: scripts/run-tests.sh, tests/shard-map.json, bash or a working python is missing -- "
                       "the concurrent phase runs unsharded\"\n";
                out << "        fi\n";
            }
            out << "        " << test_step << "\n";
            out << "        ;;\n";
            out << "    all)\n";
            out << "        " << configure_step << "\n";
            out << "        " << build_step << "\n";
            out << "        kaarne_ensure_test_isolation\n";
            if (test_binary)
            {
                out << "        kaarne_resolve_test_binary\n";
            }
            out << "        " << test_step << "\n";
            if (profile.desktop.has_value() && profile.desktop->inAll)
            {
                // The profile opted the desktop shell into `all`.
                out << "        sh \"$0\" desktop optional\n";
            }
            out << "        ;;\n";
            if (profile.desktop.has_value())
            {
                emit_sh_desktop_mode(out, profile, worktree_path);
            }
            out << "    *)\n";
            out << "        echo \"[kaarne-build] unknown mode '$KBLD_MODE' -- expected configure|build|test|all\" 1>&2\n";
            out << "        exit 2\n";
            out << "        ;;\n";
            out << "esac\n";

            return out.str();
        }

        // Writes both generated launchers into `worktree_path`, always
        // overwritten fresh (same "pure Kaarne-synthesized infrastructure,
        // never a repo file to preserve" convention write_cmake_user_
        // presets above already follows — see provision_worktree's own
        // header comment). `kaarne-build.sh` is given the POSIX executable
        // bit off Windows (a no-op — and harmless — on Windows itself,
        // where file permission bits aren't meaningful the same way).
        [[nodiscard]] std::expected<void, Error> write_build_launchers(
            const std::filesystem::path& worktree_path, const kaarne::Build::BuildProfile& profile, const std::filesystem::path& central_build_dir)
        {
            const std::string bat_content = generate_kaarne_build_bat(profile, worktree_path, central_build_dir);
            const std::string sh_content = generate_kaarne_build_sh(profile, worktree_path, central_build_dir);

            {
                std::ofstream out(worktree_path / "kaarne-build.bat", std::ios::trunc | std::ios::binary);
                if (!out)
                {
                    return std::unexpected(Error{.code = 0, .message = "write_build_launchers: could not open kaarne-build.bat for writing"});
                }
                out << bat_content;
                if (!out)
                {
                    return std::unexpected(Error{.code = 0, .message = "write_build_launchers: kaarne-build.bat write failed"});
                }
            }
            {
                const std::filesystem::path sh_path = worktree_path / "kaarne-build.sh";
                std::ofstream out(sh_path, std::ios::trunc | std::ios::binary);
                if (!out)
                {
                    return std::unexpected(Error{.code = 0, .message = "write_build_launchers: could not open kaarne-build.sh for writing"});
                }
                out << sh_content;
                if (!out)
                {
                    return std::unexpected(Error{.code = 0, .message = "write_build_launchers: kaarne-build.sh write failed"});
                }
#ifndef _WIN32
                std::error_code perm_ec;
                std::filesystem::permissions(
                    sh_path, std::filesystem::perms::owner_exec | std::filesystem::perms::group_exec | std::filesystem::perms::others_exec,
                    std::filesystem::perm_options::add, perm_ec);
                // Best-effort -- a permissions failure (unusual filesystem,
                // read-only mount) still leaves a syntactically valid
                // script a caller can `sh kaarne-build.sh` explicitly.
#endif
            }
            return {};
        }
    } // namespace

    // Resolves sccache's ABSOLUTE path at
    // provisioning time so the generated preset never trusts the SPAWNED
    // CHILD's own PATH (ProcessSupervisor.cpp's interrupt_helper_path()
    // sets the identical precedent: "never PATH, never the working
    // directory" for kaarne-interrupt-helper.exe — a child process's
    // inherited PATH is exactly the kind of ambient, easy-to-drift
    // resolution that helper's own header comment rejects). Tries kaarned's
    // OWN process PATH first, then a documented fallback list covering the
    // actual winget install layout sccache lands in
    // (`%LOCALAPPDATA%\Microsoft\WinGet\Packages\<PackageId>*\
    // sccache-v*\sccache.exe`) and a `cargo install sccache` fallback
    // (`~/.cargo/bin`), since a long-lived kaarned process started BEFORE a winget install
    // (or before a shell that added it to PATH) would otherwise resolve
    // nothing despite sccache being genuinely on disk. Returns
    // std::nullopt, never an Error: absence is an expected, honestly-
    // degraded outcome (it must never fail the launch — see
    // write_cmake_user_presets below), not a provisioning failure.
    //
    // Promoted from this file's own anonymous
    // namespace to a real, externally-linked declaration (Worktree.hpp) so
    // BuildProfileDetector.cpp can call THIS implementation instead
    // of the `resolve_sccache_executable_duplicate()` it was forced to
    // carry while this file was off-limits to it — see Worktree.hpp's own
    // doc comment on the declaration for the full history. Behavior is
    // byte-for-byte unchanged from the anonymous-namespace version.
    std::optional<std::filesystem::path> resolve_sccache_executable()
    {
#ifdef _WIN32
        const std::string exe_name = "sccache.exe";
        const char path_separator = ';';
#else
        const std::string exe_name = "sccache";
        const char path_separator = ':';
#endif

        // `std::filesystem::exists` alone treats a 0-byte or otherwise
        // unreadable file as a perfectly good candidate -- exactly the
        // shape a corrupted/interrupted install (or a stand-in that
        // shouldn't have been there at all) leaves behind: e.g.
        // <cache root>\bin\sccache.exe at 0 bytes
        // (.previous sibling intact, real bytes), which this function would
        // otherwise happily resolve and wire into every generated
        // CMakeUserPresets.json as "the" compiler launcher, breaking every
        // single compile routed through it with no clearer symptom than
        // "cl.exe: command not found"/exit 0xC0000135. Checked once here,
        // shared by every candidate below: exists, is a regular file (never
        // a directory), and is non-empty. Logged (not silently skipped) so
        // a 0-byte binary shows up in the daemon's own log instead of
        // surfacing only as a mystery build failure downstream.
        const auto is_usable_binary = [](const std::filesystem::path& candidate) {
            std::error_code exists_ec;
            if (!std::filesystem::exists(candidate, exists_ec) || exists_ec || std::filesystem::is_directory(candidate, exists_ec))
            {
                return false;
            }
            std::error_code size_ec;
            const std::uintmax_t size = std::filesystem::file_size(candidate, size_ec);
            if (size_ec || size == 0)
            {
                std::cerr << "[kaarne] resolve_sccache_executable: rejecting " << utf8_string(candidate)
                          << " -- 0 bytes or unreadable, not a usable sccache binary"
                          << std::endl;
                return false;
            }
            return true;
        };

#ifdef _WIN32
        // Kaarne's own d1trimfile-patched fork,
        // checked FIRST -- see kaarne_sccache_fork_path()'s own comment for
        // why this is the ONE preference that must win over PATH/winget/
        // cargo below (it's what makes cross-worktree sccache hits
        // possible on MSVC at all).
        {
            const std::filesystem::path kaarne_candidate = kaarne_sccache_fork_path(cache_root());
            if (is_usable_binary(kaarne_candidate))
            {
                std::cerr << "[kaarne] resolve_sccache_executable: using Kaarne's own d1trimfile-patched fork at "
                          << utf8_string(kaarne_candidate) << std::endl;
                return std::filesystem::absolute(kaarne_candidate);
            }
        }
#endif

        if (auto path_env = getenv_string("PATH"))
        {
            std::stringstream path_stream(*path_env);
            std::string dir;
            while (std::getline(path_stream, dir, path_separator))
            {
                if (dir.empty())
                {
                    continue;
                }
                const std::filesystem::path candidate = std::filesystem::path(dir) / exe_name;
                if (is_usable_binary(candidate))
                {
                    return std::filesystem::absolute(candidate);
                }
            }
        }

#ifdef _WIN32
        // Documented fallback list — walked only
        // when PATH itself came up empty.
        if (auto local_app_data = getenv_string("LOCALAPPDATA"); local_app_data && !local_app_data->empty())
        {
            const std::filesystem::path winget_packages = std::filesystem::path(*local_app_data) / "Microsoft" / "WinGet" / "Packages";
            std::error_code list_ec;
            if (std::filesystem::exists(winget_packages, list_ec) && !list_ec)
            {
                std::error_code pkg_ec;
                for (const auto& pkg_entry : std::filesystem::directory_iterator(winget_packages, pkg_ec))
                {
                    if (pkg_ec)
                    {
                        break;
                    }
                    if (utf8_string(pkg_entry.path().filename()).find("sccache") == std::string::npos)
                    {
                        continue;
                    }
                    std::error_code inner_ec;
                    for (const auto& inner_entry : std::filesystem::directory_iterator(pkg_entry.path(), inner_ec))
                    {
                        if (inner_ec)
                        {
                            break;
                        }
                        const std::filesystem::path candidate = inner_entry.path() / exe_name;
                        if (is_usable_binary(candidate))
                        {
                            return std::filesystem::absolute(candidate);
                        }
                    }
                }
            }
        }
        if (auto user_profile = getenv_string("USERPROFILE"); user_profile && !user_profile->empty())
        {
            const std::filesystem::path cargo_candidate = std::filesystem::path(*user_profile) / ".cargo" / "bin" / exe_name;
            if (is_usable_binary(cargo_candidate))
            {
                return std::filesystem::absolute(cargo_candidate);
            }
        }
#endif
        return std::nullopt;
    }

    // `sccache --show-stats --stats-format=
    // json`'s real shape (sccache ships no schema): a top-level
    // `{"stats": {...}, "cache_size": <bytes|null>, "max_cache_size":
    // <bytes>, ...}` object, where `stats.cache_hits`/`stats.
    // cache_misses` are themselves `{"counts": {"<language>": <n>, ...},
    // "adv_counts": {...}}` — summed across every language key rather
    // than reading a single fixed key, since a Rust/Cargo build
    // would report under a different language name than "C/C++" and this
    // function has no reason to enumerate every possible one by hand.
    // `cache_size` is JSON `null` (not merely absent) on a freshly
    // created, empty on-disk store — treated identically to "absent" via
    // the `is_number()` guard below, never as 0 (an empty store and a
    // store that failed to report its size are different facts, but
    // this function can't tell them apart from the JSON alone, so it
    // reports the honest nullopt for both rather than guessing 0).
    CacheStats parse_sccache_stats_json(const std::string& json_text)
    {
        CacheStats result;
        nlohmann::json root = nlohmann::json::parse(json_text, /*cb=*/nullptr, /*allow_exceptions=*/false);
        if (root.is_discarded() || !root.is_object())
        {
            return result; // malformed/empty input -- honest defaults, sccache_available stays false
        }
        auto stats_it = root.find("stats");
        if (stats_it == root.end() || !stats_it->is_object())
        {
            return result; // not the shape this function knows how to read
        }
        const nlohmann::json& stats = *stats_it;

        const auto sum_counts = [](const nlohmann::json& stats_obj, const char* key) -> std::optional<std::uint64_t> {
            auto field_it = stats_obj.find(key);
            if (field_it == stats_obj.end() || !field_it->is_object())
            {
                return std::nullopt;
            }
            auto counts_it = field_it->find("counts");
            if (counts_it == field_it->end() || !counts_it->is_object())
            {
                return std::nullopt;
            }
            std::uint64_t total = 0;
            for (const auto& [language, count] : counts_it->items())
            {
                (void)language;
                if (count.is_number_unsigned() || count.is_number_integer())
                {
                    total += count.get<std::uint64_t>();
                }
            }
            return total;
        };

        result.hits = sum_counts(stats, "cache_hits");
        result.misses = sum_counts(stats, "cache_misses");
        if (result.hits && result.misses)
        {
            const std::uint64_t denominator = *result.hits + *result.misses;
            if (denominator > 0)
            {
                // Zero requests (`denominator==0`) leaves hit_rate_percent
                // nullopt on purpose -- see this function's own header
                // comment on why "0%" would be a fabricated number here.
                result.hit_rate_percent = 100.0 * static_cast<double>(*result.hits) / static_cast<double>(denominator);
            }
        }

        if (auto cache_size_it = root.find("cache_size"); cache_size_it != root.end() && cache_size_it->is_number())
        {
            result.cache_size_bytes = cache_size_it->get<std::uint64_t>();
        }
        if (auto max_size_it = root.find("max_cache_size"); max_size_it != root.end() && max_size_it->is_number())
        {
            result.max_cache_size_bytes = max_size_it->get<std::uint64_t>();
        }

        // A JSON blob that parsed and had the "stats" object this
        // function knows how to read IS a real answer from a real
        // server, even if this particular server has seen zero requests
        // yet (hits/misses/hit_rate all legitimately empty/nullopt in
        // that case) -- see CacheStats' own header comment for why
        // `sccache_available` and `hit_rate_percent` are independent
        // signals, not one implying the other.
        result.sccache_available = true;
        return result;
    }

    // See this function's own doc comment in Worktree.hpp — the one
    // shared derivation of the sccache env triple, used by
    // write_cmake_user_presets, generate_kaarne_build_bat,
    // generate_kaarne_build_sh, and cache_stats below.
    SccacheEnvironment sccache_environment(
        const std::filesystem::path& cache_root, const std::vector<std::filesystem::path>& basedir_roots,
        std::optional<bool> s3_reachable_override)
    {
        SccacheEnvironment env{kaarne_sccache_server_port(), cache_root / "sccache", "20G", std::nullopt};
        if (!basedir_roots.empty())
        {
            // ';' on Windows (docs/Configuration.md), ':' elsewhere -- the separator CMake splits
            // SCCACHE_BASEDIRS on (Cmake/KaarneNoPathDefines.cmake). Joined through Platform::Paths so the
            // two can never disagree again: it used to be ';' unconditionally.
            std::vector<std::string> parts;
            parts.reserve(basedir_roots.size());
            for (const auto& root : basedir_roots)
            {
                parts.push_back(generic_separators(root));
            }
            env.basedirs = Platform::join_path_list(parts, Platform::path_list_separator());
        }

        // SCCACHE_DIR above is ALWAYS set --
        // it stays the local fallback regardless of backend, and is the
        // one thing every existing caller (Local backend, the default)
        // already relied on. The s3_* fields below are additive: unset
        // (used_s3_backend stays false) unless the resolved backend is
        // S3 and the endpoint is reachable right now.
        const auto backend = resolve_cache_backend();
        if (backend.config.backend == CacheBackend::S3 && backend.config.s3_endpoint && backend.config.s3_bucket)
        {
            const bool reachable = s3_reachable_override.has_value()
                                        ? *s3_reachable_override
                                        : probe_s3_endpoint_reachable(*backend.config.s3_endpoint, backend.config.s3_use_ssl);
            if (reachable)
            {
                env.used_s3_backend = true;
                env.s3_bucket = backend.config.s3_bucket;
                env.s3_endpoint = backend.config.s3_endpoint;
                // sccache's own docs/S3.md treats SCCACHE_REGION as
                // effectively required, not optional -- "If you have set
                // SCCACHE_ENDPOINT, you can set SCCACHE_REGION to auto."
                // Kaarne's whole S3 design is "custom endpoint always set"
                // (that's the point -- a self-hosted MinIO, never AWS
                // proper), so an operator who never passed --region gets
                // "auto" rather than a missing var sccache might reject or
                // misbehave without.
                env.s3_region = backend.config.s3_region.value_or("auto");
                env.s3_key_prefix = backend.config.s3_key_prefix;
                env.s3_use_ssl = backend.config.s3_use_ssl;
            }
            else
            {
                // sccache does NOT tier local+remote (docs/S3.md — an
                // unreachable remote is a hard per-compile error, not a
                // silent degrade) -- Kaarne owns the fallback instead, once
                // here, rather than letting every single compile in this
                // worktree fail against a dead endpoint. SCCACHE_DIR (set
                // above, unconditionally) is what actually carries the
                // fallback -- this branch only decides NOT to add the s3_*
                // fields on top of it.
                env.fallback_reason = "cache backend \"s3\" configured (endpoint " + *backend.config.s3_endpoint +
                    ") but unreachable at provisioning time -- falling back to the local disk cache (SCCACHE_DIR)";
                std::cerr << "[kaarne] " << *env.fallback_reason << std::endl;
            }
        }

        return env;
    }

    CacheStats cache_stats(std::optional<std::filesystem::path> sccache_path_override, std::optional<std::filesystem::path> cache_root_override)
    {
        const std::optional<std::filesystem::path> exe = sccache_path_override.has_value() ? sccache_path_override : resolve_sccache_executable();
        if (!exe)
        {
            return CacheStats{}; // no sccache resolvable at all -- nulls, never an error
        }
        std::error_code exists_ec;
        if (!std::filesystem::exists(*exe, exists_ec) || exists_ec)
        {
            // Covers both a real "sccache disappeared since it was
            // resolved" race and this function's own test override
            // pointing at a path that was never real to begin with (the
            // documented way that test simulates "absent sccache").
            return CacheStats{};
        }

        // sccache_environment() guarantees all three vars (SERVER_PORT,
        // DIR, and CACHE_SIZE) so a
        // cache_stats() call that happens to be the FIRST thing to spawn
        // the port-4227 server never leaves it running with sccache's own
        // 10 GiB default instead of Kaarne's 20G cap.
        const std::filesystem::path resolved_cache_root = cache_root_override.has_value() ? *cache_root_override : cache_root();
        const SccacheEnvironment sccache_env = sccache_environment(resolved_cache_root);

        // This poll (the
        // dashboard's own cache card, every ~60s) can be the
        // FIRST thing to spawn the shared port-4227 server -- with an
        // env that never carries SCCACHE_BASEDIRS at all, since a
        // --show-stats query has never needed them. That server would then
        // stay up, wrong ("Base directories (none)"), for its whole
        // lifetime. Self-healing here,
        // BEFORE the query below, means the stats this very call returns
        // already reflect a correctly-configured server. Best-effort and
        // non-fatal (void-discarded) like every other sccache call in this
        // function -- an absent/misresolved `exe` (this function's own
        // test override included) short-circuits inside
        // ensure_kaarne_sccache_server itself before spawning anything, and
        // so does a STOCK `exe` (the hard guard) -- so a test gate never
        // stops the real shared server.
        (void)ensure_kaarne_sccache_server(*exe, sccache_env.server_port, resolved_cache_root, kaarne_sccache_basedir_globs());

        Platform::CommandSpec command = legacy_quoted_command(utf8_string(*exe), {"--show-stats", "--stats-format=json"});
        std::vector<std::pair<std::string, std::string>> env_overrides{
            {"SCCACHE_SERVER_PORT", sccache_env.server_port},
            {"SCCACHE_DIR", utf8_string(sccache_env.dir)},
            {"SCCACHE_CACHE_SIZE", sccache_env.cache_size},
        };
        if (sccache_env.used_s3_backend)
        {
            // Same "first caller to spawn the shared
            // port-4227 server wins the whole triple for its lifetime"
            // concern already documented for
            // SERVER_PORT/DIR/CACHE_SIZE — cache_stats() (the board's own
            // periodic poll) is a plausible first caller, so it must carry
            // the s3 fields too, not just the local triple.
            env_overrides.emplace_back("SCCACHE_BUCKET", *sccache_env.s3_bucket);
            env_overrides.emplace_back("SCCACHE_ENDPOINT", *sccache_env.s3_endpoint);
            if (sccache_env.s3_region)
            {
                env_overrides.emplace_back("SCCACHE_REGION", *sccache_env.s3_region);
            }
            env_overrides.emplace_back("SCCACHE_S3_KEY_PREFIX", *sccache_env.s3_key_prefix);
            env_overrides.emplace_back("SCCACHE_S3_USE_SSL", *sccache_env.s3_use_ssl ? "true" : "false");
        }

        // cwd = the resolved executable's own directory -- guaranteed to
        // exist (just confirmed above), unlike cache_root()/cache_dir
        // which may not have been created yet on a machine that never
        // ran provision_worktree. --show-stats reads no file relative to
        // cwd, so any real directory works.
        command.cwd = exe->parent_path();
        command.env_overrides = std::move(env_overrides);
        auto process = AgentProcess::spawn(command, "cache_stats");
        if (!process)
        {
            return CacheStats{};
        }
        // 15s, not run_git's 30s default -- sccache may need to spawn its
        // own background server on the very first call (the
        // "cached in the server for 60s" rule means that first-ever
        // cold spawn happens at most once a minute, not per request).
        // Whichever call spawns it, sccache_environment() above guarantees
        // the 20G cap goes in with it -- no more silently inheriting
        // sccache's own 10 GiB default just because cache_stats() happened
        // to be first.
        auto exit_code = (*process)->wait(15000);
        if (!exit_code)
        {
            (*process)->kill();
            (void)(*process)->wait(5000);
            return CacheStats{};
        }
        if (*exit_code != 0)
        {
            return CacheStats{};
        }
        return parse_sccache_stats_json((*process)->read_output());
    }

    // See this function's own Worktree.hpp
    // doc comment. Reads only the top-level "version" string
    // `--show-stats --stats-format=json` reports (server.rs's
    // `ServerInfo`, Serialize'd whole) -- the fork's own patch (this
    // task) appends "+kaarne" to that string; a stock build never does,
    // regardless of numeric version, so no exact-version knowledge of
    // either binary is needed here.
    SccacheServerIdentity parse_sccache_server_identity(const std::string& json_text)
    {
        nlohmann::json root = nlohmann::json::parse(json_text, /*cb=*/nullptr, /*allow_exceptions=*/false);
        if (root.is_discarded() || !root.is_object())
        {
            return SccacheServerIdentity::Unreachable; // malformed/empty input -- honest "don't know"
        }
        auto version_it = root.find("version");
        if (version_it == root.end() || !version_it->is_string())
        {
            return SccacheServerIdentity::Unreachable; // not the shape this function knows how to read
        }
        const std::string version = version_it->get<std::string>();
        return version.find("+kaarne") != std::string::npos ? SccacheServerIdentity::Fork : SccacheServerIdentity::NotFork;
    }

    // See this function's own Worktree.hpp
    // doc comment. Reads the top-level "basedirs" array from the SAME
    // response shape parse_sccache_server_identity reads "version" from
    // (server.rs's `ServerInfo`, Serialize'd whole).
    std::optional<std::vector<std::string>> parse_sccache_server_basedirs(const std::string& json_text)
    {
        nlohmann::json root = nlohmann::json::parse(json_text, /*cb=*/nullptr, /*allow_exceptions=*/false);
        if (root.is_discarded() || !root.is_object())
        {
            return std::nullopt;
        }
        auto basedirs_it = root.find("basedirs");
        if (basedirs_it == root.end() || !basedirs_it->is_array())
        {
            return std::nullopt;
        }
        std::vector<std::string> result;
        result.reserve(basedirs_it->size());
        for (const auto& entry : *basedirs_it)
        {
            if (!entry.is_string())
            {
                return std::nullopt; // unexpected shape -- honest don't-know, never a partial/best-effort list
            }
            result.push_back(entry.get<std::string>());
        }
        return result;
    }

    // sccache's own Config normalizes every basedir to
    // lowercase, forward-slash, single-trailing-slash text before it ever
    // compares or reports one (src/util.rs normalize_win_path / Config::
    // from_env_and_file_configs); this mirrors just enough of that so a
    // server-reported basedir and a Kaarne-formatted expected root compare
    // equal regardless of which one already carries the trailing slash.
    std::string normalize_for_basedir_compare(std::string s)
    {
        for (char& c : s)
        {
            if (c == '\\')
            {
                c = '/';
            }
            else
            {
                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            }
        }
        if (s.empty() || s.back() != '/')
        {
            s += '/';
        }
        return s;
    }

    // Set-equality (order-independent -- sccache reports basedirs in
    // env-parse order, which is Kaarne's own ';'-join order today, but
    // nothing about this check should depend on that staying true) between
    // `actual` (parse_sccache_server_basedirs' own output) and
    // `expected_roots` (formatted with generic_separators, same as every
    // other basedir this file ever emits).
    bool sccache_server_basedirs_match_expected(
        const std::vector<std::string>& actual, const std::vector<std::filesystem::path>& expected_roots)
    {
        std::vector<std::string> normalized_actual;
        normalized_actual.reserve(actual.size());
        for (const auto& s : actual)
        {
            normalized_actual.push_back(normalize_for_basedir_compare(s));
        }
        std::sort(normalized_actual.begin(), normalized_actual.end());

        std::vector<std::string> normalized_expected;
        normalized_expected.reserve(expected_roots.size());
        for (const auto& root : expected_roots)
        {
            normalized_expected.push_back(normalize_for_basedir_compare(generic_separators(root)));
        }
        std::sort(normalized_expected.begin(), normalized_expected.end());

        return normalized_actual == normalized_expected;
    }

    SccacheServerCheckResult ensure_kaarne_sccache_server(
        const std::filesystem::path& exe, const std::string& port, const std::filesystem::path& cache_root_dir,
        const std::vector<std::filesystem::path>& basedir_roots)
    {
        SccacheServerCheckResult result;
        std::error_code exists_ec;
        if (!std::filesystem::exists(exe, exists_ec) || exists_ec)
        {
            return result; // Unreachable default -- same "absent binary is not an error" rule cache_stats() follows
        }

        // HARD GUARD -- see this
        // function's own header comment. Same identity comparison
        // provision_worktree already makes before calling here; checked
        // HERE too because cache_stats() never did, and this function
        // holds the only --stop-server call in Kaarne's C++.
        if (std::filesystem::absolute(exe).lexically_normal() !=
            std::filesystem::absolute(kaarne_sccache_fork_path(cache_root_dir)).lexically_normal())
        {
            result.refused_not_fork = true;
            return result;
        }

        // Same triple cache_stats()/the generated launchers already spawn
        // with, EXCEPT the port -- overridden to the caller's `port`
        // (never assumed to be Kaarne's own resolved sccache server port,
        // RootsConfig::resolve_sccache_server_port()) so this is safe to
        // point at an isolated test port without ever touching 4227 or
        // 4226. `basedir_roots` flows through here too so
        // `sccache_env.basedirs` -- used below, ONLY for the --start-server
        // call -- is already correctly formatted/joined.
        SccacheEnvironment sccache_env = sccache_environment(cache_root_dir, basedir_roots);
        sccache_env.server_port = port;

        Platform::CommandSpec show_stats_command = legacy_quoted_command(utf8_string(exe), {"--show-stats", "--stats-format=json"});
        // The CHECK call deliberately never carries SCCACHE_BASEDIRS -- a
        // --show-stats query never spawns a server on its own (sccache's
        // own client-side fallback answers locally when none is listening,
        // reporting the CALLING process's own version/basedirs, not a real
        // server's), so this can't itself mis-spawn one with the wrong env,
        // and its result reflects whatever server is ACTUALLY there.
        const std::vector<std::pair<std::string, std::string>> base_env_overrides{
            {"SCCACHE_SERVER_PORT", sccache_env.server_port},
            {"SCCACHE_DIR", utf8_string(sccache_env.dir)},
            {"SCCACHE_CACHE_SIZE", sccache_env.cache_size},
        };

        show_stats_command.cwd = exe.parent_path();
        show_stats_command.env_overrides = base_env_overrides;
        auto process = AgentProcess::spawn(show_stats_command, "ensure_kaarne_sccache_server_check");
        if (!process)
        {
            return result; // Unreachable -- spawn itself failed
        }
        auto exit_code = (*process)->wait(15000);
        if (!exit_code)
        {
            (*process)->kill();
            (void)(*process)->wait(5000);
            return result; // Unreachable -- timed out
        }
        if (*exit_code != 0)
        {
            return result; // Unreachable -- a server responded but the request itself failed (e.g. an incompatible wire protocol)
        }

        const std::string check_output = (*process)->read_output();
        result.identity = parse_sccache_server_identity(check_output);

        if (result.identity == SccacheServerIdentity::Fork)
        {
            const auto actual_basedirs = parse_sccache_server_basedirs(check_output);
            result.basedirs_ok = actual_basedirs.has_value() && sccache_server_basedirs_match_expected(*actual_basedirs, basedir_roots);
            if (result.basedirs_ok)
            {
                return result; // Fork, basedirs already correct -- nothing to do
            }
        }
        // Falls through for: NotFork, Unreachable (nothing answered at all
        // -- e.g. a port that's never been used, the "server absent" case),
        // or Fork with wrong/missing
        // basedirs.

        if (result.identity != SccacheServerIdentity::Unreachable)
        {
            std::cerr << "[kaarne] ensure_kaarne_sccache_server: sccache server on port " << port
                      << (result.identity == SccacheServerIdentity::NotFork
                              ? " is not Kaarne's own d1trimfile-patched fork"
                              : " has the wrong (or no) Base directories")
                      << " -- stopping it" << std::endl;
            Platform::CommandSpec stop_command = legacy_quoted_command(utf8_string(exe), {"--stop-server"});
            stop_command.cwd = exe.parent_path();
            stop_command.env_overrides = base_env_overrides;
            if (auto stop_process = AgentProcess::spawn(stop_command, "ensure_kaarne_sccache_server_stop"))
            {
                // Best-effort -- whether --stop-server itself exits 0 or
                // not, the --start-server call right below either finds
                // the port free (spawns cleanly) or still occupied (fails
                // safely, logged, never thrown -- see below).
                (void)(*stop_process)->wait(15000);
            }
            result.stopped = true;
        }

        // start a fresh server with the FULL correct env --
        // SCCACHE_BASEDIRS included this time -- so THIS call
        // deterministically defines the shared server's env for its whole
        // lifetime, instead of leaving it to whichever client happens to
        // spawn one next (that "next
        // client" can be cache_stats() itself, whose own env
        // never carries basedirs).
        // `--start-server` blocks until the child reports
        // listening or fails, so this stays a bounded, synchronous call
        // like every other spawn in this function.
        std::vector<std::pair<std::string, std::string>> start_env_overrides = base_env_overrides;
        if (sccache_env.basedirs)
        {
            start_env_overrides.emplace_back("SCCACHE_BASEDIRS", *sccache_env.basedirs);
        }
        Platform::CommandSpec start_command = legacy_quoted_command(utf8_string(exe), {"--start-server"});
        start_command.cwd = exe.parent_path();
        start_command.env_overrides = std::move(start_env_overrides);
        if (auto start_process = AgentProcess::spawn(start_command, "ensure_kaarne_sccache_server_start"))
        {
            auto start_exit_code = (*start_process)->wait(15000);
            if (!start_exit_code)
            {
                (*start_process)->kill();
                (void)(*start_process)->wait(5000);
                // Timed out -- best-effort, same as every other degrade in
                // this function: result.started stays false, never thrown.
            }
            else if (*start_exit_code == 0)
            {
                result.started = true;
            }
            // A non-zero exit (e.g. AddrInUse if --stop-server above
            // didn't actually free the port in time) is logged by
            // sccache's own stderr, not re-logged here -- best-effort, the
            // next real client call still falls back to spawning
            // SOMETHING, same "never fail the caller" rule this whole
            // function has always followed.
        }
        return result;
    }

    std::string resolve_worktree_name(const std::string& explicit_name, const std::string& work_item_slug)
    {
        const std::string base = !explicit_name.empty() ? explicit_name : (!work_item_slug.empty() ? work_item_slug : generate_session_slug());
        std::string sanitized = sanitize_identifier(base);
        return sanitized.empty() ? generate_session_slug() : sanitized;
    }

    std::string worktree_branch_name(const std::string& name)
    {
        return std::string(Brand::kActiveBranchPrefix) + name;
    }

    bool is_kaarne_branch(std::string_view branch)
    {
        return !Brand::branch_name_after_prefix(branch).empty();
    }

    std::string unmanaged_branch_reason(std::string_view branch)
    {
        return "branch " + std::string(branch) + " is not a Kaarne branch -- never reaped, left for manual review";
    }

    std::expected<std::vector<KaarneBranch>, Error> list_kaarne_branches(const std::filesystem::path& repo_root)
    {
        const std::string heads = "refs/heads/";
        std::string new_namespace = heads + std::string(Brand::kBranchPrefix);
        new_namespace.pop_back(); // for-each-ref matches a whole path component: "refs/heads/kaarne" is everything under it
        auto out = run_git(repo_root, {"for-each-ref", "--format=%(objectname) %(refname)", new_namespace});
        if (!out)
        {
            return std::unexpected(out.error());
        }
        if (out->first != 0)
        {
            return std::unexpected(Error{.code = 0, .message = "list_kaarne_branches: git for-each-ref exited " + std::to_string(out->first)});
        }
        std::vector<KaarneBranch> branches;
        std::istringstream lines(out->second);
        std::string line;
        while (std::getline(lines, line))
        {
            if (!line.empty() && line.back() == '\r')
            {
                line.pop_back();
            }
            const auto space = line.find(' ');
            if (space == std::string::npos || line.compare(space + 1, heads.size(), heads) != 0)
            {
                continue; // a warning on the shared stream, not a ref
            }
            std::string name = line.substr(space + 1 + heads.size());
            if (is_kaarne_branch(name))
            {
                branches.push_back(KaarneBranch{.name = std::move(name), .sha = line.substr(0, space)});
            }
        }
        return branches;
    }

    std::filesystem::path central_worktrees_root()
    {
        // env > config.json > default, via
        // RootsConfig.hpp's one shared resolver -- see this function's own
        // header comment (Worktree.hpp) and RootsConfig.hpp's top-of-file
        // comment for why a bare getenv() here was a bug.
        return resolve_root_with_source(RootKind::Worktrees).value;
    }

    std::filesystem::path build_root()
    {
        return resolve_root_with_source(RootKind::Build).value;
    }

    std::filesystem::path cache_root()
    {
        return resolve_root_with_source(RootKind::Cache).value;
    }

    std::filesystem::path shared_cargo_target_dir(const std::filesystem::path& repo_root)
    {
        return build_root() / (std::string("cargo-target-") + repo_worktree_subdir_name(repo_root));
    }

    std::filesystem::path central_quick_chat_root()
    {
        if (auto override_root = brand_env("QUICK_CHAT_ROOT"); override_root && !override_root->empty())
        {
            return std::filesystem::path(*override_root);
        }
#ifdef _WIN32
        auto home = getenv_string("USERPROFILE");
#else
        auto home = getenv_string("HOME");
#endif
        const std::filesystem::path base = (home && !home->empty()) ? std::filesystem::path(*home) : std::filesystem::current_path();
        return kaarne::brand_dir_under(base) / "quick-chat";
    }

    std::expected<std::filesystem::path, Error> ensure_quick_chat_scratch_dir(
        const std::string& repo_root, const std::string& daemon_url, const std::string& daemon_token, const std::string& workspace,
        std::vector<std::string>* notices)
    {
        // Same entropy tier as generate_session_slug's own doc comment
        // (opaque directory name, not an auth credential) — reused as-is
        // rather than duplicated, since a quick-chat scratch dir and a
        // worktree's own auto-generated name have identical requirements.
        const std::filesystem::path dir = central_quick_chat_root() / generate_session_slug();

        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        if (ec)
        {
            return std::unexpected(
                Error{.code = 0, .message = "ensure_quick_chat_scratch_dir: could not create " + utf8_string(dir) + ": " + ec.message()});
        }

        // resolve_kaarne_command() — the currently running
        // kaarne.exe's own absolute path, same as provisioning_manifest()'s
        // .mcp.json entry now uses, rather than trusting "kaarne" to be on
        // PATH (kaarne-index --init's own --command default still assumes
        // that for the interactive/installed case, but a quick-chat
        // scratch dir is provisioned silently, with no chance for a human
        // to notice `kaarne setup`'s "kaarne on PATH: no").
        if (auto written = write_mcp_json_stdio((dir / ".mcp.json").string(), dir.string(), resolve_kaarne_command(), repo_root); !written)
        {
            return std::unexpected(Error{.code = 0, .message = "ensure_quick_chat_scratch_dir: " + written.error()});
        }
        // Unlike a worktree, this directory cannot imply a workspace from
        // its cwd. The dashboard's selected launch workspace is the scope.
        if (write_claude_settings_hooks(utf8_string(dir / ".claude" / "settings.json"), workspace, "") != 0)
        {
            return std::unexpected(Error{.code = 0, .message = "ensure_quick_chat_scratch_dir: could not write Claude hooks"});
        }
        {
            std::ofstream claude(dir / "CLAUDE.md", std::ios::binary | std::ios::trunc);
            if (!claude || !(claude << "# Kaarne quick chat\n\n"
                    << "This is a disposable chat directory, not a repository. SessionStart digest and per-prompt recall "
                       "come from Kaarne hooks. Their scope is the dashboard-selected launch workspace ("
                    << workspace << "), never this directory's cwd.\n"))
                return std::unexpected(Error{.code = 0, .message = "ensure_quick_chat_scratch_dir: could not write CLAUDE.md"});
        }
        std::filesystem::create_directories(dir / ".codex", ec);
        if (ec)
        {
            return std::unexpected(Error{.code = 0, .message = "ensure_quick_chat_scratch_dir: " + ec.message()});
        }
        if (auto written = write_codex_config_stdio(
                utf8_string(dir / ".codex" / "config.toml"), utf8_string(dir), resolve_kaarne_command(), repo_root);
            !written)
        {
            return std::unexpected(Error{.code = 0, .message = "ensure_quick_chat_scratch_dir: " + written.error()});
        }
        // The Codex guard rules ride with the Codex project config: a Codex session in this scratch dir has the same
        // git guard a provisioned worktree has. Information, never a failure (see Worktree.hpp, `notices`).
        {
            std::vector<std::filesystem::path> dev_roots;
            if (!repo_root.empty())
                dev_roots.emplace_back(repo_root);
            const auto rules = provision_codex_rules(dir, dev_roots);
            if (notices)
                notices->push_back(describe_codex_rules(rules));
        }
        // A quick-chat directory has no checkout to supply project guidance.
        // Give Codex managed Kaarne tool instructions without writing into
        // the caller's repository.
        {
            std::ofstream agents(dir / "AGENTS.md", std::ios::binary | std::ios::trunc);
            if (!agents || !(agents << agentsmd_section_text()))
                return std::unexpected(Error{.code = 0, .message = "ensure_quick_chat_scratch_dir: could not write AGENTS.md"});
        }
        // The ONLY channel the daemon coordinates
        // go through; see write_daemon_sidecar's own doc comment for why
        // they never touch .mcp.json's own content. A no-op when both are
        // "" (the pre-existing default).
        if (auto sidecar = write_daemon_sidecar(dir.string(), daemon_url, daemon_token); !sidecar)
        {
            return std::unexpected(Error{.code = 0, .message = "ensure_quick_chat_scratch_dir: " + sidecar.error()});
        }

        return dir;
    }

    std::expected<WorktreeInfo, Error> create_worktree(const WorktreeRequest& request)
    {
        std::error_code ec;
        if (!std::filesystem::exists(request.repo_root, ec) || ec)
        {
            return std::unexpected(Error{.code = 0, .message = "create_worktree: repo_root does not exist: " + utf8_string(request.repo_root)});
        }

        const std::string name = resolve_worktree_name(request.explicit_name, request.work_item_slug);
        const std::string branch = worktree_branch_name(name);

        // utf8_string, not path::string() — GitDiscovery.cpp's own doc
        // comment notes path::string() can
        // silently mangle OR THROW on a directory name outside the
        // system ANSI codepage (an exotic Unicode repo directory name is
        // caller-controlled content this function doesn't get to assume
        // away). repo_worktree_subdir_name is this exact
        // derivation, factored out so reap_worktrees can recompute the
        // same slot without drifting from it.
        std::string repo_dir_name = repo_worktree_subdir_name(request.repo_root);

        // MAX_PATH sensitivity -- both on-disk components
        // of the destination this function is about to hand to `git
        // worktree add` are shortened, but ONLY when the combined length
        // against the REAL central_worktrees_root() in effect right now
        // would actually risk the git-for-windows ceiling
        // shorten_dir_component's own comment documents (kWorktreeDestSafeLen
        // below that ceiling, with margin) -- see that comment for why
        // this is computed HERE, locally, rather than folded into
        // repo_worktree_subdir_name itself. `branch` just above
        // deliberately keeps the FULL, un-shortened `name` regardless: a
        // git ref lives under repo_root's own (short, in practice)
        // .git/refs/heads/, never under the potentially-long
        // central_worktrees_root(), so it was never part of this problem
        // and shortening it would only make branch names needlessly less
        // readable.
        // The shortening dance just below can only shrink create_worktree's
        // own two LOCALLY-GENERATED components (repo_dir_name/worktree_dir_
        // name) down to kMinShortenedComponentLen each; it has NO lever at
        // all over central_worktrees_root() itself, which is entirely
        // caller-supplied (KAARNE_WORKTREES_ROOT directly, or indirectly via
        // KAARNE_BUILD_ROOT/TMPDIR/TEMP feeding the generated kaarne-build.
        // bat/.sh's own KAARNE_TEST_ROOT fallback, or config.json). If the
        // root alone is already so long that even fully shortening BOTH
        // components down to that floor still can't fit the destination
        // under kWorktreeDestSafeLen, the shortening block below would
        // silently do its best anyway and then hand `git worktree add` a
        // destination doomed to hit git-for-windows' own ~210-220 char
        // internal buffer ceiling -- surfacing only as git's own opaque
        // "fatal: '$GIT_DIR' too big" / "Filename too long" text (captured
        // in Error::message by run_git_ok, but still an
        // opaque git-internal string, not an actionable one -- and only
        // AFTER create_directories/`git worktree add` already ran a real
        // subprocess). Failing fast HERE instead -- before either of those
        // ever executes -- extends the "diagnostic Error::message,
        // not a bare has_value()==false" goal to the one component that fix
        // could never cap: the caller-supplied root itself.
        {
            const RootResolution worktrees_root = resolve_root_with_source(RootKind::Worktrees);
            const std::size_t root_len = utf8_string(worktrees_root.value).size();
            // The smallest a destination under this root could EVER be
            // shortened to: root + 2 path separators + both components at
            // shorten_dir_component's own floor (kMinShortenedComponentLen
            // each -- see that function's doc comment for why a component
            // is never shortened past it).
            const std::size_t best_case_len = root_len + 2 + 2 * kMinShortenedComponentLen;
            if (best_case_len > kWorktreeDestSafeLen)
            {
                const std::size_t max_safe_root_len = kWorktreeDestSafeLen - (2 + 2 * kMinShortenedComponentLen);
                return std::unexpected(Error{.code = 0,
                    .message = "create_worktree: the resolved worktrees root (" + root_source_label(worktrees_root.source) + " " +
                        brand_env_set_name(root_env_var_name(RootKind::Worktrees)) + ") is " + std::to_string(root_len) +
                        " characters long: " + utf8_string(worktrees_root.value) +
                        " -- even after fully shortening this worktree's own repo-dir/name components, a destination "
                        "under it would still risk git-for-windows' internal path-length ceiling (empirically "
                        "~210-220 characters) before `git worktree add` is ever invoked. Point " +
                        brand_env_set_name(root_env_var_name(RootKind::Worktrees)) +
                        " (or whichever of KAARNE_BUILD_ROOT/TMPDIR/TEMP it derives from) at a shorter scratch root -- "
                        "keep it at or under " + std::to_string(max_safe_root_len) +
                        " characters (the documented practice of keeping scratch roots under ~40 characters leaves "
                        "generous headroom)."});
            }
        }

        std::string worktree_dir_name = name;
        {
            const std::size_t root_len = utf8_string(central_worktrees_root()).size();
            const std::size_t natural_len = root_len + 1 + repo_dir_name.size() + 1 + worktree_dir_name.size();
            if (natural_len > kWorktreeDestSafeLen)
            {
                const std::size_t reserved = root_len + 2; // root + the two path separators
                const std::size_t available = kWorktreeDestSafeLen > reserved ? kWorktreeDestSafeLen - reserved : 0;
                const std::size_t per_component_cap = std::max(available / 2, kMinShortenedComponentLen);
                repo_dir_name = shorten_dir_component(repo_dir_name, per_component_cap);
                worktree_dir_name = shorten_dir_component(worktree_dir_name, per_component_cap);
            }
        }
        const std::filesystem::path worktree_path = central_worktrees_root() / repo_dir_name / worktree_dir_name;

        std::filesystem::create_directories(worktree_path.parent_path(), ec);
        // Not fatal if this fails/no-ops — `git worktree add` below will
        // surface a real, specific error if the destination truly can't
        // be created, rather than this function guessing at one.

        // Deliberately "HEAD" when request.ref is empty, resolved by GIT
        // ITSELF against repo_root's own current checkout — never a
        // literal "master"/"main". Hardcoding it would be a bug: a
        // worktree requested from any
        // other branch or a bare commit must land on THAT ref, not
        // silently on whatever the hardcoded default branch happened to
        // be.
        const std::string ref_arg = request.ref.empty() ? "HEAD" : request.ref;

        // utf8_string, not path::string() — the path argument crosses
        // into AgentProcess::spawn's command_line, which ProcessSupervisor.cpp
        // itself documents as UTF-8 (MultiByteToWideChar(CP_UTF8, ...)),
        // not the ANSI codepage path::string() uses on Windows. A
        // central_worktrees_root() built from a non-ASCII HOME/
        // USERPROFILE would otherwise mismatch and confuse `git` about
        // where to actually create the worktree.
        //
        // Resolved OFF request.repo_root, the only place a
        // committed `.kaarne/build.json` can live before this worktree
        // exists (BuildProfileDetector.cpp's override overlay). Empty
        // `sparse` (every repo that never opts in) takes the exact prior
        // single `git worktree add` call below, byte-identical. A
        // non-empty `sparse` switches to the no-checkout + sparse-checkout
        // set + checkout sequence — see
        // below for why a plain `git worktree add --no-checkout`
        // followed by `sparse-checkout set --cone` still leaves the
        // working tree empty (--no-checkout skips
        // populating it entirely, and `sparse-checkout set` alone does
        // not perform the write-out itself) and needs the explicit final
        // `checkout` to actually materialize the cone's files.
        const kaarne::Build::BuildProfile profile = kaarne::Build::resolve_build_profile(request.repo_root);

        if (profile.sparse.empty())
        {
            auto result = run_git_ok(
                request.repo_root, {"worktree", "add", "-b", branch, utf8_string(worktree_path), ref_arg}, "git worktree add");
            if (!result)
            {
                return std::unexpected(result.error());
            }
        }
        else
        {
            // The ONE shared-config write permitted: `extensions.worktreeConfig=true` on the MAIN
            // repo (never a worktree's own config), once, only here,
            // only because this profile actually asked for sparse.
            // Checked via `config --get` FIRST (an unset key is exit
            // != 0, an EXPECTED outcome here, not routed through
            // run_git_ok) so a repo that already has it set — a prior
            // sparse worktree of this same repo, or an operator who set
            // it by hand — never gets a redundant write or a redundant
            // log line; `git config extensions.worktreeConfig true`
            // itself is idempotent regardless, but gating on the read
            // first is what keeps this a genuinely ONE-TIME, logged
            // event rather than a silent write on every single
            // sparse-profile worktree creation.
            auto existing = run_git(request.repo_root, {"config", "--get", "extensions.worktreeConfig"});
            if (!existing)
            {
                return std::unexpected(existing.error());
            }
            std::string existing_value = existing->second;
            while (!existing_value.empty() && (existing_value.back() == '\n' || existing_value.back() == '\r'))
            {
                existing_value.pop_back();
            }
            if (existing->first != 0 || existing_value != "true")
            {
                auto enabled = run_git_ok(
                    request.repo_root, {"config", "extensions.worktreeConfig", "true"}, "git config extensions.worktreeConfig true");
                if (!enabled)
                {
                    return std::unexpected(enabled.error());
                }
                std::cerr << "[kaarne] sparse profile: enabled extensions.worktreeconfig on " << utf8_string(request.repo_root)
                          << std::endl;
            }

            auto added = run_git_ok(
                request.repo_root, {"worktree", "add", "--no-checkout", "-b", branch, utf8_string(worktree_path), ref_arg},
                "git worktree add --no-checkout");
            if (!added)
            {
                return std::unexpected(added.error());
            }

            std::vector<std::string> sparse_args{"sparse-checkout", "set", "--cone"};
            sparse_args.insert(sparse_args.end(), profile.sparse.begin(), profile.sparse.end());
            auto sparse_set = run_git_ok(worktree_path, sparse_args, "git sparse-checkout set --cone");
            if (!sparse_set)
            {
                return std::unexpected(sparse_set.error());
            }

            // `checkout HEAD`, never the literal `ref_arg`: HEAD inside
            // the freshly created worktree is already the symbolic ref
            // to `branch` (which the `--no-checkout` add above pointed
            // at ref_arg's own resolved commit) — checking out HEAD
            // materializes the cone's files while staying attached to
            // `branch`. Checking out `ref_arg` directly would be wrong
            // whenever it's a raw commit sha (an explicit-commit
            // request.ref): git treats a bare commit-ish as a detach
            // request regardless of whether it equals the current
            // branch tip, which would silently leave this worktree
            // detached.
            auto checked_out = run_git_ok(worktree_path, {"checkout", "HEAD"}, "git checkout HEAD (sparse)");
            if (!checked_out)
            {
                return std::unexpected(checked_out.error());
            }
        }

        // Lifecycle: capture the exact commit
        // `branch` was just pointed at, straight from the freshly created
        // worktree's own HEAD — not by re-resolving `ref_arg` a second
        // time against repo_root (which could in principle answer
        // differently if `ref_arg` names a moving branch and something
        // else advanced it in the narrow window between the two calls).
        // Best-effort: a failure here leaves base_commit empty rather
        // than failing worktree creation outright — is_worktree_clean
        // treats an empty base_commit as "unknown, never clean," which is
        // the safe direction for a lifecycle check to fail in.
        std::string base_commit;
        if (auto head = run_git(worktree_path, {"rev-parse", "HEAD"}); head && head->first == 0)
        {
            base_commit = head->second;
            while (!base_commit.empty() && (base_commit.back() == '\n' || base_commit.back() == '\r'))
            {
                base_commit.pop_back();
            }
        }

        return WorktreeInfo{.path = worktree_path, .branch = branch, .base_commit = base_commit};
    }

    std::optional<std::string> worktree_folder_in_use(const std::filesystem::path& worktree_path)
    {
        // Platform::directory_held_open is false when free, missing or not
        // tellable (and always on POSIX); a hold must be seen on every try.
        constexpr int kTries = 5;
        for (int attempt = 0; attempt < kTries; ++attempt)
        {
            if (!Platform::directory_held_open(worktree_path))
            {
                return std::nullopt;
            }
            if (attempt + 1 < kTries)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
        }
        return "folder still exists: in use? " + utf8_string(worktree_path)
            + " is held open by another process (e.g. as its current directory) -- nothing removed";
    }

    namespace
    {
        // true when `path` is still on disk (not following a link), after
        // up to ~1 s for a delete-pending folder (a closing handle) to disappear.
        [[nodiscard]] bool folder_still_exists(const std::filesystem::path& path)
        {
            for (int attempt = 0; attempt < 10; ++attempt)
            {
                std::error_code ec;
                const auto status = std::filesystem::symlink_status(path, ec);
                if (ec || !std::filesystem::exists(status))
                {
                    return false;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
            return true;
        }
    } // namespace

    std::expected<void, Error> remove_worktree(const std::filesystem::path& repo_root, const std::filesystem::path& worktree_path)
    {
        // A folder another
        // process holds is refused before anything below touches it.
        if (auto in_use = worktree_folder_in_use(worktree_path))
        {
            kaarne::append_server_log_line("worktree-remove failed path=" + utf8_string(worktree_path) + " reason=" + *in_use);
            return std::unexpected(Error{.code = 1, .message = *in_use});
        }

        // See this function's own header
        // comment: unlink a build/ junction FIRST, as a plain
        // reparse-point removal (never remove_all, never following it),
        // before `git worktree remove` ever runs. A caller that already
        // reaped build/ itself finds nothing here to unlink.
        {
            const std::filesystem::path build_link = worktree_path / "build";
            if (is_reparse_point(build_link))
            {
                std::error_code remove_ec;
                std::filesystem::remove(build_link, remove_ec); // best-effort -- git's own symlink-safe delete is the backstop
            }
        }

        // A listing shared for this tick
        // no longer describes the repo once a worktree goes.
        ScopedWorktreeListShare::forget(repo_root);
        auto result = run_git(repo_root, {"worktree", "remove", utf8_string(worktree_path), "--force"});
        if (!result)
        {
            return std::unexpected(result.error());
        }
        const auto& [exit_code, output] = *result;
        // Whichever way git ended, a folder still on disk
        // is a failed removal -- git empties what it can, fails on the folder
        // and still drops the admin dir, so "unregistered" alone says nothing.
        const auto left_folder = [&]() -> std::unexpected<Error> {
            std::string reason = "folder still exists: in use? " + utf8_string(worktree_path) + " is still on disk after git worktree remove";
            if (exit_code != 0 && !output.empty())
            {
                reason += " (git: " + output + ")";
            }
            kaarne::append_server_log_line("worktree-remove failed path=" + utf8_string(worktree_path) + " reason=" + reason);
            return std::unexpected(Error{.code = exit_code != 0 ? exit_code : 1, .message = reason});
        };
        if (exit_code == 0)
        {
            if (folder_still_exists(worktree_path))
            {
                return left_folder();
            }
            return {};
        }

        // Fallback: the directory may already be gone for some other
        // reason (manual deletion, a prior partial cleanup) — `git
        // worktree prune` reconciles git's own administrative state
        // either way. Only a worktree STILL listed afterward, or a folder
        // still on disk, is a real failure; a prune that quietly
        // fixes things up is success.
        (void)run_git(repo_root, {"worktree", "prune"});
        auto still_registered = is_worktree_registered(repo_root, worktree_path);
        if (!still_registered)
        {
            return std::unexpected(still_registered.error());
        }
        if (*still_registered)
        {
            return std::unexpected(Error{.code = exit_code, .message = "git worktree remove failed: " + output});
        }
        if (folder_still_exists(worktree_path))
        {
            return left_folder();
        }
        return {};
    }

    namespace
    {
        // Combines two
        // hashes the same way boost::hash_combine does (the widely reused
        // public-domain formula): folds every `(origin, value)` line git
        // prints for a repeated key (e.g. a multi-valued `include.path`)
        // into that key's ONE combined hash, order-sensitive on purpose
        // (git itself prints multi-valued keys in a stable, deterministic
        // order for a given config file set).
        [[nodiscard]] std::size_t git_config_combine_hash(std::size_t seed, std::size_t value)
        {
            return seed ^ (value + 0x9e3779b97f4a7c15ULL + (seed << 6) + (seed >> 2));
        }

        // Splits one `git config --list --show-origin` line into (origin,
        // key, value). `--show-origin` always separates the origin prefix
        // (e.g. "file:C:/Projects/app/.git/config") from "key=value" with a
        // single TAB; the key itself never contains '=' (git's own
        // config-key grammar forbids it), so the FIRST '=' in the
        // remainder is always the key/value separator. std::nullopt for a
        // line that doesn't match this shape at all (should not happen
        // for real `git config` output, but this parser never assumes its
        // input is well-formed).
        [[nodiscard]] std::optional<std::array<std::string, 3>> parse_git_config_show_origin_line(const std::string& line)
        {
            const auto tab = line.find('\t');
            if (tab == std::string::npos)
            {
                return std::nullopt;
            }
            const std::string origin = line.substr(0, tab);
            const std::string rest = line.substr(tab + 1);
            const auto eq = rest.find('=');
            if (eq == std::string::npos)
            {
                return std::nullopt;
            }
            return std::array<std::string, 3>{origin, rest.substr(0, eq), rest.substr(eq + 1)};
        }

        // The in-process baseline store record_git_config_baseline (below)
        // writes and check_git_config_drift (below) reads/updates — see
        // both functions' own Worktree.hpp comments for why this is
        // deliberately NOT Storage (no persistence needed past this
        // process's own lifetime; the background drain tick that reads it
        // runs in this same process). Keyed by normalize_for_join(repo_
        // root) so a provisioning-time snapshot and a later drain-tick
        // re-read agree on identity even if the two callers spell the
        // same path with a different trailing slash or backslash style.
        std::mutex& git_config_watch_mutex()
        {
            static std::mutex mutex;
            return mutex;
        }

        std::map<std::string, GitConfigSnapshot>& git_config_watch_baselines()
        {
            static std::map<std::string, GitConfigSnapshot> baselines;
            return baselines;
        }

        // What the last `git config
        // --list` read of a repo saw on disk: (path, exists, mtime, size)
        // of every config FILE that read depends on and that changes in
        // practice -- the repo's shared `<common dir>/config` (the file this
        // detector exists for), `config.worktree` beside it, and the user's
        // global config (HOME/USERPROFILE .gitconfig, XDG git/config). Same
        // stamp and not older than kGitConfigWatchMaxStampAge = nothing in
        // those files can have drifted, so check_git_config_drift skips the
        // spawn. Kept beside the baselines, under the same leaf mutex.
        struct GitConfigFileStamp
        {
            std::string path;
            bool exists = false;
            std::filesystem::file_time_type mtime{};
            std::uintmax_t size = 0;
            bool operator==(const GitConfigFileStamp&) const = default;
        };
        struct GitConfigStamp
        {
            std::vector<GitConfigFileStamp> files; // empty = the repo's common dir is unknown: never trusted
            std::chrono::steady_clock::time_point read_at;
        };

        std::map<std::string, GitConfigStamp>& git_config_watch_stamps()
        {
            static std::map<std::string, GitConfigStamp> stamps;
            return stamps;
        }

        [[nodiscard]] std::vector<GitConfigFileStamp> git_config_file_stamps(const std::filesystem::path& repo_root)
        {
            const std::filesystem::path common = git_common_dir_of(repo_root);
            if (common.empty())
            {
                return {};
            }
            std::vector<std::filesystem::path> files{common / "config", common / "config.worktree"};
            const auto home = getenv_string("HOME");
            if (home && !home->empty())
            {
                files.push_back(path_from_utf8(*home) / ".gitconfig");
            }
            if (const auto profile = getenv_string("USERPROFILE"); profile && !profile->empty())
            {
                files.push_back(path_from_utf8(*profile) / ".gitconfig");
            }
            if (const auto xdg = getenv_string("XDG_CONFIG_HOME"); xdg && !xdg->empty())
            {
                files.push_back(path_from_utf8(*xdg) / "git" / "config");
            }
            else if (home && !home->empty())
            {
                files.push_back(path_from_utf8(*home) / ".config" / "git" / "config");
            }
            std::vector<GitConfigFileStamp> stamps;
            stamps.reserve(files.size());
            for (const auto& file : files)
            {
                GitConfigFileStamp stamp;
                stamp.path = utf8_string(file);
                std::error_code ec;
                if (std::filesystem::is_regular_file(file, ec) && !ec)
                {
                    stamp.exists = true;
                    stamp.mtime = std::filesystem::last_write_time(file, ec);
                    stamp.size = ec ? 0 : std::filesystem::file_size(file, ec);
                }
                stamps.push_back(std::move(stamp));
            }
            return stamps;
        }
    } // namespace

    void clear_git_config_watch_state()
    {
        const std::lock_guard<std::mutex> lock(git_config_watch_mutex());
        git_config_watch_baselines().clear();
        git_config_watch_stamps().clear();
    }

    std::optional<GitConfigSnapshot> read_git_config_snapshot(const std::filesystem::path& repo_root)
    {
        // Read-only: this never writes a config value, only lists what's
        // already there. 5000ms, not run_git's 30s default — same
        // "best-effort background check must never hang a tick" reasoning
        // as this file's other short-timeout best-effort git/process calls
        // (e.g. ensure_kaarne_sccache_server's own 15s vs. run_git's 30s).
        auto result = run_git(repo_root, {"config", "--list", "--show-origin"}, 5000);
        if (!result || result->first != 0)
        {
            return std::nullopt;
        }

        GitConfigSnapshot snapshot;
        std::istringstream stream(result->second);
        std::string line;
        while (std::getline(stream, line))
        {
            while (!line.empty() && (line.back() == '\r' || line.back() == '\n'))
            {
                line.pop_back();
            }
            if (line.empty())
            {
                continue;
            }
            auto parsed = parse_git_config_show_origin_line(line);
            if (!parsed)
            {
                continue; // defensively skip a line this parser doesn't recognize, never abort the whole read
            }
            const auto& [origin, key, value] = *parsed;
            const std::size_t line_hash = std::hash<std::string>{}(origin + '\x1f' + value);
            auto existing = snapshot.entries.find(key);
            if (existing == snapshot.entries.end())
            {
                snapshot.entries.emplace(key, line_hash);
            }
            else
            {
                existing->second = git_config_combine_hash(existing->second, line_hash);
            }
        }
        return snapshot;
    }

    void record_git_config_baseline(const std::filesystem::path& repo_root)
    {
        // Stamp taken BEFORE the read: a write racing the read leaves a
        // stamp older than the file, so the next check re-reads.
        auto stamp_files = git_config_file_stamps(repo_root);
        const auto read_at = std::chrono::steady_clock::now();
        auto snapshot = read_git_config_snapshot(repo_root);
        if (!snapshot)
        {
            return; // best-effort -- see read_git_config_snapshot's own comment
        }
        const std::string key = normalize_for_join(repo_root);
        const std::lock_guard<std::mutex> lock(git_config_watch_mutex());
        git_config_watch_baselines()[key] = std::move(*snapshot);
        git_config_watch_stamps()[key] = GitConfigStamp{.files = std::move(stamp_files), .read_at = read_at};
    }

    std::vector<std::string> check_git_config_drift(const std::filesystem::path& repo_root, GitConfigDriftCheck* check)
    {
        const std::string key = normalize_for_join(repo_root);
        // An unchanged config file set
        // (same stamps as the last read, that read younger than
        // kGitConfigWatchMaxStampAge) cannot have drifted -- no git spawn.
        // The stamp is taken BEFORE the read (see record_git_config_baseline).
        auto stamp_files = git_config_file_stamps(repo_root);
        const auto read_at = std::chrono::steady_clock::now();
        {
            const std::lock_guard<std::mutex> lock(git_config_watch_mutex());
            const auto& stamps = git_config_watch_stamps();
            if (auto known = stamps.find(key); known != stamps.end() && !stamp_files.empty() && known->second.files == stamp_files &&
                read_at - known->second.read_at < kGitConfigWatchMaxStampAge && git_config_watch_baselines().contains(key))
            {
                if (check != nullptr)
                {
                    check->unchanged = true;
                }
                return {};
            }
        }

        if (check != nullptr)
        {
            check->spawned = true;
        }
        auto fresh = read_git_config_snapshot(repo_root);
        if (!fresh)
        {
            return {}; // best-effort -- see read_git_config_snapshot's own comment
        }

        std::vector<std::string> changed_keys;
        const std::lock_guard<std::mutex> lock(git_config_watch_mutex());
        git_config_watch_stamps()[key] = GitConfigStamp{.files = std::move(stamp_files), .read_at = read_at};
        auto& baselines = git_config_watch_baselines();
        auto existing = baselines.find(key);
        if (existing == baselines.end())
        {
            // No prior baseline this process has ever recorded for this
            // repo (e.g. the daemon restarted after the worktree that
            // provisioned it was already created) -- seed one from this
            // read instead of reporting every pre-existing key as new
            // drift; see this function's own Worktree.hpp comment.
            baselines.emplace(key, std::move(*fresh));
            return changed_keys;
        }

        const GitConfigSnapshot& baseline = existing->second;
        for (const auto& [config_key, hash] : fresh->entries)
        {
            auto baseline_entry = baseline.entries.find(config_key);
            if (baseline_entry == baseline.entries.end() || baseline_entry->second != hash)
            {
                changed_keys.push_back(config_key);
            }
        }
        for (const auto& [config_key, baseline_hash] : baseline.entries)
        {
            (void)baseline_hash;
            if (!fresh->entries.contains(config_key))
            {
                changed_keys.push_back(config_key); // removed since the baseline
            }
        }
        std::sort(changed_keys.begin(), changed_keys.end());
        changed_keys.erase(std::unique(changed_keys.begin(), changed_keys.end()), changed_keys.end());

        existing->second = std::move(*fresh);
        return changed_keys;
    }

    std::optional<std::string> best_effort_attribute_git_config_write(
        const std::vector<RunningWorktreeEntry>& running_worktrees, std::filesystem::file_time_type config_written_at,
        std::chrono::seconds window)
    {
        std::optional<std::string> best_session_id;
        std::filesystem::file_time_type::duration best_delta{};
        bool have_best = false;
        for (const auto& entry : running_worktrees)
        {
            std::error_code ec;
            const auto mtime = std::filesystem::last_write_time(entry.path, ec);
            if (ec)
            {
                continue;
            }
            const auto delta = mtime > config_written_at ? mtime - config_written_at : config_written_at - mtime;
            if (!have_best || delta < best_delta)
            {
                have_best = true;
                best_delta = delta;
                best_session_id = entry.session_id;
            }
        }
        if (!have_best || best_delta > std::chrono::duration_cast<std::filesystem::file_time_type::duration>(window))
        {
            return std::nullopt;
        }
        return best_session_id;
    }

    namespace
    {
        // Defined further down this file (same unnamed namespace); declared
        // here so the settings refresh below can reuse the one temp-name
        // scheme the preset/CMakeCache rewrites already use.
        [[nodiscard]] std::filesystem::path make_unique_kaarne_tmp_path(const std::filesystem::path& real_path);

        // outcome of re-syncing one
        // `refresh_when_source_differs` manifest entry (today only
        // `.claude/settings.json`) from its source checkout into a worktree.
        enum class SourceRefresh
        {
            Unchanged,    // byte-identical already -- nothing written, mtime untouched
            Refreshed,    // worktree copy differed -- atomically replaced with the source's bytes
            // The replace failed on a READ-ONLY worktree
            // copy; its read-only bit was cleared and the replace retried once.
            RefreshedAfterClearingReadOnly,
            Copied,       // worktree had none -- copied in
            SourceAbsent, // source checkout has no such file -- worktree copy (if any) left alone
            Tracked,      // tracked at the worktree's ref -- the repo owns it, never overwritten
            SameCheckout, // source and worktree are the same directory -- nothing to sync
        };

        // A settings file is small; anything past this is not one we should
        // be slurping into memory on every launch.
        constexpr std::uintmax_t kMaxRefreshedFileBytes = 4u * 1024u * 1024u;

        // The user may make the
        // primary's settings files read-only. copy_file carries that bit into
        // the worktree copy (Windows: FILE_ATTRIBUTE_READONLY), and every later
        // Kaarne write into the COPY (guard/denial hooks, the Codex tables, the
        // AGENTS.md managed section, the settings.json refresh) then fails.
        // These two act on the worktree copy only -- never on a source.
        [[nodiscard]] bool lacks_owner_write(const std::filesystem::path& path)
        {
            std::error_code ec;
            const auto status = std::filesystem::status(path, ec);
            return !ec && std::filesystem::exists(status)
                && (status.permissions() & std::filesystem::perms::owner_write) == std::filesystem::perms::none;
        }

        // Removing makes the file read-only again: every write bit goes, since
        // MSVC's std::filesystem sets FILE_ATTRIBUTE_READONLY only when none of
        // owner/group/others write is left (it reports all three when writable).
        [[nodiscard]] std::error_code set_owner_write(const std::filesystem::path& path, bool writable)
        {
            std::error_code ec;
            if (writable)
            {
                std::filesystem::permissions(path, std::filesystem::perms::owner_write, std::filesystem::perm_options::add, ec);
            }
            else
            {
                std::filesystem::permissions(path,
                    std::filesystem::perms::owner_write | std::filesystem::perms::group_write | std::filesystem::perms::others_write,
                    std::filesystem::perm_options::remove, ec);
            }
            return ec;
        }

        [[nodiscard]] std::expected<std::string, std::string> read_refreshable_file(const std::filesystem::path& path)
        {
            std::error_code ec;
            if (!std::filesystem::is_regular_file(path, ec) || ec)
            {
                return std::unexpected(utf8_string(path) + " is not a regular file" + (ec ? " (" + ec.message() + ")" : std::string()));
            }
            const std::uintmax_t size = std::filesystem::file_size(path, ec);
            if (ec)
            {
                return std::unexpected("could not stat " + utf8_string(path) + " (" + ec.message() + ")");
            }
            if (size > kMaxRefreshedFileBytes)
            {
                return std::unexpected(utf8_string(path) + " is " + std::to_string(size) + " bytes -- over the refresh limit");
            }
            std::ifstream in(path, std::ios::binary);
            if (!in)
            {
                return std::unexpected("could not open " + utf8_string(path) + " for reading");
            }
            std::ostringstream buffer;
            buffer << in.rdbuf();
            if (in.bad())
            {
                return std::unexpected("could not read " + utf8_string(path));
            }
            return buffer.str();
        }

        // The "frozen snapshot"
        // fix. `.claude/` is git-excluded, so a worktree's settings.json is
        // a copy of the source checkout's, taken once at creation; before
        // this, nothing ever re-synced it, so a permission/hook fix made in
        // the primary's settings.json never reached a worktree that already
        // existed. Called from provision_worktree (an existing copy) and
        // refresh_worktree_presets (the launch/resume/respawn path into an
        // existing worktree).
        //
        // CONTENT compare, not mtime: copy_file preserves the source mtime
        // on Windows, clocks/filesystems disagree, and "newer" says nothing
        // about "different". Byte-identical => no write at all (mtime
        // untouched, so Claude Code's settings watcher sees nothing).
        // Different => written to a unique sibling temp file and renamed
        // over the real one (MoveFileExW REPLACE_EXISTING on Windows,
        // rename(2) elsewhere) so a reader — a running Claude Code session
        // re-reading its settings — never sees a half-written file. Any
        // failure (unreadable/odd dest, sharing violation on rename, git
        // unavailable) returns an error and leaves the existing file as it
        // was; every caller treats that as non-fatal (the worktree still
        // has a working, older copy).
        //
        // A file TRACKED at the worktree's ref (a foreign repo that commits
        // `.claude/settings.json`) is the repo's, never Kaarne's: checked
        // with `git ls-files --error-unmatch` only once the bytes already
        // differ, so the common no-op path spawns no subprocess.
        [[nodiscard]] std::expected<SourceRefresh, std::string> refresh_from_source_if_different(
            const std::filesystem::path& source_root, const std::filesystem::path& worktree_path, const std::string& relative_path)
        {
            std::error_code ec;
            if (std::filesystem::equivalent(source_root, worktree_path, ec) && !ec)
            {
                return SourceRefresh::SameCheckout;
            }

            const std::filesystem::path src = source_root / path_from_utf8(relative_path);
            const std::filesystem::path dest = worktree_path / path_from_utf8(relative_path);

            ec.clear();
            const bool source_exists = std::filesystem::exists(src, ec);
            if (ec)
            {
                return std::unexpected("could not stat " + utf8_string(src) + " (" + ec.message() + ")");
            }
            if (!source_exists)
            {
                return SourceRefresh::SourceAbsent;
            }
            auto source_bytes = read_refreshable_file(src);
            if (!source_bytes)
            {
                return std::unexpected(source_bytes.error());
            }

            ec.clear();
            const bool dest_exists = std::filesystem::exists(dest, ec);
            if (ec)
            {
                return std::unexpected("could not stat " + utf8_string(dest) + " (" + ec.message() + ")");
            }
            if (dest_exists)
            {
                auto dest_bytes = read_refreshable_file(dest);
                if (!dest_bytes)
                {
                    return std::unexpected(dest_bytes.error());
                }
                if (*dest_bytes == *source_bytes)
                {
                    return SourceRefresh::Unchanged;
                }
                std::string git_path = relative_path;
                std::replace(git_path.begin(), git_path.end(), '\\', '/');
                auto tracked = run_git(worktree_path, {"ls-files", "--error-unmatch", "--", git_path});
                if (!tracked)
                {
                    return std::unexpected("tracked check failed: " + tracked.error().message);
                }
                if (tracked->first == 0)
                {
                    return SourceRefresh::Tracked;
                }
                if (tracked->first != 1) // 1 = "did not match any file(s) known to git" (untracked); anything else is git failing
                {
                    return std::unexpected("tracked check: git ls-files exited " + std::to_string(tracked->first) + ": " + tracked->second);
                }
            }

            ec.clear();
            std::filesystem::create_directories(dest.parent_path(), ec);
            if (ec)
            {
                return std::unexpected("could not create " + utf8_string(dest.parent_path()) + " (" + ec.message() + ")");
            }
            const std::filesystem::path tmp = make_unique_kaarne_tmp_path(dest);
            {
                std::ofstream out(tmp, std::ios::trunc | std::ios::binary);
                if (!out)
                {
                    return std::unexpected("could not open temp file " + utf8_string(tmp) + " for writing");
                }
                out << *source_bytes;
                out.flush();
                if (!out)
                {
                    out.close();
                    std::error_code remove_ec;
                    std::filesystem::remove(tmp, remove_ec);
                    return std::unexpected("could not write temp file " + utf8_string(tmp));
                }
            }
            std::error_code rename_ec;
            std::filesystem::rename(tmp, dest, rename_ec);
            // Windows refuses to
            // replace a READ-ONLY file. Clear the bit on the worktree copy (the
            // source is never touched) and retry the replace exactly once; if
            // that still fails, put the bit back so the existing copy is left
            // exactly as it was, and fail (the caller reports it as a warning).
            bool cleared_read_only = false;
            if (rename_ec && dest_exists && lacks_owner_write(dest))
            {
                if (const std::error_code clear_ec = set_owner_write(dest, true); !clear_ec)
                {
                    cleared_read_only = true;
                    rename_ec.clear();
                    std::filesystem::rename(tmp, dest, rename_ec);
                    if (rename_ec)
                    {
                        (void)set_owner_write(dest, false);
                    }
                }
            }
            if (rename_ec)
            {
                std::error_code remove_ec;
                std::filesystem::remove(tmp, remove_ec);
                return std::unexpected("could not replace " + utf8_string(dest) + " (" + rename_ec.message() + ")"
                    + (cleared_read_only ? " -- the copy was read-only; its bit was cleared and the replace retried once, "
                                           "still failing, so the bit was restored"
                                         : std::string()));
            }
            if (cleared_read_only)
            {
                return SourceRefresh::RefreshedAfterClearingReadOnly;
            }
            return dest_exists ? SourceRefresh::Refreshed : SourceRefresh::Copied;
        }

        // Logs the outcomes worth a line (a write, a deliberate skip of a
        // differing tracked file, or a failure); the silent no-op outcomes
        // stay silent so a launch into an up-to-date worktree adds no noise.
        //
        // A failure is a WARNING, never silent -- the
        // returned text (std::nullopt when nothing failed) is what a caller
        // surfaces beyond this log line (refresh_worktree_presets returns it
        // to its callers, which write it to the daemon's lifecycle/tools log).
        [[nodiscard]] std::optional<std::string> log_source_refresh(const char* caller, const std::filesystem::path& source_root,
            const std::filesystem::path& worktree_path, const std::string& relative_path,
            const std::expected<SourceRefresh, std::string>& outcome)
        {
            const std::string where = relative_path + " in " + utf8_string(worktree_path) + " (source " + utf8_string(source_root) + ")";
            if (!outcome)
            {
                const std::string warning = "WARNING: refresh of " + where + " FAILED (existing copy kept): " + outcome.error();
                std::cerr << "[kaarne] " << caller << ": " << warning << std::endl;
                return warning;
            }
            switch (*outcome)
            {
            case SourceRefresh::Refreshed:
                std::cerr << "[kaarne] " << caller << ": refreshed " << where << " -- source content differed" << std::endl;
                break;
            case SourceRefresh::RefreshedAfterClearingReadOnly:
                std::cerr << "[kaarne] " << caller << ": refreshed " << where
                          << " -- source content differed; the worktree copy was read-only, so its read-only bit was cleared and "
                             "the replace retried once (the source is untouched)"
                          << std::endl;
                break;
            case SourceRefresh::Copied:
                std::cerr << "[kaarne] " << caller << ": copied missing " << where << std::endl;
                break;
            case SourceRefresh::Tracked:
                std::cerr << "[kaarne] " << caller << ": " << where << " differs from source but is tracked at this ref -- left alone"
                          << std::endl;
                break;
            case SourceRefresh::Unchanged:
            case SourceRefresh::SourceAbsent:
            case SourceRefresh::SameCheckout:
                break;
            }
            return std::nullopt;
        }

        // The ONE wording of a refusal for a checkout from before a rename, so a launch,
        // resume or build in such a checkout tells the same thing: "<checkout> lacks <what this build needs> (it holds
        // <what it found>): rebase or re-create this worktree".
        [[nodiscard]] std::string old_checkout_refusal(const std::filesystem::path& checkout, std::string_view lacks, std::string_view holds)
        {
            return utf8_string(checkout) + " lacks " + std::string(lacks) + " (it holds " + std::string(holds) + "): rebase or re-create this worktree";
        }

        // The preset family write_cmake_user_presets writes is the product name plus one of
        // these tails (the base preset and its two siblings). A preset name that ends in one of the tails under another
        // prefix is the same preset under an older brand name.
        inline constexpr std::array<std::string_view, 3> kCentralBuildPresetTails{"-central-build", "-central-build-zi", "-central-build-release"};

        // The preset names `configure` passes to `cmake --preset <name>` / `--preset=<name>`.
        [[nodiscard]] std::vector<std::string> preset_names_in(std::string_view configure)
        {
            std::vector<std::string> names;
            std::istringstream words{std::string(configure)};
            std::string word;
            bool next_is_name = false;
            while (words >> word)
            {
                if (next_is_name)
                {
                    names.push_back(word);
                    next_is_name = false;
                }
                else if (word == "--preset")
                {
                    next_is_name = true;
                }
                else if (word.starts_with("--preset="))
                {
                    names.push_back(word.substr(std::string_view("--preset=").size()));
                }
            }
            return names;
        }

        // Every `configure` string of a parsed build profile, at any depth (top level, configurations, platforms).
        void collect_configure_commands(const nlohmann::json& node, std::vector<std::string>& out)
        {
            if (node.is_object())
            {
                for (const auto& [key, value] : node.items())
                {
                    if (key == "configure" && value.is_string())
                    {
                        out.push_back(value.get<std::string>());
                    }
                    else
                    {
                        collect_configure_commands(value, out);
                    }
                }
            }
            else if (node.is_array())
            {
                for (const auto& element : node)
                {
                    collect_configure_commands(element, out);
                }
            }
        }
    } // namespace

    std::optional<std::string> refuse_checkout_without_hook_files(const std::filesystem::path& checkout)
    {
        std::error_code ec;
        if (!std::filesystem::is_regular_file(checkout / ".git", ec) || ec)
        {
            return std::nullopt; // a primary checkout (.git is a directory), or not a git checkout at all
        }
        const std::filesystem::path hooks_dir = checkout / "packaging" / "hooks";
        ec.clear();
        if (!std::filesystem::is_directory(hooks_dir, ec) || ec)
        {
            return std::nullopt; // a foreign repo, or a ref from before the hooks existed
        }
        for (const std::string_view next : {std::string_view("kaarne-guard-git.sh"), std::string_view("kaarne-guard-kill.sh"),
                 std::string_view("kaarne-report-denial.sh")})
        {
            ec.clear();
            if (std::filesystem::is_regular_file(hooks_dir / next, ec) && !ec)
            {
                continue;
            }
            // The same hook under another brand prefix: a name ending in the part after the prefix ("-guard-git.sh").
            const std::string_view suffix = next.substr(next.find('-'));
            ec.clear();
            for (std::filesystem::directory_iterator it(hooks_dir, ec), end; !ec && it != end; it.increment(ec))
            {
                const std::string name = utf8_string(it->path().filename());
                std::error_code file_ec;
                if (name.size() > suffix.size() && name.ends_with(suffix) && name != next && it->is_regular_file(file_ec) && !file_ec)
                {
                    return old_checkout_refusal(checkout, "packaging/hooks/" + std::string(next), name);
                }
            }
        }
        return std::nullopt;
    }

    std::optional<std::string> refuse_checkout_with_old_preset(const std::filesystem::path& checkout)
    {
        std::error_code ec;
        if (!std::filesystem::is_regular_file(checkout / ".git", ec) || ec)
        {
            return std::nullopt; // a primary checkout (.git is a directory), or not a git checkout at all
        }
        const auto bytes = read_file_bytes(kaarne::project_config_file(checkout, "build.json"));
        if (!bytes)
        {
            return std::nullopt; // no profile: the detected default names this build's preset
        }
        const nlohmann::json profile = nlohmann::json::parse(*bytes, /*cb=*/nullptr, /*allow_exceptions=*/false);
        if (profile.is_discarded())
        {
            return std::nullopt; // a profile that does not parse is not ours to judge here (the launcher check reports it)
        }
        std::vector<std::string> commands;
        collect_configure_commands(profile, commands);
        for (const std::string& command : commands)
        {
            for (const std::string& name : preset_names_in(command))
            {
                for (const std::string_view tail : kCentralBuildPresetTails)
                {
                    const std::string current = std::string(Brand::kProductName) + std::string(tail);
                    if (name.size() > tail.size() && name.ends_with(tail) && name != current)
                    {
                        return old_checkout_refusal(checkout, "a .kaarne/build.json that names the " + current + " preset",
                            ".kaarne/build.json naming " + name + ", a preset this build no longer writes");
                    }
                }
            }
        }
        return std::nullopt;
    }

    std::expected<void, Error> provision_worktree(
        const std::filesystem::path& repo_root, const std::filesystem::path& worktree_path, const std::string& daemon_url,
        const std::string& daemon_token, const std::string& daemon_repo_root, std::vector<std::string>* notices)
    {
        // A worktree checked out at a commit from before the hook rename is
        // refused FIRST -- before the manifest loop copies or generates any settings file and before the guard
        // writers run -- because this build writes hook entries that name the kaarne-* files only, and a session there
        // would run without its guards. See Worktree.hpp.
        if (auto refused = refuse_checkout_without_hook_files(worktree_path))
        {
            return std::unexpected(Error{.code = 0, .message = "provision_worktree: " + *refused});
        }
        std::vector<std::string> failures;
        // The
        // provisioning-time half of the shared-.git/config drift detector:
        // records repo_root's (the PRIMARY checkout's, never worktree_
        // path's) current git config as this repo's baseline for
        // check_git_config_drift's later background-tick re-reads. Never
        // routed into `failures` below (record_git_config_baseline is
        // itself best-effort and never fails) — this detector must never
        // be able to fail a worktree launch. Placed first, before any
        // other provisioning step below has a chance to itself touch git
        // config (none currently do to repo_root outside the sparse-
        // profile branch inside create_worktree, which already ran before
        // provision_worktree is ever called), so this baseline reflects
        // repo_root's config exactly as provisioning found it.
        record_git_config_baseline(repo_root);
        // See this function's own
        // header comment (Worktree.hpp) for the full reasoning: the ONLY
        // consumer of the 3rd `generate` argument below is the
        // ".mcp.json" manifest entry (write_mcp_json_stdio's own
        // `repo_root` param, which becomes KAARNE_REPO_ROOT) — every OTHER
        // entry ignores it. Swapping what's passed here, rather than
        // threading a second parameter through ProvisionEntry::generate's
        // own signature, is safe for exactly that reason: `repo_root`
        // itself (the file-copy source just above and below) is
        // completely untouched.
        const std::string mcp_kaarne_repo_root = daemon_repo_root.empty() ? repo_root.string() : daemon_repo_root;
        for (const auto& entry : provisioning_manifest())
        {
            const std::filesystem::path dest = worktree_path / entry.relative_path;

            std::error_code ec;
            if (std::filesystem::exists(dest, ec) && !ec)
            {
                // An already-present
                // `refresh_when_source_differs` entry is re-synced from
                // repo_root when the bytes differ (never when tracked, never
                // when identical). Deliberately NOT routed into `failures`:
                // those tear a freshly created worktree down, and an older
                // but working settings.json is no reason to do that — the
                // failure is logged instead (log_source_refresh) as a
                // WARNING line (no failures entry here,
                // since that would tear the worktree down).
                if (entry.refresh_when_source_differs)
                {
                    (void)log_source_refresh("provision_worktree", repo_root, worktree_path, entry.relative_path,
                        refresh_from_source_if_different(repo_root, worktree_path, entry.relative_path));
                }
                continue; // tracked at this ref, already checked out by `git worktree add` -- never overwritten
            }

            const std::filesystem::path src = repo_root / entry.relative_path;
            ec.clear();
            if (std::filesystem::exists(src, ec) && !ec)
            {
                std::error_code copy_ec;
                std::filesystem::create_directories(dest.parent_path(), copy_ec);
                std::filesystem::copy_file(src, dest, std::filesystem::copy_options::overwrite_existing, copy_ec);
                if (copy_ec)
                {
                    failures.push_back(entry.relative_path + ": copy from " + utf8_string(src) + " failed (" + copy_ec.message() + ")");
                }
                else if (lacks_owner_write(dest))
                {
                    // A read-only source must not give
                    // a read-only COPY -- Kaarne writes into the copy below
                    // (guard/denial hooks, Codex tables, AGENTS.md section)
                    // and refreshes it later. Only the copy's bit is cleared;
                    // the source keeps its bit and its bytes.
                    if (const std::error_code clear_ec = set_owner_write(dest, true); clear_ec)
                    {
                        failures.push_back(entry.relative_path + ": copied from a read-only source, but the read-only bit of the copy "
                            + utf8_string(dest) + " could not be cleared (" + clear_ec.message() + ")");
                    }
                    else
                    {
                        std::cerr << "[kaarne] provision_worktree: " << entry.relative_path << " in " << utf8_string(repo_root)
                                  << " is read-only -- cleared the read-only bit on the worktree copy " << utf8_string(dest)
                                  << " (the source is untouched)" << std::endl;
                    }
                }
                continue;
            }

            if (entry.generate)
            {
                std::error_code dir_ec;
                std::filesystem::create_directories(dest.parent_path(), dir_ec);
                // worktree_path AND mcp_kaarne_repo_root -- see
                // ProvisionEntry::generate's own doc comment above for why
                // neither `worktree_path` alone nor the RAW `repo_root`
                // (as opposed to this function's own daemon_repo_root-
                // aware derivation) is correct for every consumer.
                if (auto written = entry.generate(dest.string(), worktree_path.string(), mcp_kaarne_repo_root); !written)
                {
                    failures.push_back(entry.relative_path + ": " + written.error());
                }
                continue;
            }

            // Nothing to copy, nothing to generate: an honest skip
            // (matches SetupWizard.cpp's own "an absent optional file is
            // a degraded install, not a broken one" convention), not a
            // failure.
        }

        // A copied Codex config may still name the primary checkout. Refresh
        // only its Kaarne tables after the copy; leave a tracked project config
        // under the repository author's control.
        const auto tracked_codex_config = run_git(worktree_path,
            {"ls-files", "--error-unmatch", "--", ".codex/config.toml"});
        if (!tracked_codex_config)
        {
            failures.push_back(".codex/config.toml: " + tracked_codex_config.error().message);
        }
        else if (tracked_codex_config->first != 0)
        {
            const auto config_path = worktree_path / ".codex" / "config.toml";
            std::error_code codex_dir_ec;
            std::filesystem::create_directories(config_path.parent_path(), codex_dir_ec);
            if (codex_dir_ec)
                failures.push_back(".codex/config.toml: " + codex_dir_ec.message());
            else if (auto written = write_codex_config_stdio(
                         utf8_string(config_path), utf8_string(worktree_path), resolve_kaarne_command(),
                         mcp_kaarne_repo_root);
                     !written)
                failures.push_back(".codex/config.toml: " + written.error());
        }

        // The Codex guard rules ship in the release package, not in the repository (the repository tracks nothing under
        // .codex): written next to the config just handled, whether or not that config is tracked. A missing source or an
        // unwritable file never fails provisioning -- it is reported through `notices` and the launch routes surface it.
        {
            const auto rules = provision_codex_rules(worktree_path, {repo_root, worktree_path});
            if (notices)
                notices->push_back(describe_codex_rules(rules));
        }

        // Tracked AGENTS.md is project-authored and stays untouched. For a
        // copied untracked file or a new one, update only the managed span.
        const auto tracked_agents = run_git(worktree_path, {"ls-files", "--error-unmatch", "--", "AGENTS.md"});
        if (!tracked_agents)
            failures.push_back("AGENTS.md: " + tracked_agents.error().message);
        else if (tracked_agents->first != 0)
        {
            const auto agents_path = worktree_path / "AGENTS.md";
            std::error_code exists_ec;
            const bool exists = std::filesystem::exists(agents_path, exists_ec);
            if (exists_ec)
                failures.push_back("AGENTS.md: " + exists_ec.message());
            else
            {
                std::string current;
                bool readable = true;
                if (exists)
                {
                    std::ifstream in(agents_path, std::ios::binary);
                    if (!in)
                        readable = false;
                    else
                        current.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
                }
                if (!readable)
                    failures.push_back("AGENTS.md: could not read existing file");
                else
                {
                    auto applied = apply_agentsmd_section(current, exists, agentsmd_section_text());
                    if (!applied)
                        failures.push_back("AGENTS.md: " + applied.error());
                    else if (!exists || applied->new_content != current)
                    {
                        std::ofstream out(agents_path, std::ios::binary | std::ios::trunc);
                        if (!out || !(out << applied->new_content))
                            failures.push_back("AGENTS.md: could not write managed section");
                    }
                }
            }
        }

        // AFTER the manifest loop on purpose: `.claude/settings.local.json`
        // has just been copied from the primary (the user's permissions/
        // env), and the guard groups are MERGED into it, never replacing it.
        // Unconditional (copied, generated, already present — all three),
        // unlike the settings.json generator that used to be the guard's
        // only writer and in practice never ran. See
        // ensure_worktree_guard_hooks' own comment. A failure fails
        // provisioning (the launch is torn down, loudly) — a worker must not
        // silently start without the guard.
        if (auto guarded = ensure_worktree_guard_hooks(worktree_path); !guarded)
        {
            failures.push_back(".claude/settings.local.json (guard hooks): " + guarded.error());
        }

        // Same unconditional,
        // post-manifest-loop placement as the guard hooks just above, for
        // the same reason (settings.local.json has just been
        // copied/generated/left-as-is by the manifest loop; this merges
        // into it, never replaces it). A failure fails provisioning the
        // same way a guard-hook failure does — visibility into the
        // classifier's own denials is exactly the mechanism this whole
        // task exists to land, so a worker must not silently start
        // without it either.
        if (auto denial_hook = ensure_worktree_denial_hook(worktree_path); !denial_hook)
        {
            failures.push_back(".claude/settings.local.json (denial hook): " + denial_hook.error());
        }

        // Second, inheritance-independent channel
        // for the same daemon coordinates .mcp.json's own env block just
        // got above (see write_daemon_sidecar's own doc comment). Not
        // part of provisioning_manifest()'s copy-or-generate-or-skip
        // dance: this file has no "already tracked" state to preserve —
        // it's pure Kaarne-synthesized infrastructure, always rewritten
        // fresh, same as the env values it mirrors. A no-op when both are
        // "" (no daemon coordinates to hand down).
        if (auto sidecar = write_daemon_sidecar(worktree_path.string(), daemon_url, daemon_token); !sidecar)
        {
            failures.push_back("daemon.json: " + sidecar.error());
        }

        // provisioning writes (or
        // the harness/launch path writes, on top of what's provisioned)
        // `.mcp.json`, `.claude/*`, and `.kaarne/*` into EVERY worktree,
        // same as the launcher files below, but a foreign repo (unlike
        // this one) has no tracked `.gitignore` entry for any of them —
        // this repo's own .gitignore only hides them here by coincidence.
        // Registered in the SAME shared info/exclude ensure_info_exclude_
        // pattern already uses for CMakeUserPresets.json/kaarne-build.*,
        // so this is idempotent the same way and never disturbs those
        // existing entries. `.kaarne/*` (not `.kaarne/`) + the negation
        // mirrors this repo's own `.gitignore` semantics deliberately:
        // excluding the DIRECTORY ENTRY itself (`.kaarne/`) would stop git
        // from ever looking inside it, and a negated pattern for a path
        // git never descends into is silently ineffective — excluding
        // only the directory's CONTENTS (`.kaarne/*`) is what lets
        // `!.kaarne/build.json` actually un-hide that one file, the one
        // file a repo may legitimately track (its own build-system
        // override). Best-effort, same as every other step here: a
        // failure just leaves the untracked file visible in `git status`,
        // never blocks the rest of provisioning.
        // `.kaarne-dir.json` too -- the central
        // build dir's manifest is reachable through the `<worktree>/build`
        // junction, and git lists a junction's contents, so in a repo that
        // does not ignore build/ every fresh worktree would read as dirty
        // (and a dirty worktree is never reaped).
        for (const std::string& pattern : {std::string(".mcp.json"), std::string(".claude/"),
                 std::string(".codex/"), std::string("AGENTS.md"), std::string(".kaarne/*"), std::string("!.kaarne/build.json"),
                 std::string(".kaarne-dir.json")})
        {
            if (auto excluded = ensure_info_exclude_pattern(worktree_path, pattern); !excluded)
            {
                failures.push_back("info/exclude: " + excluded.error().message);
            }
        }

        // central build dir + junction +
        // generated preset — see provision_worktree's own header comment.
        // Failures here are collected the same way every step above is,
        // never short-circuiting the rest of provisioning.
        // sccache resolution failing to find
        // a binary is deliberately NEVER routed into `failures` below —
        // ApiRoutes.cpp's own provision_worktree call site tears down the
        // whole worktree and 500s the launch on ANY non-empty `failures`
        // (see its own "provisioning failure tears down what was just
        // created rather than launching a half-usable session" comment),
        // and an absent sccache must
        // "never fail the launch," only degrade to an uncached preset. So
        // resolve_sccache_executable()'s std::nullopt is consumed
        // straight into write_cmake_user_presets below, not gated behind
        // an `if` that could turn into a failures entry.
        if (auto linked = ensure_worktree_build_link(worktree_path); !linked)
        {
            failures.push_back("build/ link: " + linked.error().message);
        }
        else if (auto cache_dirs = ensure_cache_subdirs(); !cache_dirs)
        {
            failures.push_back("cache dirs: " + cache_dirs.error().message);
        }
        else if (auto preset = write_cmake_user_presets(
                     worktree_path, worktree_build_dir(worktree_path), cache_root(), resolve_sccache_executable());
                 !preset)
        {
            failures.push_back("CMakeUserPresets.json: " + preset.error().message);
        }
        else if (auto excluded = ensure_info_exclude_pattern(worktree_path, "CMakeUserPresets.json"); !excluded)
        {
            failures.push_back("info/exclude: " + excluded.error().message);
        }
        else
        {
            // The generated build launchers,
            // rendered from the SAME resolved BuildProfile
            // (kaarne::Build::resolve_build_profile — detection + this
            // repo's own `.kaarne/build.json` override overlay, never the
            // DB-cached variant: provision_worktree has no Storage::Database
            // handle to give it, and a fresh filesystem walk here is the
            // same cheap, bounded-depth-4 cost already
            // accepted elsewhere). Resolved from `worktree_path`, NOT
            // `repo_root` — CMakeUserPresets.json (written just above) and
            // any tracked `.kaarne/build.json` both live in the WORKTREE's
            // own checkout, and detect_cmake's own "prefer --preset when
            // CMakeUserPresets.json is present" rule needs to see the file
            // this very function just wrote.
            const kaarne::Build::BuildProfile build_profile = kaarne::Build::resolve_build_profile(worktree_path);
            if (auto launchers = write_build_launchers(worktree_path, build_profile, worktree_build_dir(worktree_path)); !launchers)
            {
                failures.push_back("build launchers: " + launchers.error().message);
            }
            else if (auto launchers_excluded = ensure_launcher_exclude_patterns(worktree_path); !launchers_excluded)
            {
                failures.push_back("info/exclude: " + launchers_excluded.error().message);
            }
        }

        // off Windows the `build` link is a symlink,
        // which git reports as an untracked FILE (`?? build`) -- an NTFS
        // junction never shows up there. Hide exactly that entry, anchored
        // and without a trailing slash (a `build/` pattern only matches a
        // directory, and git does not treat a symlink as one). Only when
        // `build` really is a symlink: a junction (std::filesystem reports
        // it as a junction, not a symlink) or a repo's own real build/
        // directory never gets the pattern, so Windows provisioning writes
        // exactly what it did before.
        if (std::error_code symlink_ec; std::filesystem::is_symlink(worktree_path / "build", symlink_ec) && !symlink_ec)
        {
            if (auto excluded_link = ensure_info_exclude_pattern(worktree_path, "/build"); !excluded_link)
            {
                failures.push_back("info/exclude: " + excluded_link.error().message);
            }
        }

        // daemon-side
        // enforcement alongside the launcher scripts' own check above -- a
        // worktree provisioning pass is a "before any build happens here"
        // moment from Kaarne's own side too, not only the generated
        // script's, and covers a session that never runs kaarne-build.bat/
        // .sh at all. Only fires when the resolved binary IS Kaarne's own
        // fork (never for a stock sccache -- see ensure_kaarne_sccache_
        // server's own doc comment); best-effort and non-fatal like every
        // other sccache call in this function, never routed into
        // `failures`. `kaarne_sccache_basedir_globs()` is what makes this
        // call also self-heal a wrong/absent Base directories config, not
        // just a wrong binary identity.
        if (const std::optional<std::filesystem::path> resolved_sccache = resolve_sccache_executable();
            resolved_sccache.has_value() && std::filesystem::absolute(*resolved_sccache).lexically_normal() ==
                                                 std::filesystem::absolute(kaarne_sccache_fork_path(cache_root())).lexically_normal())
        {
            (void)ensure_kaarne_sccache_server(*resolved_sccache, kaarne_sccache_server_port(), cache_root(), kaarne_sccache_basedir_globs());
        }

        if (!failures.empty())
        {
            std::string message = "provision_worktree: ";
            for (const auto& failure : failures)
            {
                message += failure;
                message += "; ";
            }
            return std::unexpected(Error{.code = 0, .message = message});
        }
        return {};
    }

    namespace
    {
        // Safety: refresh_worktree_presets
        // below (defined further down this file) reads, diffs, and
        // rewrites both CMakeUserPresets.json and (via drop_stale_
        // compiler_flags_cache_entries just below) the build dir's own
        // CMakeCache.txt for one worktree. It is called from FOUR
        // independent call sites (ApiRoutes.cpp's launch, interrupt-
        // respawn, and resume-restart handlers; ToolsOrchestrator.cpp's
        // launch handler) that all deliberately drop the dispatch mutex
        // first (UnlockForSlowIo) so a slow refresh never blocks unrelated
        // dispatch traffic. That is fine as long as at most one refresh
        // for a given worktree is ever in flight — but nothing previously
        // serialized two concurrent events on the SAME worktree (a launch
        // racing a respawn, or two rapid resumes): both could see the
        // "differs, needs write" diff at once, both used to build a
        // FIXED-name sibling temp file, and interleaving writes from two
        // callers into that one shared temp file could let the winning
        // rename land a torn, half-written file over CMakeCache.txt or
        // CMakeUserPresets.json.
        //
        // Fixed two ways, together:
        //   (1) refresh_worktree_presets_mutex() below is a single
        //       process-wide std::mutex that refresh_worktree_presets
        //       holds for its ENTIRE body — the whole read/diff/write/
        //       strip sequence, end to end, via one RAII lock_guard taken
        //       as its first statement, so every return path (including
        //       the no-op arms) releases it automatically. A single
        //       global mutex (rather than a per-canonical-worktree-path
        //       lock map) was chosen deliberately: refresh_worktree_
        //       presets only ever runs on the launch/resume/respawn path,
        //       never in a hot loop, so serializing across DIFFERENT
        //       worktrees too costs nothing observable, and it sidesteps
        //       every lifetime question a lock map keyed by canonical
        //       path would raise (path-canonicalization edge cases, an
        //       ever-growing map of per-path mutexes with no eviction).
        //       Every one of the four call sites runs this function on
        //       its own ordinary request-handling thread with no other
        //       lock held (dispatch mutex already dropped by
        //       UnlockForSlowIo before the call), so blocking here cannot
        //       deadlock against the dispatch mutex or anything else this
        //       function itself acquires.
        //   (2) make_unique_kaarne_tmp_path() below gives every temp file
        //       a name that is unique per CALL, not just per target file
        //       — defense in depth independent of (1), so even a future
        //       call site that reused this read/diff/write pattern
        //       without going through refresh_worktree_presets_mutex()
        //       could never collide with another in-flight call's own
        //       temp file.
        std::mutex& refresh_worktree_presets_mutex()
        {
            static std::mutex mutex;
            return mutex;
        }

        // Builds `<real file name>.kaarne-tmp-<pid>-<seq>` next to
        // `real_path`, where `<seq>` is a process-lifetime monotonic
        // counter — unique per call, independent of the process-wide
        // serialization refresh_worktree_presets_mutex() above already
        // provides. This also makes a temp file orphaned by a crash or a
        // PID-targeted kill mid-write trivially inert rather than a
        // correctness risk: CMake's own cache loader only ever reads a
        // file literally named `CMakeCache.txt`, and `cmake --preset`
        // only ever reads `CMakeUserPresets.json` itself — neither ever
        // opens a `.kaarne-tmp-*` sibling, so a stale one left behind by a
        // killed process is just harmless clutter in the build dir /
        // worktree root, never something a later configure or build step
        // picks up. Nothing currently deletes an orphaned one after the
        // fact; it sits there until the build dir or worktree itself is
        // cleaned.
        [[nodiscard]] std::filesystem::path make_unique_kaarne_tmp_path(const std::filesystem::path& real_path)
        {
            static std::atomic<std::uint64_t> counter{0};
#ifdef _WIN32
            const unsigned long pid = ::GetCurrentProcessId();
#else
            const long pid = static_cast<long>(::getpid());
#endif
            const std::uint64_t seq = counter.fetch_add(1, std::memory_order_relaxed);
            std::ostringstream name;
            name << real_path.filename().string() << ".kaarne-tmp-" << pid << "-" << seq;
            return real_path.parent_path() / name.str();
        }
    } // namespace

    namespace
    {
        // Rewriting
        // CMakeUserPresets.json (refresh_worktree_presets below) changes
        // CMAKE_CXX_FLAGS_INIT/CMAKE_C_FLAGS_INIT, but for a build dir that
        // was already configured at least once BEFORE the rewrite, that
        // change alone does nothing — CMake's own Windows-MSVC platform
        // module (CMakeCXXInformation.cmake) only ever seeds the REAL
        // CMAKE_CXX_FLAGS/CMAKE_C_FLAGS cache variable from the `_INIT`
        // value via a plain `set(... CACHE STRING ...)`, no FORCE, which is
        // a silent no-op once that cache entry already exists. So
        // CMakeCache.txt can carry the freshly-refreshed CMAKE_CXX_FLAGS_INIT
        // value while CMAKE_CXX_FLAGS — what build.ninja's compile rules
        // actually reference — is still the OLD shared-empty /d1trimfile
        // replacement from the build dir's original configure.
        //
        // `_INIT` is kept as the delivery mechanism (see the giant comment
        // above `trim_flags` in build_cmake_user_presets_content for why
        // forcing CMAKE_CXX_FLAGS/CMAKE_C_FLAGS directly in `cacheVariables`
        // would silently drop MSVC's own /EHsc /DWIN32 /D_WINDOWS defaults
        // that Windows-MSVC.cmake otherwise appends into `_INIT` itself).
        // So the
        // fix lives here instead, as the least invasive option that keeps
        // `_INIT` as the only writer of MSVC's own baseline flags: whenever
        // refresh_worktree_presets actually rewrites the preset, also strip
        // the STALE `CMAKE_CXX_FLAGS`/`CMAKE_C_FLAGS` entries (exact cache-
        // variable-name match, colon-terminated — NEVER the `_INIT` names,
        // which are a different cache entry and must survive untouched,
        // since they're exactly what the next reconfigure needs to re-seed
        // from) straight out of the build dir's own CMakeCache.txt,
        // textually — an "equivalent textual edit" to `cmake -U
        // CMAKE_CXX_FLAGS -U CMAKE_C_FLAGS <build dir>` without spawning a
        // subprocess or needing to know the cmake executable's path. The
        // `cmake --preset` reconfigure that always follows a launch/resume
        // (kaarne-build.bat's own configure step) then finds no existing
        // entry for either name and genuinely re-seeds both from the
        // freshly-rewritten `_INIT` value, instead of leaving them frozen
        // at whatever an earlier configure baked in.
        //
        // A missing/unconfigured build dir (no CMakeCache.txt yet) is a
        // silent no-op — its first-ever configure seeds correctly on its
        // own, nothing stale to strip. Returns whether anything was
        // actually removed, purely for the caller's own logging.
        [[nodiscard]] bool drop_stale_compiler_flags_cache_entries(const std::filesystem::path& build_dir)
        {
            const std::filesystem::path cache_path = build_dir / "CMakeCache.txt";
            std::error_code exists_ec;
            if (!std::filesystem::exists(cache_path, exists_ec) || exists_ec)
            {
                return false;
            }

            std::ifstream in(cache_path, std::ios::binary);
            if (!in)
            {
                return false;
            }
            std::vector<std::string> lines;
            {
                std::string line;
                while (std::getline(in, line))
                {
                    lines.push_back(line);
                }
            }
            in.close();

            // Exact cache-variable-name match, colon-terminated: a
            // CMakeCache.txt entry line looks like `NAME:TYPE=VALUE`, so
            // matching on `"CMAKE_CXX_FLAGS:"` (with the trailing colon)
            // can never accidentally match `"CMAKE_CXX_FLAGS_INIT:..."` —
            // that's a different, longer name that happens to share a
            // prefix, and must be left completely untouched.
            static const std::array<std::string, 2> kStaleKeys{"CMAKE_CXX_FLAGS:", "CMAKE_C_FLAGS:"};

            std::vector<std::string> kept;
            kept.reserve(lines.size());
            bool removed_any = false;
            for (const auto& line : lines)
            {
                const bool is_stale_entry = std::any_of(
                    kStaleKeys.begin(), kStaleKeys.end(), [&](const std::string& key) { return line.rfind(key, 0) == 0; });
                if (is_stale_entry)
                {
                    removed_any = true;
                    // Best-effort cosmetic: drop the entry's own preceding
                    // "//help text" comment line too, if that's what's
                    // immediately above it in the output built so far. Not
                    // required for correctness — an orphaned "//" comment
                    // with no following entry is harmless to CMake's own
                    // cache-file parser — just keeps the file tidy.
                    if (!kept.empty() && kept.back().rfind("//", 0) == 0)
                    {
                        kept.pop_back();
                    }
                    continue;
                }
                kept.push_back(line);
            }

            if (!removed_any)
            {
                return false;
            }

            // Write to a sibling temp file first, then
            // std::filesystem::rename it over the real CMakeCache.txt,
            // instead of truncating the real file in place. An in-place
            // truncate leaves a window (between the truncate and the
            // last successful write) where a reader — CMake's own
            // configure step racing this call, or a crash/kill mid-write
            // — would see a PARTIAL cache file; a rename is atomic on
            // both NTFS and POSIX filesystems, so any reader always sees
            // either the complete old file or the complete new one, never
            // a torn write. On any failure (open, write, or rename) the
            // temp file is best-effort removed and the REAL CMakeCache.txt
            // is left completely untouched — a failed rename never leaves
            // the cache half-edited, only the original, unmodified file.
            //
            // Two guarantees, precisely: (1) this whole function only
            // ever runs from inside refresh_worktree_presets, which holds
            // refresh_worktree_presets_mutex() (above) for its entire
            // body, so at most one call anywhere in this process is ever
            // reading/diffing/writing a given worktree's CMakeCache.txt
            // (or any other worktree's) at a time — no two concurrent
            // callers can ever be racing to write this SAME temp path
            // in the first place. (2) independent of that, the temp
            // path itself is unique per call (make_unique_kaarne_tmp_path,
            // above: `<pid>-<monotonic counter>` suffix), so even a
            // hypothetical future caller of this helper that did NOT go
            // through the mutex could not collide with another in-flight
            // call's temp file. A `.kaarne-tmp-*` left behind by a crash
            // or a PID-targeted kill mid-write is inert, not a hazard:
            // CMake's own cache loader only ever opens a file literally
            // named `CMakeCache.txt`, never a `.kaarne-tmp-*` sibling, so
            // a stale one is harmless clutter until the build dir is
            // cleaned — never mistaken for a real cache file.
            const std::filesystem::path tmp_path = make_unique_kaarne_tmp_path(cache_path);
            {
                std::ofstream out(tmp_path, std::ios::trunc | std::ios::binary);
                if (!out)
                {
                    return false;
                }
                for (const auto& line : kept)
                {
                    out << line << "\n";
                }
                if (!out)
                {
                    std::error_code remove_ec;
                    std::filesystem::remove(tmp_path, remove_ec);
                    return false;
                }
            }
            std::error_code rename_ec;
            std::filesystem::rename(tmp_path, cache_path, rename_ec);
            if (rename_ec)
            {
                std::error_code remove_ec;
                std::filesystem::remove(tmp_path, remove_ec);
                return false;
            }
            return true;
        }
    } // namespace

    // Safety: refresh_
    // worktree_presets below (and its four launch/resume/respawn call
    // sites in ToolsOrchestrator.cpp/ApiRoutes.cpp) used to run
    // unconditionally on whatever `working_dir` a session happened to
    // carry. A session launched WITHOUT `worktree:true` has
    // `working_dir` = the CALLER's own working directory — for an
    // ordinary launch into the primary checkout, that is the user's
    // real `C:\Projects\app`. Rewriting THAT directory's own
    // CMakeUserPresets.json (and, via drop_stale_compiler_flags_
    // cache_entries above, stripping cache entries straight out of
    // its real `build\CMakeCache.txt` — worktree_build_dir honors an
    // existing plain `build` directory as-is, see that function's own
    // comment) would silently corrupt the user's own CLion-
    // configured build the very first time an ordinary, non-worktree
    // launch or resume happened to pass through this code. Every test
    // below runs against scratch fixtures only.
    //
    // This is the positive test that must pass before
    // refresh_worktree_presets touches anything at all:
    //   (a) `worktree_path/.git` is a regular FILE whose content
    //       starts with "gitdir:" — the same linked-worktree
    //       signature is_linked_worktree_checkout (below) already
    //       draws: a PRIMARY checkout's `.git` is always a
    //       DIRECTORY, never this; AND
    //   (b) the canonical `worktree_path` is a descendant of the
    //       resolved worktrees root (central_worktrees_root() —
    //       RootsConfig's own resolver, the exact root
    //       create_worktree itself always creates a Kaarne-
    //       provisioned worktree under).
    // Both must hold: (a) alone would still let through some OTHER
    // linked worktree the operator created by hand outside Kaarne's
    // own root (write_build_presets_for_checkout's own comment,
    // below, documents that exact "some other linked worktree" case
    // and refuses it too); (b) alone is kept as a real, independent
    // check rather than trusting the `.git` shape alone. Either
    // check failing returns `false` (a plain no-op, same contract as
    // every other "nothing to refresh" arm below) without opening,
    // reading, or writing anything under `worktree_path`.
    //
    // Declared in Worktree.hpp rather than kept in this file's own
    // anonymous namespace: HttpServer.cpp's boot-time daemon-sidecar backfill
    // needs this exact same positive check before writing a live bearer
    // credential into a worktree directory, rather than duplicating it.
    bool is_kaarne_provisioned_linked_worktree(const std::filesystem::path& worktree_path)
    {
        std::error_code git_ec;
        const std::filesystem::path git_entry = worktree_path / ".git";
        if (!std::filesystem::is_regular_file(git_entry, git_ec) || git_ec)
        {
            return false; // no `.git` FILE here -- either missing, or a directory (a primary checkout)
        }

        std::ifstream in(git_entry, std::ios::binary);
        if (!in)
        {
            return false;
        }
        std::string first_line;
        std::getline(in, first_line);
        while (!first_line.empty() && (first_line.back() == '\r' || first_line.back() == '\n'))
        {
            first_line.pop_back();
        }
        if (!first_line.starts_with("gitdir:"))
        {
            return false; // a `.git` file that isn't the linked-worktree pointer shape
        }

        return resolves_under(central_worktrees_root(), worktree_path);
    }

    // provision_worktree
    // above (and write_build_presets_for_checkout below) call write_cmake_
    // user_presets exactly ONCE, at worktree/checkout CREATION time; an
    // already-provisioned worktree's CMakeUserPresets.json is never
    // touched again after that, so a worktree created before a change to
    // the /d1trimfile replacement text keeps its stale
    // replacement forever, with nothing to self-heal it —
    // its own build dir stays cross-worktree-
    // contaminated, because its own presets are
    // never regenerated. This is the self-heal entry point: called (in
    // addition to the three provision_worktree/write_build_presets_for_
    // checkout call sites, which cover CREATION) from every orchestrator
    // launch/resume path that spawns a process into a worktree that may
    // already exist (ToolsOrchestrator.cpp's launch handler,
    // ApiRoutes.cpp's launch/resume/interrupt-respawn handlers) — one
    // call right before spawn, cheap enough to run unconditionally on
    // every one of those (`build_cmake_user_presets_content` is pure
    // in-memory JSON construction, no subprocess, no network).
    //
    // `repo_root` is accepted, not currently read: `worktree_build_dir(
    // worktree_path)` alone is sufficient to resolve the same central_
    // build_dir provision_worktree itself computes for a worktree (it
    // depends only on worktree_path, not repo_root — see its own
    // definition below). Kept in the signature to match provision_
    // worktree's own (repo_root, worktree_path, ...) shape and leave room
    // for a future ownership/identity check (e.g. refusing a worktree_path
    // that doesn't actually belong to repo_root) without another
    // signature change across every call site.
    //
    // Idempotent: generates the exact content write_cmake_user_presets
    // would write, diffs it against whatever bytes are already at
    // `<worktree_path>/CMakeUserPresets.json`, and returns `false` (no
    // write, file mtime untouched) when they already match — a stale
    // preset's rewrite (returns `true`) changes CMAKE_CXX_FLAGS_INIT et
    // al, which CMake's own `--preset` reconfigure picks up automatically
    // on the NEXT build (a changed cache-
    // seeding flag forces `cmake`'s generate step to re-run before
    // `ninja` does any compiling) — no separate "force reconfigure" step
    // needed here. A missing `CMakeUserPresets.json` (a worktree that
    // predates provisioning ever writing one, or one that was deleted) is
    // treated as "differs from nothing" — always regenerated, same as a
    // stale one.
    std::expected<bool, Error> refresh_worktree_presets(
        const std::filesystem::path& worktree_path, const std::filesystem::path& repo_root)
    {
        (void)repo_root; // see header comment on this function

        // Held for this entire
        // function's lifetime (every return below, including the no-op
        // arms, releases it via RAII) — see refresh_worktree_presets_
        // mutex()'s own comment (above drop_stale_compiler_flags_cache_
        // entries) for why this is a single process-wide mutex rather
        // than a per-worktree-path lock map, and what race it
        // closes: two concurrent callers racing to read/diff/write the
        // SAME worktree's CMakeUserPresets.json/CMakeCache.txt at once.
        const std::lock_guard<std::mutex> refresh_lock(refresh_worktree_presets_mutex());

        // The first
        // thing this function does after taking the lock above -- before
        // any existence check, any file open, or any write -- see
        // is_kaarne_provisioned_linked_worktree's own header comment above
        // for the two-part test and the hazard it closes. A
        // `worktree_path` that fails this is left completely untouched.
        if (!is_kaarne_provisioned_linked_worktree(worktree_path))
        {
            std::cerr << "[kaarne] refresh_worktree_presets: no-op -- " << utf8_string(worktree_path)
                      << " is not a Kaarne-provisioned linked worktree (no `gitdir:` .git file under "
                      << utf8_string(central_worktrees_root())
                      << ") -- leaving it, its CMakeUserPresets.json and its build dir untouched "
                         "(gate integrity safety check)"
                      << std::endl;
            return false;
        }

        std::error_code exists_ec;
        if (!std::filesystem::exists(worktree_path, exists_ec) || exists_ec)
        {
            // Nothing to refresh -- not an error: a caller that passes a
            // working_dir with no worktree at all (the common case, most
            // launches aren't worktree:true) must be a silent no-op, same
            // as the "absent optional file is a degraded install, not a
            // broken one" convention provision_worktree's own manifest
            // loop already follows.
            return false;
        }

        // This function is the one
        // hook every launch/resume/interrupt-respawn into an EXISTING
        // worktree already passes through (provision_worktree runs only at
        // creation, when the git-excluded `.claude/settings.json` is
        // always absent and simply copied). So the manifest's
        // `refresh_when_source_differs` entries are re-synced here too,
        // AFTER the linked-worktree safety check above (the primary is
        // never written). The source is resolved from the worktree itself
        // (`--git-common-dir`'s parent), never the `repo_root` argument:
        // ApiRoutes' resume/respawn callers pass git_top_level(worktree),
        // which is the worktree, not its primary. Best-effort and silent
        // when nothing changed.
        //
        // A failed refresh is no longer only a stderr
        // line. The presets below are still refreshed, and then this function
        // returns an Error whose message starts with "refresh_worktree_presets:
        // WARNING" and names the file kept: every caller (ApiRoutes' launch,
        // interrupt-respawn and resume-restart, ToolsOrchestrator's launch)
        // writes that error to the daemon's lifecycle/tools log and never
        // fails the launch on it.
        std::vector<std::string> settings_warnings;
        {
            const std::filesystem::path source_root = resolve_canonical_repo_root(worktree_path);
            for (const auto& entry : provisioning_manifest())
            {
                if (entry.refresh_when_source_differs)
                {
                    if (auto warning = log_source_refresh("refresh_worktree_presets", source_root, worktree_path, entry.relative_path,
                            refresh_from_source_if_different(source_root, worktree_path, entry.relative_path)))
                    {
                        settings_warnings.push_back(std::move(*warning));
                    }
                }
            }
        }
        const auto with_settings_warnings = [&settings_warnings](std::expected<bool, Error> presets) -> std::expected<bool, Error> {
            if (settings_warnings.empty())
            {
                return presets;
            }
            std::string message = "refresh_worktree_presets:";
            for (const auto& warning : settings_warnings)
            {
                message += " " + warning + ";";
            }
            message += presets ? (*presets ? " CMakeUserPresets.json regenerated" : " CMakeUserPresets.json already current")
                               : " CMakeUserPresets.json: " + presets.error().message;
            return std::unexpected(Error{.code = 0, .message = message});
        };

        // Every launch/resume calls this BEFORE the build-link
        // heal, and the binaryDir written here is read long after it -- so a
        // link left behind by a moved build root is re-pointed now. A failure
        // is the heal's to report; the path written is the healed one either way.
        (void)repoint_stale_build_link(worktree_path);
        const std::filesystem::path central_build_dir = healed_worktree_build_dir(worktree_path);
        auto content = build_cmake_user_presets_content(
            worktree_path, central_build_dir, cache_root(), resolve_sccache_executable(),
            /*log_sccache_resolution=*/false);
        if (!content)
        {
            return with_settings_warnings(std::unexpected(content.error()));
        }

        const std::filesystem::path presets_path = worktree_path / "CMakeUserPresets.json";
        std::error_code stat_ec;
        const bool presets_existed = std::filesystem::exists(presets_path, stat_ec) && !stat_ec;
        std::string existing_content;
        if (presets_existed)
        {
            std::ifstream in(presets_path, std::ios::binary);
            if (in)
            {
                std::ostringstream buffer;
                buffer << in.rdbuf();
                existing_content = buffer.str();
            }
        }

        if (presets_existed && existing_content == *content)
        {
            return with_settings_warnings(false); // already current -- no write, mtime untouched
        }

        // Same atomic write-temp-
        // then-rename treatment drop_stale_compiler_flags_cache_entries
        // already gives CMakeCache.txt, and for the same reason -- an
        // in-place truncate leaves a window where a reader (a `cmake
        // --preset` reconfigure racing this call) could see a partial
        // CMakeUserPresets.json. refresh_worktree_presets_mutex() (held
        // for this whole function, see above) already rules out two
        // Kaarne callers racing each other on the SAME worktree; the
        // unique temp name (make_unique_kaarne_tmp_path) is defense in
        // depth on top of that, same as for CMakeCache.txt above. On any
        // failure (open, write, or rename) the temp file is best-effort
        // removed and the real CMakeUserPresets.json is left untouched.
        const std::filesystem::path tmp_presets_path = make_unique_kaarne_tmp_path(presets_path);
        {
            std::ofstream out(tmp_presets_path, std::ios::trunc | std::ios::binary);
            if (!out)
            {
                return with_settings_warnings(std::unexpected(Error{
                    .code = 0,
                    .message = "refresh_worktree_presets: could not open CMakeUserPresets.json temp file for writing"}));
            }
            out << *content;
            if (!out)
            {
                std::error_code remove_ec;
                std::filesystem::remove(tmp_presets_path, remove_ec);
                return with_settings_warnings(std::unexpected(Error{.code = 0, .message = "refresh_worktree_presets: write failed"}));
            }
        }
        std::error_code presets_rename_ec;
        std::filesystem::rename(tmp_presets_path, presets_path, presets_rename_ec);
        if (presets_rename_ec)
        {
            std::error_code remove_ec;
            std::filesystem::remove(tmp_presets_path, remove_ec);
            return with_settings_warnings(std::unexpected(Error{.code = 0, .message = "refresh_worktree_presets: rename failed"}));
        }
        std::cerr << "[kaarne] refresh_worktree_presets: regenerated stale CMakeUserPresets.json at " << utf8_string(presets_path)
                  << " (this worktree was provisioned before the /d1trimfile worktree-unique "
                     "fix landed, or its presets otherwise drifted)"
                  << std::endl;

        // The preset
        // rewrite above changes CMAKE_CXX_FLAGS_INIT/CMAKE_C_FLAGS_INIT on
        // disk, but that alone does not reach a build dir that was already
        // configured before this call — see drop_stale_compiler_flags_
        // cache_entries' own header comment for the CMake mechanics.
        // Best-effort, like every other step in
        // this function: a failure to strip stale entries here still
        // leaves the preset itself correctly refreshed, and is logged, not
        // propagated as an error.
        if (drop_stale_compiler_flags_cache_entries(central_build_dir))
        {
            std::cerr << "[kaarne] refresh_worktree_presets: dropped stale CMAKE_CXX_FLAGS/CMAKE_C_FLAGS cache entries from "
                      << utf8_string(central_build_dir / "CMakeCache.txt")
                      << " so the next `cmake --preset` reconfigure re-seeds them from the refreshed _INIT value "
                         "(gate integrity)"
                      << std::endl;
        }

        return with_settings_warnings(true);
    }

    namespace
    {
        // The general "is repo_root a
        // LINKED worktree at all" signal write_build_presets_for_checkout
        // guards on: a primary checkout's `.git` is always a real
        // directory; a linked worktree's `.git` is a plain FILE holding a
        // `gitdir: <path>` pointer into the main repo's own `.git/
        // worktrees/<name>` — the same distinction `git` itself draws.
        // std::filesystem::is_regular_file (not std::filesystem::exists)
        // deliberately: a repo_root with no `.git` at all (not a git
        // checkout, or one BuildProfile::None already refused above)
        // is_regular_file's `false` return is exactly "not a linked
        // worktree", never a false positive.
        [[nodiscard]] bool is_linked_worktree_checkout(const std::filesystem::path& repo_root)
        {
            std::error_code ec;
            return std::filesystem::is_regular_file(repo_root / ".git", ec) && !ec;
        }

        // Resolves the checkout's MAIN repository root
        // (never the linked worktree's own path) so repo_worktree_subdir_
        // name can be handed a path whose filename() is the real repo
        // name (e.g. "kaarne"), not a worktree session directory (or "."
        // unresolved down to the generic "repo" fallback).
        // `git rev-parse --path-format=absolute --git-common-dir` is
        // git's own direct answer ("the .git directory the whole repo,
        // worktrees included, actually shares") — its parent_path() IS
        // the main repository root by construction, same reasoning as
        // is_linked_worktree_checkout's own `.git`-file signature above.
        // Falls back to `git worktree list --porcelain`'s FIRST entry
        // (git's own documented ordering: the main worktree is always
        // listed first) only if that call fails outright — a defensive
        // second path, not the common case.
        [[nodiscard]] std::expected<std::filesystem::path, Error> resolve_main_repo_root_uncached(const std::filesystem::path& repo_root)
        {
            if (auto common_dir = run_git(repo_root, {"rev-parse", "--path-format=absolute", "--git-common-dir"});
                common_dir && common_dir->first == 0)
            {
                std::string output = common_dir->second;
                while (!output.empty() && (output.back() == '\n' || output.back() == '\r'))
                {
                    output.pop_back();
                }
                if (!output.empty())
                {
                    const std::filesystem::path main_root = path_from_utf8(output).parent_path();
                    if (!main_root.empty())
                    {
                        return main_root;
                    }
                }
            }

            auto listed = run_git(repo_root, {"worktree", "list", "--porcelain"});
            if (!listed || listed->first != 0)
            {
                return std::unexpected(Error{
                    .code = 0,
                    .message = "resolve_main_repo_root: could not resolve the main repository for " + utf8_string(repo_root)});
            }
            std::istringstream stream(listed->second);
            std::string first_line;
            std::getline(stream, first_line);
            while (!first_line.empty() && first_line.back() == '\r')
            {
                first_line.pop_back();
            }
            const std::string prefix = "worktree ";
            if (first_line.starts_with(prefix))
            {
                return path_from_utf8(first_line.substr(prefix.size()));
            }
            return std::unexpected(Error{
                .code = 0,
                .message = "resolve_main_repo_root: unexpected `git worktree list --porcelain` output for " + utf8_string(repo_root)});
        }

        // resolve_main_repo_root behind a
        // per-path cache (kMainRepoRootCacheTtl, Worktree.hpp). Only a
        // SUCCESS is cached, and only when the filesystem shows a real
        // `.git` entry for the path; every hit re-checks that entry's
        // identity (which `.git` governs the path, and its mtime), so a
        // removed/recreated worktree, a `git init` or a rewritten `.git`
        // file is a miss, never a stale answer. The mutex is a leaf: never
        // held across git, IO beyond the stat, or any other lock.
        struct MainRepoRootCacheEntry
        {
            std::filesystem::path main_root;
            std::string dot_git_key;
            std::filesystem::file_time_type dot_git_mtime{};
            std::chrono::steady_clock::time_point at;
        };

        std::mutex& main_repo_root_cache_mutex()
        {
            static std::mutex mutex;
            return mutex;
        }

        std::unordered_map<std::string, MainRepoRootCacheEntry>& main_repo_root_cache()
        {
            static std::unordered_map<std::string, MainRepoRootCacheEntry> cache;
            return cache;
        }

        struct DotGitIdentity
        {
            std::string key; // normalize_for_join of the governing `.git` entry; "" = none found
            std::filesystem::file_time_type mtime{};
        };

        [[nodiscard]] DotGitIdentity dot_git_identity(const std::filesystem::path& path)
        {
            const std::filesystem::path dot_git = locate_dot_git(path);
            if (dot_git.empty())
            {
                return {};
            }
            std::error_code ec;
            const auto mtime = std::filesystem::last_write_time(dot_git, ec);
            if (ec)
            {
                return {};
            }
            return DotGitIdentity{.key = normalize_for_join(dot_git), .mtime = mtime};
        }

        [[nodiscard]] std::expected<std::filesystem::path, Error> resolve_main_repo_root(const std::filesystem::path& repo_root)
        {
            const std::string key = normalize_for_join(repo_root);
            const DotGitIdentity identity = dot_git_identity(repo_root);
            const auto now = std::chrono::steady_clock::now();
            if (!identity.key.empty())
            {
                const std::lock_guard lock(main_repo_root_cache_mutex());
                auto& cache = main_repo_root_cache();
                if (auto found = cache.find(key); found != cache.end())
                {
                    if (now - found->second.at < kMainRepoRootCacheTtl && found->second.dot_git_key == identity.key &&
                        found->second.dot_git_mtime == identity.mtime)
                    {
                        return found->second.main_root;
                    }
                    cache.erase(found);
                }
            }
            auto resolved = resolve_main_repo_root_uncached(repo_root);
            if (resolved && !identity.key.empty())
            {
                const std::lock_guard lock(main_repo_root_cache_mutex());
                main_repo_root_cache()[key] =
                    MainRepoRootCacheEntry{.main_root = *resolved, .dot_git_key = identity.key, .dot_git_mtime = identity.mtime, .at = now};
            }
            return resolved;
        }
    } // namespace

    void clear_main_repo_root_cache()
    {
        const std::lock_guard lock(main_repo_root_cache_mutex());
        main_repo_root_cache().clear();
    }

    std::vector<std::filesystem::path> unique_repo_roots_by_common_dir(const std::vector<std::filesystem::path>& repo_roots)
    {
        struct Group
        {
            std::string primary_key; // normalize_for_join of the primary checkout ("" = unknown)
            std::filesystem::path representative;
            bool representative_is_primary = false;
        };
        std::vector<std::string> order;
        std::unordered_map<std::string, Group> groups;
        for (const auto& root : repo_roots)
        {
            const std::filesystem::path common = git_common_dir_of(root);
            const std::string root_key = normalize_for_join(root);
            const std::string group_key = common.empty() ? "path:" + root_key : "git:" + normalize_for_join(common);
            auto [it, inserted] = groups.try_emplace(group_key);
            Group& group = it->second;
            if (inserted)
            {
                order.push_back(group_key);
                if (!common.empty() && common.filename() == ".git")
                {
                    group.primary_key = normalize_for_join(common.parent_path());
                }
                group.representative = root;
                group.representative_is_primary = !group.primary_key.empty() && root_key == group.primary_key;
                continue;
            }
            if (!group.representative_is_primary && !group.primary_key.empty() && root_key == group.primary_key)
            {
                group.representative = root;
                group.representative_is_primary = true;
            }
        }
        std::vector<std::filesystem::path> unique;
        unique.reserve(order.size());
        for (const auto& key : order)
        {
            unique.push_back(groups.at(key).representative);
        }
        return unique;
    }

    namespace
    {
        // "the same directory" for
        // two spellings of a path -- the filesystem's own identity (8.3 names,
        // case, a junction), falling back to the normalized text when either
        // side cannot be stat'ed.
        [[nodiscard]] bool same_directory(const std::filesystem::path& a, const std::filesystem::path& b)
        {
            std::error_code ec;
            const bool equivalent = std::filesystem::equivalent(a, b, ec);
            return ec ? normalize_for_join(a) == normalize_for_join(b) : equivalent;
        }
    } // namespace

    // See Worktree.hpp. Indexed module repos (src/kaarne, mcp, storage, ...)
    // and a vault folder inside another repo used to be passes of their own:
    // reap_worktrees named the slot after the LEAF, so src/kaarne and
    // the vault folder both re-processed one worktrees slot named after the leaf (the
    // Vault one treating every entry as a stray).
    ReapRepoRootSelection select_reap_repo_roots(const std::vector<std::filesystem::path>& registered)
    {
        struct Kept
        {
            std::string common_key;
            std::string common_text;
            bool is_primary = false;
        };
        ReapRepoRootSelection selection;
        std::vector<Kept> kept; // parallel to selection.roots
        std::unordered_set<std::string> seen_paths;
        for (const auto& root : registered)
        {
            if (root.empty() || !seen_paths.insert(normalize_for_join(root)).second)
            {
                continue; // the same registration twice -- one pass, nothing to report
            }
            std::error_code dir_ec;
            if (!std::filesystem::is_directory(root, dir_ec) || dir_ec)
            {
                selection.skipped.push_back({root, "not a git repository (no such directory)"});
                continue;
            }
            auto out = run_git(root, {"rev-parse", "--path-format=absolute", "--show-toplevel", "--git-common-dir"});
            if (!out)
            {
                selection.skipped.push_back({root, "not a git repository (" + out.error().message + ")"});
                continue;
            }
            std::vector<std::string> lines;
            {
                std::istringstream stream(out->second);
                std::string line;
                while (std::getline(stream, line))
                {
                    while (!line.empty() && (line.back() == '\r' || line.back() == ' '))
                    {
                        line.pop_back();
                    }
                    if (!line.empty())
                    {
                        lines.push_back(std::move(line));
                    }
                }
            }
            if (out->first != 0 || lines.size() != 2)
            {
                std::string detail = lines.empty() ? std::string() : lines.front();
                if (detail.size() > 160)
                {
                    detail.resize(160);
                }
                selection.skipped.push_back({root, "not a git repository or work tree (git rev-parse exit " + std::to_string(out->first)
                        + (detail.empty() ? std::string() : ": " + detail) + ")"});
                continue;
            }
            const std::filesystem::path top_level = path_from_utf8(lines[0]);
            const std::filesystem::path common_dir = path_from_utf8(lines[1]);
            if (!same_directory(root, top_level))
            {
                selection.skipped.push_back({root, "not a git top-level (top-level " + lines[0] + ")"});
                continue;
            }
            Kept candidate{
                .common_key = normalize_for_join(common_dir),
                .common_text = lines[1],
                .is_primary = common_dir.filename() == ".git" && same_directory(top_level, common_dir.parent_path()),
            };
            std::size_t index = 0;
            while (index < kept.size() && kept[index].common_key != candidate.common_key)
            {
                ++index;
            }
            if (index == kept.size())
            {
                selection.roots.push_back(root);
                kept.push_back(std::move(candidate));
                continue;
            }
            if (candidate.is_primary && !kept[index].is_primary)
            {
                // The primary checkout replaces a linked worktree registered before it.
                selection.skipped.push_back({selection.roots[index],
                    "same repository as " + utf8_string(root) + " (git common dir " + candidate.common_text + ")"});
                selection.roots[index] = root;
                kept[index] = std::move(candidate);
                continue;
            }
            selection.skipped.push_back(
                {root, "same repository as " + utf8_string(selection.roots[index]) + " (git common dir " + kept[index].common_text + ")"});
        }
        return selection;
    }

    std::string format_reap_repo_root_skip(const ReapRepoRootSkip& skip)
    {
        return "repo=" + utf8_string(skip.root) + " skipped: " + skip.reason;
    }

    // See
    // this function's own header comment (Worktree.hpp) for the full
    // contract. `resolve_main_repo_root` just above already does the
    // real work (its own `git rev-parse --git-common-dir` resolution is
    // idempotent for a main checkout, correct for a linked worktree
    // either way) — this is a thin public wrapper that degrades to
    // `path_in_repo` unchanged instead of an Error, so every launch call
    // site can call it unconditionally (worktree launch AND plain
    // working_dir launch, git repo AND no-repo scratch dir alike)
    // without adding a new failure mode a caller has to branch on.
    std::filesystem::path resolve_canonical_repo_root(const std::filesystem::path& path_in_repo)
    {
        if (auto main_root = resolve_main_repo_root(path_in_repo); main_root)
        {
            return *main_root;
        }
        return path_in_repo;
    }

    // See this function's own header
    // comment (Worktree.hpp) for the gap it closes and the naming/
    // idempotency contract. Deliberately NOT a thin call into provision_
    // worktree itself: that function's own steps (build/ junction,
    // is_worktree_clean's pathspec exclusions, daemon sidecar, the full
    // provisioning manifest) are all worktree-lifecycle concerns this
    // entry point has no business touching — the primary checkout is not
    // a worktree, has no lifecycle to manage, and must never grow a
    // `build/` junction it didn't have before (an operator's IDE may
    // already have its own `build/` there). Only the two writers + the
    // exclude registration are shared.
    //
    // See the header comment
    // (Worktree.hpp) on `allow_worktree` for the refusal/override
    // contract this function now enforces before any of the above.
    // See the header comment (Worktree.hpp).
    LauncherProfileCheck check_worktree_launcher_profile(const std::filesystem::path& worktree_path)
    {
        LauncherProfileCheck check;
        if (!is_kaarne_provisioned_linked_worktree(worktree_path))
        {
            return check; // NotEligible -- the primary checkout (a `.git` directory) and anything outside the central root
        }
        const auto bat = read_file_bytes(worktree_path / "kaarne-build.bat");
        const auto sh = read_file_bytes(worktree_path / "kaarne-build.sh");
        if (!bat && !sh)
        {
            return check; // nothing to compare; the build tool's own missing-launcher self-heal owns this
        }
        const auto hand_written = [](const std::optional<std::string>& text) {
            return text.has_value() && text->find(kLauncherGeneratedMarkerNext) == std::string::npos;
        };
        if (hand_written(bat) || hand_written(sh))
        {
            return check; // NotEligible -- not ours to overwrite
        }
        // "" = this launcher is missing or records no fingerprint (one
        // generated by an older build); either way it differs from the
        // current value, so the pair is regenerated once.
        const auto recorded_in = [](const std::optional<std::string>& text) {
            const std::string_view tag = kLauncherProfileFingerprintTagNext;
            const auto at = text ? text->find(tag) : std::string::npos;
            if (at == std::string::npos)
            {
                return std::string();
            }
            const auto begin = at + tag.size();
            return text->substr(begin, text->find_first_of("\r\n", begin) - begin);
        };
        const std::string recorded_bat = recorded_in(bat);
        const std::string recorded_sh = recorded_in(sh);
        check.current = launcher_profile_fingerprint(worktree_path);
        check.recorded = recorded_bat != check.current ? recorded_bat : recorded_sh; // the one that differs, for the job log
        if (recorded_bat == check.current && recorded_sh == check.current)
        {
            check.state = LauncherProfileCheck::State::Current;
            return check;
        }
        // A build.json that exists but does not parse makes resolve_build_
        // profile silently fall back to the detected default, so rendering
        // from it would replace a working launcher with a different recipe.
        const std::filesystem::path profile_path = kaarne::project_config_file(worktree_path, "build.json");
        std::error_code exists_ec;
        if (std::filesystem::exists(profile_path, exists_ec) || exists_ec)
        {
            const auto bytes = read_file_bytes(profile_path);
            const nlohmann::json parsed = bytes ? nlohmann::json::parse(*bytes, /*cb=*/nullptr, /*allow_exceptions=*/false)
                                                : nlohmann::json(nlohmann::json::value_t::discarded);
            if (parsed.is_discarded() || !parsed.is_object())
            {
                check.state = LauncherProfileCheck::State::ProfileInvalid;
                return check;
            }
        }
        check.state = LauncherProfileCheck::State::Stale;
        return check;
    }

    std::expected<WorktreeLauncherRender, Error> write_worktree_build_launchers(const std::filesystem::path& worktree_path, bool check_only)
    {
        if (!is_kaarne_provisioned_linked_worktree(worktree_path))
        {
            return std::unexpected(Error{.code = 2,
                .message = utf8_string(worktree_path) + " is not a Kaarne-provisioned linked worktree (no `gitdir:` .git file under " +
                    utf8_string(central_worktrees_root()) + ")"});
        }
        const kaarne::Build::BuildProfile profile = kaarne::Build::resolve_build_profile(worktree_path);
        const std::filesystem::path build_dir = healed_worktree_build_dir(worktree_path);
        const std::string bat = generate_kaarne_build_bat(profile, worktree_path, build_dir);
        const std::string sh = generate_kaarne_build_sh(profile, worktree_path, build_dir);
        const auto on_disk = [](const std::filesystem::path& path) -> std::optional<std::string> {
            std::ifstream in(path, std::ios::binary);
            if (!in)
            {
                return std::nullopt;
            }
            std::stringstream buf;
            buf << in.rdbuf();
            return buf.str();
        };
        WorktreeLauncherRender result{.bat_path = worktree_path / "kaarne-build.bat", .sh_path = worktree_path / "kaarne-build.sh"};
        result.bat_was_current = on_disk(result.bat_path) == bat;
        result.sh_was_current = on_disk(result.sh_path) == sh;
        if (check_only || (result.bat_was_current && result.sh_was_current))
        {
            return result;
        }
        if (auto written = write_build_launchers(worktree_path, profile, build_dir); !written)
        {
            return std::unexpected(written.error());
        }
        if (auto excluded = ensure_launcher_exclude_patterns(worktree_path); !excluded)
        {
            return std::unexpected(excluded.error());
        }
        result.written = true;
        return result;
    }

    std::expected<BuildPresetsResult, Error> write_build_presets_for_checkout(
        const std::filesystem::path& repo_root, const std::string& slug, bool allow_worktree)
    {
        // Refused BEFORE the build-system detection below (and before
        // anything is written): a linked worktree either belongs to the
        // orchestrator (under central_worktrees_root() — provisioning
        // already wrote its presets at creation time, `allow_worktree` or
        // not, since that directory tree is never a legitimate hand-run
        // target) or is some OTHER linked worktree the operator has to
        // explicitly opt into via `allow_worktree` (AdminCli.cpp's own
        // `--allow-worktree`). Either way, `repo_root` here is exactly
        // the path a "repo"/"repo-main" binaryDir would otherwise come
        // from — see this function's own header comment for the full
        // story.
        const bool is_linked_worktree = is_linked_worktree_checkout(repo_root);
        const bool under_worktrees_root = resolves_under(central_worktrees_root(), repo_root);
        if (is_linked_worktree || under_worktrees_root)
        {
            if (under_worktrees_root || !allow_worktree)
            {
                std::string message = utf8_string(repo_root) +
                    " is a linked worktree; presets there are written by provisioning — run this against the primary checkout";
                if (auto main_root = resolve_main_repo_root(repo_root); main_root)
                {
                    message += " " + utf8_string(*main_root);
                }
                return std::unexpected(Error{.code = 2, .message = message});
            }
        }

        // Resolved FIRST, before anything is written: a checkout with no
        // recognized marker (system == None) must leave the checkout
        // untouched — see this function's own header comment on
        // Error::code == 2 being the deliberate signal AdminCli.cpp maps
        // to its own exit 2.
        const kaarne::Build::BuildProfile detected_profile = kaarne::Build::resolve_build_profile(repo_root);
        if (detected_profile.system == kaarne::Build::BuildSystem::None)
        {
            return std::unexpected(Error{
                .code = 2,
                .message = "write_build_presets_for_checkout: no detectable build system at " + utf8_string(repo_root)});
        }

        // A caller-supplied repo_root MAY carry a trailing directory
        // separator (Server::create's own KAARNE_PROJECT_ROOT is exactly
        // this shape in practice: "C:\Projects\app\") — std::filesystem::
        // path::filename() of such a path is EMPTY (the path's last
        // element is the empty component after the trailing separator),
        // which would otherwise send repo_worktree_subdir_name down its
        // own "no usable filename()" whole-path-sanitize fallback and
        // produce a mangled repo_dir_name instead of the obvious "kaarne".
        // Stripped here, at this call site only — repo_worktree_subdir_
        // name itself is shared, already-tested logic left untouched;
        // every path actually WRITTEN below still uses
        // the original, un-stripped `repo_root` (path::operator/ already
        // handles a trailing separator on its LEFT operand correctly, no
        // double-separator or empty-component hazard there).
        // An allowed linked worktree (the refusal above
        // already ruled out every case where this ISN'T explicitly
        // opted into) names itself from the MAIN repository, never its
        // own path: repo_root_for_naming's whole trailing-separator-
        // stripping dance above exists only to recover a real directory
        // name out of repo_root ITSELF, which is precisely the wrong
        // question to ask for a worktree — the right question is "what
        // is the repo actually called", answered by resolve_main_repo_
        // root, not by this checkout's own (session-slug-shaped, or
        // pre-fix literal ".") path.
        std::string repo_dir_name;
        if (allow_worktree && is_linked_worktree)
        {
            auto main_root = resolve_main_repo_root(repo_root);
            if (!main_root)
            {
                return std::unexpected(main_root.error());
            }
            repo_dir_name = repo_worktree_subdir_name(*main_root);
        }
        else
        {
            std::filesystem::path repo_root_for_naming = repo_root;
            while (!repo_root_for_naming.empty() && repo_root_for_naming.filename().empty())
            {
                repo_root_for_naming = repo_root_for_naming.parent_path();
            }
            repo_dir_name = repo_worktree_subdir_name(repo_root_for_naming.empty() ? repo_root : repo_root_for_naming);
        }
        const std::string effective_slug = !slug.empty() ? slug : (repo_dir_name + "-main");
        const std::filesystem::path central_build_dir = build_root() / repo_dir_name / effective_slug;

        std::error_code dir_ec;
        std::filesystem::create_directories(central_build_dir, dir_ec);
        if (dir_ec)
        {
            return std::unexpected(Error{
                .code = 0,
                .message = "write_build_presets_for_checkout: could not create " + utf8_string(central_build_dir) + ": " + dir_ec.message()});
        }

        // The primary checkout's (or an allowed
        // linked worktree's) central build dir -- kind session-build, owned
        // by `repo_root`; label "primary-checkout" so a reader never takes it
        // for a session's. Best-effort, idempotent, never fails this call.
        (void)record_dir_manifest(central_build_dir,
            DirManifestSpec{.kind = DirKind::SessionBuild,
                .made_by = DirMadeBy::Daemon,
                .owner_working_dir = repo_root,
                .repo = repo_dir_name,
                .label = is_linked_worktree ? effective_slug : std::string("primary-checkout")},
            "write_build_presets_for_checkout");

        // The generated kaarne-build.sh's
        // CMake build step is `ninja -C <central_build_dir>` and the
        // profile's configure/test steps name `build` (`-B build`,
        // `build/kaarne_tests`); they meet only because `<checkout>/build`
        // aliases the central dir -- the contract provision_worktree sets
        // up with ensure_worktree_build_link. Without that alias, on Linux
        // `configure` builds a real ./build and `build` finds no
        // build.ninja in the central dir. Same rule as that helper: only
        // when `build` is absent (a real directory or an existing link is
        // never clobbered), plus the anchored `/build` exclude a symlink
        // needs (git lists it as an untracked file). Windows is left
        // exactly as it was (presets_checkout_links_build() is false there).
        if (presets_checkout_links_build())
        {
            const std::filesystem::path link_path = repo_root / "build";
            std::error_code link_ec;
            const auto link_status = std::filesystem::symlink_status(link_path, link_ec);
            if ((link_ec || !std::filesystem::exists(link_status)) && !create_junction(link_path, central_build_dir))
            {
                return std::unexpected(Error{
                    .code = 0,
                    .message = "write_build_presets_for_checkout: could not link " + utf8_string(link_path) + " -> " + utf8_string(central_build_dir)});
            }
            if (std::error_code symlink_ec; std::filesystem::is_symlink(link_path, symlink_ec) && !symlink_ec)
            {
                if (auto excluded_link = ensure_info_exclude_pattern(repo_root, "/build"); !excluded_link)
                {
                    return std::unexpected(excluded_link.error());
                }
            }
        }

        if (auto preset = write_cmake_user_presets(repo_root, central_build_dir, cache_root(), resolve_sccache_executable()); !preset)
        {
            return std::unexpected(preset.error());
        }
        if (auto excluded = ensure_info_exclude_pattern(repo_root, "CMakeUserPresets.json"); !excluded)
        {
            return std::unexpected(excluded.error());
        }

        // Re-resolved AFTER CMakeUserPresets.json is on disk, same as
        // provision_worktree's own launcher step — detect_cmake's "prefer
        // --preset when CMakeUserPresets.json is present" rule needs to
        // see the file just written, not the pre-preset default.
        const kaarne::Build::BuildProfile launcher_profile = kaarne::Build::resolve_build_profile(repo_root);
        if (auto launchers = write_build_launchers(repo_root, launcher_profile, central_build_dir); !launchers)
        {
            return std::unexpected(launchers.error());
        }
        if (auto excluded = ensure_launcher_exclude_patterns(repo_root); !excluded)
        {
            return std::unexpected(excluded.error());
        }

        return BuildPresetsResult{
            .presets_path = repo_root / "CMakeUserPresets.json",
            .launcher_bat_path = repo_root / "kaarne-build.bat",
            .launcher_sh_path = repo_root / "kaarne-build.sh",
            .central_build_dir = central_build_dir,
        };
    }

    std::expected<bool, Error> is_worktree_clean(const std::filesystem::path& worktree_path, const std::string& base_commit)
    {
        if (base_commit.empty())
        {
            // "Unknown" is never "clean" -- see WorktreeInfo::base_commit's
            // own comment. Not an Error: the caller (a listing route, a
            // cleanup gate) has a perfectly good question to ask, this
            // function just can't honestly answer "yes" to it.
            return false;
        }

        // Excludes the provisioning manifest's own paths (.mcp.json,
        // .claude/settings.json, and friends — provisioning_manifest()
        // above, the SAME list provision_worktree writes from) from the
        // dirtiness check via git pathspec magic. Without this, EVERY
        // freshly created-and-provisioned worktree would show up dirty
        // from its very first moment (those files are untracked-by-
        // design — see provision_worktree's own header comment — so
        // `git status --porcelain` always lists them), which would make
        // the rule "a worktree with no changes is removed on session
        // end" never actually apply to anything: provisioning
        // infrastructure Kaarne itself planted is not the agent's own
        // work, and must not be what a "changes" check is measuring.
        // Reusing provisioning_manifest() here (rather than a second,
        // hand-maintained list) keeps the two in lockstep automatically
        // if that manifest ever grows another entry.
        // fsmonitor forced off, the same
        // rule count_uncommitted_paths (below) already applies -- this runs
        // for every tracked worktree from the board's route, and a repo
        // with core.fsmonitor=true would otherwise start one watcher
        // daemon per worktree (the fsmonitor pile-up).
        // Output-neutral: fsmonitor is only ever a speed-up.
        std::vector<std::string> status_args{"-c", "core.fsmonitor=false", "status", "--porcelain", "--", "."};
        for (const auto& entry : provisioning_manifest())
        {
            status_args.push_back(":!" + entry.relative_path);
        }

        // build/ (worktree_build_dir — the
        // ONE place that's resolved today, see its own header comment)
        // is ALSO excluded here, same reasoning as the provisioning
        // manifest just above — it is Kaarne-planted, regenerable
        // infrastructure, never the agent's own work, and a repo that
        // doesn't happen to .gitignore it would otherwise look dirty
        // forever the instant anything has ever been built in it, which
        // is exactly the kind of stuck-dirty-forever case the build-dir
        // census flags (build dirs remaining despite "unchanged worktree
        // removed on session end" already running).
        // Computed via std::filesystem::relative so this stays correct
        // even when worktree_build_dir is repointed to a location
        // OUTSIDE the worktree entirely — excluding a path that isn't
        // under `worktree_path` at all is a harmless no-op pathspec, not
        // a bug.
        std::error_code build_relative_ec;
        const std::filesystem::path build_relative_path =
            std::filesystem::relative(worktree_build_dir(worktree_path), worktree_path, build_relative_ec);
        if (!build_relative_ec)
        {
            const std::string build_relative = utf8_string(build_relative_path);
            if (!build_relative.empty() && !build_relative.starts_with(".."))
            {
                status_args.push_back(":!" + build_relative);
            }
            else if (is_reparse_point(worktree_path / "build"))
            {
                // worktree_build_dir
                // resolves THROUGH the junction to the central dir (outside
                // the worktree, so nothing above excludes it) -- but the
                // junction ENTRY itself, `<wt>/build`, is a Kaarne-planted
                // untracked path in the checkout that a repo without a
                // `build/` .gitignore line (or whose dir-only pattern
                // doesn't match a link) reports as `?? build`. The reap used
                // to unlink the junction BEFORE asking this, which hid that;
                // now the junction stays until the worktree is really being
                // removed, so exclude it here like every other Kaarne-planted
                // path.
                status_args.push_back(":!build");
            }
        }

        auto status = run_git(worktree_path, status_args);
        if (!status)
        {
            return std::unexpected(status.error());
        }
        const auto& [status_exit_code, status_output] = *status;
        if (status_exit_code != 0)
        {
            return std::unexpected(Error{.code = status_exit_code, .message = "git status --porcelain failed: " + status_output});
        }
        if (!status_output.empty())
        {
            return false; // uncommitted changes or untracked files beyond provisioning scaffolding -- real work, never auto-remove
        }

        auto ahead = run_git(worktree_path, {"rev-list", base_commit + "..HEAD", "--count"});
        if (!ahead)
        {
            return std::unexpected(ahead.error());
        }
        const auto& [ahead_exit_code, ahead_output] = *ahead;
        if (ahead_exit_code != 0)
        {
            return std::unexpected(Error{.code = ahead_exit_code, .message = "git rev-list failed: " + ahead_output});
        }
        // `--count` prints a single decimal integer plus a trailing
        // newline -- std::stoll from string_view via a temporary is fine
        // here, the output is git's own trusted, well-formed text.
        std::string trimmed = ahead_output;
        while (!trimmed.empty() && (trimmed.back() == '\n' || trimmed.back() == '\r'))
        {
            trimmed.pop_back();
        }
        std::int64_t commits_ahead = 0;
        try
        {
            commits_ahead = std::stoll(trimmed);
        }
        catch (const std::exception&)
        {
            return std::unexpected(Error{.code = 0, .message = "git rev-list --count produced unparseable output: " + ahead_output});
        }
        return commits_ahead == 0;
    }

    // ----------------------------------------------------------------------
    // See
    // Worktree.hpp's own block comment. Lock order: the clean-cache mutex
    // and the scan-slot mutex are both LEAVES -- neither is ever held while
    // spawning git, touching the filesystem, or taking any other lock
    // (dispatch_mutex_, the registry, the DB), and they are never held
    // together.
    // ----------------------------------------------------------------------
    ScopedGitLogLabel::ScopedGitLogLabel(std::string label) : label_(std::move(label)), previous_(std::exchange(t_git_log_label, &label_)) {}

    ScopedGitLogLabel::~ScopedGitLogLabel()
    {
        t_git_log_label = previous_;
    }

    ScopedGitRunnerOverride::ScopedGitRunnerOverride(std::string label, GitRunner runner)
    {
        auto slot = std::make_shared<const GitRunnerOverrideSlot>(GitRunnerOverrideSlot{.label = std::move(label), .runner = std::move(runner)});
        const std::lock_guard lock(git_runner_override_mutex());
        if (git_runner_override())
        {
            throw std::logic_error("ScopedGitRunnerOverride: another override is already installed");
        }
        git_runner_override() = std::move(slot);
    }

    ScopedGitRunnerOverride::~ScopedGitRunnerOverride()
    {
        const std::lock_guard lock(git_runner_override_mutex());
        git_runner_override().reset();
    }

    std::map<std::string, std::uint64_t> git_spawn_counts()
    {
        const std::lock_guard lock(git_spawn_count_mutex());
        return git_spawn_count_map();
    }

    void reset_git_spawn_counts()
    {
        const std::lock_guard lock(git_spawn_count_mutex());
        git_spawn_count_map().clear();
    }

    std::uint64_t git_spawns_on_this_thread()
    {
        return t_git_spawns_on_thread;
    }

    std::uint64_t path_normalizations_on_this_thread()
    {
        return t_path_normalizations;
    }

    namespace
    {
        // The git dir governing `path` (its own worktree's admin dir for a
        // linked worktree, the `.git` directory for a main checkout), found
        // on the filesystem only. Empty = none / unreadable.
        [[nodiscard]] std::filesystem::path git_dir_of(const std::filesystem::path& path)
        {
            const std::filesystem::path dot_git = locate_dot_git(path);
            if (dot_git.empty())
            {
                return {};
            }
            std::error_code ec;
            if (std::filesystem::is_directory(dot_git, ec) && !ec)
            {
                return dot_git.lexically_normal();
            }
            const std::string line = first_line_of(dot_git);
            constexpr std::string_view prefix = "gitdir:";
            if (!line.starts_with(prefix))
            {
                return {};
            }
            std::string target = line.substr(prefix.size());
            while (!target.empty() && (target.front() == ' ' || target.front() == '\t'))
            {
                target.erase(target.begin());
            }
            if (target.empty())
            {
                return {};
            }
            std::filesystem::path git_dir = path_from_utf8(target);
            if (git_dir.is_relative())
            {
                git_dir = dot_git.parent_path() / git_dir;
            }
            return git_dir.lexically_normal();
        }
    } // namespace

    std::filesystem::path git_common_dir_of(const std::filesystem::path& path)
    {
        const std::filesystem::path git_dir = git_dir_of(path);
        return git_dir.empty() ? std::filesystem::path() : common_dir_from_git_dir(git_dir);
    }

    std::expected<std::pair<int, std::string>, Error> run_git_bounded(const std::filesystem::path& cwd,
        const std::vector<std::string>& args, int timeout_ms, const std::function<void(long long pid)>& on_spawned)
    {
        return run_git(cwd, args, timeout_ms, on_spawned);
    }

    std::expected<GitInputResult, Error> run_git_bounded_with_input(const std::filesystem::path& cwd,
        const std::vector<std::string>& args, const std::string& input, int timeout_ms)
    {
        // The module's one git runner, with its stdin feed: no second spawn path.
        GitInputResult result;
        const GitStdinFeed feed{.input = input, .error_output = result.error_output};
        auto ran = run_git(cwd, args, timeout_ms, {}, &feed);
        if (!ran)
        {
            return std::unexpected(ran.error());
        }
        result.exit_code = ran->first;
        result.output = std::move(ran->second);
        return result;
    }

    namespace
    {
        // The (worktree path, HEAD mtime,
        // index mtime) key: the worktree's own `<git dir>/HEAD` and
        // `<git dir>/index` stamps when its verdict was taken. A different
        // stamp at lookup (a commit, checkout, reset, stage) is a miss even
        // inside the TTL. It only ever SHORTENS an entry's life -- an
        // unchanged stamp never extends it past the TTL: a tracked-file edit
        // or a new untracked file changes neither file, so the stamp alone
        // can never prove a verdict still holds.
        struct WorktreeGitStamp
        {
            bool known = false;
            std::filesystem::file_time_type head_mtime{};
            std::filesystem::file_time_type index_mtime{};
            bool operator==(const WorktreeGitStamp&) const = default;
        };

        [[nodiscard]] WorktreeGitStamp worktree_git_stamp(const std::filesystem::path& worktree_path)
        {
            const std::filesystem::path git_dir = git_dir_of(worktree_path);
            if (git_dir.empty())
            {
                return {};
            }
            WorktreeGitStamp stamp;
            std::error_code head_ec;
            stamp.head_mtime = std::filesystem::last_write_time(git_dir / "HEAD", head_ec);
            std::error_code index_ec;
            stamp.index_mtime = std::filesystem::last_write_time(git_dir / "index", index_ec);
            if (index_ec)
            {
                stamp.index_mtime = {}; // no index yet: a stable "absent" value
            }
            stamp.known = !head_ec;
            return stamp;
        }

        struct WorktreeCleanCacheEntry
        {
            std::string base_commit;
            std::expected<bool, Error> clean{false};
            std::chrono::steady_clock::time_point at;
            WorktreeGitStamp stamp;
        };

        struct WorktreeCleanCacheState
        {
            std::mutex mutex;
            std::unordered_map<std::string, WorktreeCleanCacheEntry> entries; // key: normalize_for_join(path)
            std::uint64_t scans = 0;
            std::uint64_t hits = 0;
        };

        [[nodiscard]] WorktreeCleanCacheState& worktree_clean_cache_state()
        {
            static WorktreeCleanCacheState state; // process-wide on purpose: every overlapping poll shares it
            return state;
        }

        // The process-wide git-slot limiter (kWorktreeScanMaxConcurrentGit).
        // A plain mutex+condvar counter rather than std::counting_semaphore
        // so the in-flight/peak numbers the tests read are exact, not
        // inferred.
        struct WorktreeScanSlots
        {
            std::mutex mutex;
            std::condition_variable cv;
            int in_flight = 0;
            int peak_in_flight = 0;
            std::function<void(const std::filesystem::path&)> hook;
        };

        [[nodiscard]] WorktreeScanSlots& worktree_scan_slots()
        {
            static WorktreeScanSlots slots;
            return slots;
        }

        class WorktreeScanSlot
        {
        public:
            WorktreeScanSlot()
            {
                auto& slots = worktree_scan_slots();
                std::unique_lock<std::mutex> lock(slots.mutex);
                slots.cv.wait(lock, [&slots] { return slots.in_flight < kWorktreeScanMaxConcurrentGit; });
                ++slots.in_flight;
                slots.peak_in_flight = std::max(slots.peak_in_flight, slots.in_flight);
            }
            ~WorktreeScanSlot()
            {
                auto& slots = worktree_scan_slots();
                {
                    const std::lock_guard<std::mutex> lock(slots.mutex);
                    --slots.in_flight;
                }
                slots.cv.notify_one();
            }
            WorktreeScanSlot(const WorktreeScanSlot&) = delete;
            WorktreeScanSlot& operator=(const WorktreeScanSlot&) = delete;
            WorktreeScanSlot(WorktreeScanSlot&&) = delete;
            WorktreeScanSlot& operator=(WorktreeScanSlot&&) = delete;
        };

        [[nodiscard]] std::function<void(const std::filesystem::path&)> worktree_scan_hook()
        {
            auto& slots = worktree_scan_slots();
            const std::lock_guard<std::mutex> lock(slots.mutex);
            return slots.hook;
        }
    }

    CachedWorktreeClean is_worktree_clean_cached(
        const std::filesystem::path& worktree_path, const std::string& base_commit, const WorktreeCleanCacheOptions& options)
    {
        CachedWorktreeClean result;

        // Never scan (or cache) a directory that is not there: a
        // registration whose checkout vanished is prunable, and git would
        // only fail in a nonexistent cwd anyway.
        std::error_code exists_ec;
        if (!std::filesystem::exists(worktree_path, exists_ec) || exists_ec)
        {
            result.missing = true;
            result.clean = false;
            return result;
        }

        const std::string key = normalize_for_join(worktree_path);
        const WorktreeGitStamp stamp_now = worktree_git_stamp(worktree_path);
        auto& cache = worktree_clean_cache_state();
        {
            const std::lock_guard<std::mutex> lock(cache.mutex);
            if (auto it = cache.entries.find(key); it != cache.entries.end() && it->second.base_commit == base_commit &&
                std::chrono::steady_clock::now() - it->second.at < options.ttl && it->second.stamp == stamp_now)
            {
                ++cache.hits;
                result.clean = it->second.clean;
                result.cached = true;
                return result;
            }
        }

        {
            const WorktreeScanSlot slot;
            if (const auto hook = worktree_scan_hook())
            {
                hook(worktree_path);
            }
            const ScopedGitLogLabel label(options.log_label);
            result.clean = is_worktree_clean(worktree_path, base_commit);
        }
        // AFTER the scan: `git status` itself may rewrite the index (a stat
        // refresh), so the stamp the verdict belongs to is the post-scan
        // one. A stage landing between the scan and this stat is served
        // until the TTL -- the staleness this display cache always had.
        const WorktreeGitStamp stamp_after = worktree_git_stamp(worktree_path);

        {
            const std::lock_guard<std::mutex> lock(cache.mutex);
            ++cache.scans;
            cache.entries[key] = WorktreeCleanCacheEntry{
                .base_commit = base_commit, .clean = result.clean, .at = std::chrono::steady_clock::now(), .stamp = stamp_after};
        }
        return result;
    }

    void invalidate_worktree_clean_cache(const std::filesystem::path& path)
    {
        if (path.empty())
        {
            return;
        }
        const std::string target = normalize_for_join(path);
        const auto under = [](const std::string& child, const std::string& parent) {
            return child.size() > parent.size() && child.compare(0, parent.size(), parent) == 0 && child[parent.size()] == '/';
        };
        auto& cache = worktree_clean_cache_state();
        const std::lock_guard<std::mutex> lock(cache.mutex);
        std::erase_if(cache.entries, [&](const auto& entry) {
            return entry.first == target || under(entry.first, target) || under(target, entry.first);
        });
    }

    void clear_worktree_clean_cache()
    {
        auto& cache = worktree_clean_cache_state();
        const std::lock_guard<std::mutex> lock(cache.mutex);
        cache.entries.clear();
    }

    WorktreeScanStats worktree_scan_stats()
    {
        WorktreeScanStats stats;
        {
            auto& slots = worktree_scan_slots();
            const std::lock_guard<std::mutex> lock(slots.mutex);
            stats.in_flight = slots.in_flight;
            stats.peak_in_flight = slots.peak_in_flight;
        }
        {
            auto& cache = worktree_clean_cache_state();
            const std::lock_guard<std::mutex> lock(cache.mutex);
            stats.scans = cache.scans;
            stats.hits = cache.hits;
        }
        return stats;
    }

    void reset_worktree_scan_stats()
    {
        {
            auto& slots = worktree_scan_slots();
            const std::lock_guard<std::mutex> lock(slots.mutex);
            slots.peak_in_flight = slots.in_flight;
        }
        auto& cache = worktree_clean_cache_state();
        const std::lock_guard<std::mutex> lock(cache.mutex);
        cache.scans = 0;
        cache.hits = 0;
    }

    void set_worktree_scan_hook_for_test(std::function<void(const std::filesystem::path&)> hook)
    {
        auto& slots = worktree_scan_slots();
        const std::lock_guard<std::mutex> lock(slots.mutex);
        slots.hook = std::move(hook);
    }

    std::uint64_t worktree_disk_usage_bytes(const std::filesystem::path& worktree_path)
    {
        // See this function's own header
        // comment for why this is deliberately narrower than
        // BuildProfileDetector.cpp's own kSkippedDirNames.
        static constexpr std::array<const char*, 2> kSkipRecurseDirNames{"node_modules", ".git"};

        std::uint64_t total = 0;
        std::error_code construct_ec;
        auto it = std::filesystem::recursive_directory_iterator(
            worktree_path, std::filesystem::directory_options::skip_permission_denied, construct_ec);
        if (construct_ec)
        {
            return 0; // couldn't even start walking -- an honest 0, not a crash
        }
        const auto end = std::filesystem::recursive_directory_iterator();
        while (it != end)
        {
            std::error_code entry_ec;
            if (it->is_regular_file(entry_ec) && !entry_ec)
            {
                std::error_code size_ec;
                const auto size = it->file_size(size_ec);
                if (!size_ec)
                {
                    total += size;
                }
            }
            else if (it->is_directory(entry_ec) && !entry_ec)
            {
                const std::string name = utf8_string(it->path().filename());
                if (std::find_if(kSkipRecurseDirNames.begin(), kSkipRecurseDirNames.end(),
                        [&](const char* skip) { return name == skip; }) != kSkipRecurseDirNames.end())
                {
                    it.disable_recursion_pending();
                }
            }
            std::error_code increment_ec;
            it.increment(increment_ec);
            if (increment_ec)
            {
                break; // a real iterator error -- stop rather than loop on a stuck entry
            }
        }
        return total;
    }

    // ScopedWorktreeListShare (Worktree.hpp).
    struct ScopedWorktreeListShare::State
    {
        std::unordered_map<std::string, std::expected<std::vector<WorktreeListEntry>, Error>> lists; // common-dir key -> listing
    };

    namespace
    {
        thread_local ScopedWorktreeListShare::State* t_worktree_list_share = nullptr; // NOLINT(cppcoreguidelines-avoid-non-const-global-variables)

        [[nodiscard]] std::string worktree_list_share_key(const std::filesystem::path& repo_root)
        {
            const std::filesystem::path common = git_common_dir_of(repo_root);
            return common.empty() ? std::string() : normalize_for_join(common);
        }

        [[nodiscard]] std::expected<std::vector<WorktreeListEntry>, Error> list_worktrees_uncached(const std::filesystem::path& repo_root);
    } // namespace

    ScopedWorktreeListShare::ScopedWorktreeListShare() : state_(std::make_unique<State>()), previous_(t_worktree_list_share)
    {
        t_worktree_list_share = state_.get();
    }

    ScopedWorktreeListShare::~ScopedWorktreeListShare()
    {
        t_worktree_list_share = previous_;
    }

    void ScopedWorktreeListShare::forget(const std::filesystem::path& repo_root)
    {
        if (t_worktree_list_share != nullptr)
        {
            if (const std::string key = worktree_list_share_key(repo_root); !key.empty())
            {
                t_worktree_list_share->lists.erase(key);
            }
        }
    }

    std::expected<std::vector<WorktreeListEntry>, Error> list_worktrees(const std::filesystem::path& repo_root)
    {
        if (t_worktree_list_share != nullptr)
        {
            if (const std::string key = worktree_list_share_key(repo_root); !key.empty())
            {
                auto& lists = t_worktree_list_share->lists;
                if (auto found = lists.find(key); found != lists.end())
                {
                    return found->second;
                }
                auto listed = list_worktrees_uncached(repo_root);
                lists.emplace(key, listed);
                return listed;
            }
        }
        return list_worktrees_uncached(repo_root);
    }

    namespace
    {
    [[nodiscard]] std::expected<std::vector<WorktreeListEntry>, Error> list_worktrees_uncached(const std::filesystem::path& repo_root)
    {
        auto result = run_git(repo_root, {"worktree", "list", "--porcelain"});
        if (!result)
        {
            return std::unexpected(result.error());
        }
        const auto& [exit_code, output] = *result;
        if (exit_code != 0)
        {
            return std::unexpected(Error{.code = exit_code, .message = "git worktree list --porcelain failed: " + output});
        }

        // Porcelain format: blocks separated by a blank line, each a run
        // of "<key> <value>" lines (worktree/HEAD/branch/bare/detached),
        // one block per worktree, in the order `git worktree add` created
        // them (main checkout always first). Parsed line-by-line rather
        // than block-by-block since a field's ABSENCE (no `branch` line
        // at all for a detached-HEAD worktree) is exactly what
        // distinguishes it from an empty one.
        std::vector<WorktreeListEntry> entries;
        WorktreeListEntry current;
        bool have_current = false;
        std::istringstream lines(output);
        std::string line;
        const auto flush_current = [&]() {
            if (have_current)
            {
                entries.push_back(current);
            }
            current = WorktreeListEntry{};
            have_current = false;
        };
        while (std::getline(lines, line))
        {
            if (!line.empty() && line.back() == '\r')
            {
                line.pop_back();
            }
            if (line.empty())
            {
                flush_current();
                continue;
            }
            if (line.starts_with("worktree "))
            {
                flush_current();
                current.path = path_from_utf8(line.substr(9));
                have_current = true;
            }
            else if (line.starts_with("HEAD "))
            {
                current.head_commit = line.substr(5);
            }
            else if (line.starts_with("branch "))
            {
                // "refs/heads/<name>" -- strip the ref prefix so callers
                // get the same bare branch name worktree_branch_name/
                // WorktreeInfo::branch already use.
                std::string ref = line.substr(7);
                const std::string prefix = "refs/heads/";
                current.branch = ref.starts_with(prefix) ? ref.substr(prefix.size()) : ref;
            }
            // "bare"/"detached"/anything else: no field this struct tracks.
        }
        flush_current();
        return entries;
    }
    } // namespace

    std::expected<WorkingDirChanges, Error> read_working_dir_changes(const std::filesystem::path& working_dir)
    {
        auto status = run_git(working_dir, {"status", "--porcelain"});
        if (!status)
        {
            return std::unexpected(status.error());
        }
        const auto& [status_exit_code, status_output] = *status;
        if (status_exit_code != 0)
        {
            return std::unexpected(Error{.code = status_exit_code, .message = "git status --porcelain failed: " + status_output});
        }

        auto diff = run_git(working_dir, {"diff", "HEAD", "--stat"});
        if (!diff)
        {
            return std::unexpected(diff.error());
        }
        const auto& [diff_exit_code, diff_output] = *diff;
        if (diff_exit_code != 0)
        {
            // A brand-new repo with no commits yet has no HEAD to diff
            // against -- git says so on stderr rather than producing an
            // empty diff, which run_git folds into this same combined
            // output. Not treated as a real failure: "nothing to diff
            // against yet" is an honest, expected state for a session
            // whose working_dir was never actually committed into.
            if (diff_output.find("unknown revision") != std::string::npos ||
                diff_output.find("ambiguous argument 'HEAD'") != std::string::npos)
            {
                return WorkingDirChanges{.status = status_output, .diff_stat = ""};
            }
            return std::unexpected(Error{.code = diff_exit_code, .message = "git diff HEAD --stat failed: " + diff_output});
        }

        return WorkingDirChanges{.status = status_output, .diff_stat = diff_output};
    }

    std::expected<std::string, Error> resolve_commit(const std::filesystem::path& context_path, const std::string& ref)
    {
        auto result = run_git(context_path, {"rev-parse", ref.empty() ? "HEAD" : ref});
        if (!result)
        {
            return std::unexpected(result.error());
        }
        const auto& [exit_code, output] = *result;
        if (exit_code != 0)
        {
            return std::unexpected(Error{.code = exit_code, .message = "git rev-parse failed: " + output});
        }
        std::string trimmed = output;
        while (!trimmed.empty() && (trimmed.back() == '\n' || trimmed.back() == '\r'))
        {
            trimmed.pop_back();
        }
        return trimmed;
    }

    std::expected<std::int64_t, Error> resolve_commit_time(const std::filesystem::path& context_path, const std::string& ref)
    {
        auto result = run_git(context_path, {"show", "-s", "--format=%ct", ref.empty() ? "HEAD" : ref});
        if (!result)
        {
            return std::unexpected(result.error());
        }
        const auto& [exit_code, output] = *result;
        if (exit_code != 0)
        {
            return std::unexpected(Error{.code = exit_code, .message = "git show -s --format=%ct failed: " + output});
        }
        std::string trimmed = output;
        while (!trimmed.empty() && (trimmed.back() == '\n' || trimmed.back() == '\r' || trimmed.back() == ' '))
        {
            trimmed.pop_back();
        }
        // stdout+stderr are captured together (run_git's own shape) -- the
        // timestamp is the LAST line; anything before it is a git warning.
        if (const auto nl = trimmed.find_last_of('\n'); nl != std::string::npos)
        {
            trimmed = trimmed.substr(nl + 1);
        }
        try
        {
            std::size_t consumed = 0;
            const long long seconds = std::stoll(trimmed, &consumed);
            if (consumed != trimmed.size())
            {
                throw std::invalid_argument("trailing characters");
            }
            return static_cast<std::int64_t>(seconds);
        }
        catch (const std::exception&)
        {
            return std::unexpected(Error{.code = 0, .message = "git show -s --format=%ct returned a non-numeric timestamp: \"" + output + "\""});
        }
    }

    std::expected<bool, Error> commit_is_ancestor(
        const std::filesystem::path& context_path, const std::string& ancestor, const std::string& descendant)
    {
        auto result = run_git(context_path, {"merge-base", "--is-ancestor", ancestor, descendant});
        if (!result)
        {
            return std::unexpected(result.error());
        }
        const auto& [exit_code, output] = *result;
        if (exit_code == 0)
        {
            return true;
        }
        if (exit_code == 1)
        {
            return false;
        }
        return std::unexpected(Error{.code = exit_code, .message = "git merge-base --is-ancestor failed: " + output});
    }

    namespace
    {
        // The "age" column — a worktree's real CREATION
        // time isn't recorded anywhere once this is a fresh CLI/
        // periodic-tick sweep (no in-memory WorktreeInfo from when it was
        // made, unlike ApiRoutes.cpp's own worktree_created_at_ map for
        // ITS in-process session lifecycle) — the directory's own
        // filesystem last_write_time is the honest, best-effort proxy,
        // same "an undercount/approximation is acceptable, a thrown
        // exception is not" tier as worktree_disk_usage_bytes' own
        // comment just above.
        [[nodiscard]] double worktree_age_hours(const std::filesystem::path& worktree_path)
        {
            std::error_code ec;
            const auto mtime = std::filesystem::last_write_time(worktree_path, ec);
            if (ec)
            {
                return 0.0;
            }
            const auto delta = std::filesystem::file_time_type::clock::now() - mtime;
            return std::chrono::duration<double, std::ratio<3600>>(delta).count();
        }

        [[nodiscard]] double bytes_to_mb(std::uint64_t bytes) { return static_cast<double>(bytes) / (1024.0 * 1024.0); }

        // The convention (PeriodicBackup.cpp's
        // write_backup_log, ToolsOrchestrator.cpp's write_tools_log) --
        // duplicated rather than shared (Orchestrator:: gains no new
        // dependency on Mcp:: just for this), same "multiple independent
        // writers into one file" precedent those two already established.
        // Used ONLY by remove_directory_with_retry's own fail-fast path
        // below -- a
        // persistent, non-retryable delete failure's error code, which a
        // ReapEntry's own `reason` text alone can't carry back out of
        // this function (its bool return type is unchanged -- callers
        // depend on this exact signature).
        void write_reap_log(std::string_view line)
        {
            // Was unconditionally cwd-relative (no
            // env resolution at all) -- now shares the same root-candidate
            // chain (KAARNE_HOME/KAARNE_REPO_ROOT/KAARNE_PROJECT_ROOT/
            // CLAUDE_PROJECT_DIR, cwd only when none resolves) every other
            // ".kaarne/server.log" writer in this codebase uses.
            kaarne::append_server_log_line(line);
        }

        // The ONLY
        // error classes remove_directory_with_retry (below) retries: a
        // sharing/lock violation is the exact transient AV/indexer/child-
        // process pattern this retry exists to absorb. ERROR_ACCESS_DENIED/
        // EACCES is included too, but ONLY while `dir_path` still exists
        // afterward -- if it's already gone despite the error, some other
        // attempt already won the race and there's nothing left to retry
        // (remove_directory_with_retry's own top-of-function exists()
        // check would report that as success on the very next attempt
        // anyway; this just avoids wasting one). Anything else (a
        // genuinely missing permission on a path that's still there, a
        // path that isn't actually removable at all, ...) is NOT
        // something retrying five times over ~200ms can ever fix, so it
        // fails fast on the FIRST attempt instead of masking a real error
        // behind a generic "sharing violation?" guess.
        [[nodiscard]] bool is_retryable_delete_error(const std::error_code& ec, const std::filesystem::path& dir_path)
        {
#ifdef _WIN32
            constexpr int kErrorSharingViolation = 32;
            constexpr int kErrorLockViolation = 33;
            constexpr int kErrorAccessDenied = 5;
            if (ec.value() == kErrorSharingViolation || ec.value() == kErrorLockViolation)
            {
                return true;
            }
            if (ec.value() == kErrorAccessDenied)
            {
                std::error_code exists_ec;
                return std::filesystem::exists(dir_path, exists_ec) && !exists_ec;
            }
            return false;
#else
            if (ec.value() == EBUSY)
            {
                return true;
            }
            if (ec.value() == EACCES)
            {
                std::error_code exists_ec;
                return std::filesystem::exists(dir_path, exists_ec) && !exists_ec;
            }
            return false;
#endif
        }
    } // namespace

    std::filesystem::path worktree_build_dir(const std::filesystem::path& worktree_path)
    {
        const std::filesystem::path local_build = worktree_path / "build";

        std::error_code ec;
        const auto local_status = std::filesystem::symlink_status(local_build, ec);
        if (is_reparse_point(local_build))
        {
            // Already linked (create_junction's own reparse point, or --
            // off Windows -- a plain symlink) -- resolve to the REAL
            // target rather than recomputing a fresh candidate (see this
            // function's own header comment for why).
            std::error_code read_ec;
            const std::filesystem::path target = std::filesystem::read_symlink(local_build, read_ec);
            if (!read_ec && !target.empty())
            {
                // A DANGLING link of a Kaarne worktree that names
                // another place (the build root moved) is not where anything
                // is: a caller that built or created there would bring the old
                // root back. Only under central_worktrees_root(), where the
                // candidate is provably this worktree's own.
                if (const WorktreeBuildLink link = read_worktree_build_link(worktree_path);
                    link.stale && !link.target_exists && resolves_under(central_worktrees_root(), worktree_path))
                {
                    return central_build_dir_candidate(worktree_path);
                }
                return target.is_absolute() ? target : (worktree_path / target).lexically_normal();
            }
            // A junction that exists but couldn't be read (corrupt
            // reparse data, a transient handle issue) -- fall through to
            // the plain-directory branch just below rather than guessing;
            // symlink_status already confirmed something is really there.
        }
        if (!ec && std::filesystem::exists(local_status))
        {
            // A REAL directory (or the unreadable-junction fallback just
            // above) already sits at <worktree>/build -- honor it as-is,
            // never silently redirect existing content elsewhere.
            return local_build;
        }

        // Nothing at <worktree>/build yet -- the candidate a fresh
        // provision_worktree call (or the CMakeUserPresets.json it
        // writes) would resolve to.
        return central_build_dir_candidate(worktree_path);
    }

    WorktreeDiskUsage worktree_disk_usage_split(const std::filesystem::path& worktree_path)
    {
        WorktreeDiskUsage usage;
        const std::filesystem::path build_dir = worktree_build_dir(worktree_path);
        usage.build_bytes = worktree_disk_usage_bytes(build_dir);

        const std::uint64_t total = worktree_disk_usage_bytes(worktree_path);

        // whether `total` above already
        // counted `build_dir`'s own bytes depends on WHERE build_dir
        // actually lives now. Old plain scheme (build_dir nested inside
        // worktree_path): the recursive walk above counted them once, so
        // they're subtracted back out here, same as always. New central
        // scheme (build_dir outside worktree_path via a junction):
        // recursive_directory_iterator's own default (never follow a
        // reparse point into a directory) means the walk never descended
        // into it at all, so `total` is ALREADY checkout-only bytes —
        // subtracting `build_bytes` a second time would double-count and
        // floor to 0 for any worktree smaller than its own build output.
        std::error_code relative_ec;
        const std::filesystem::path build_relative = std::filesystem::relative(build_dir, worktree_path, relative_ec);
        const bool build_dir_is_inside_worktree =
            !relative_ec && !build_relative.empty() && !utf8_string(build_relative).starts_with("..");

        usage.checkout_bytes = build_dir_is_inside_worktree ? (total >= usage.build_bytes ? total - usage.build_bytes : 0) : total;
        return usage;
    }

    bool is_reparse_point(const std::filesystem::path& path)
    {
#ifdef _WIN32
        const DWORD attrs = GetFileAttributesW(path.c_str());
        return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
#else
        std::error_code ec;
        const bool result = std::filesystem::is_symlink(path, ec);
        return !ec && result;
#endif
    }

    bool resolves_under(const std::filesystem::path& root, const std::filesystem::path& candidate)
    {
        std::error_code root_ec;
        std::error_code candidate_ec;
        const std::filesystem::path resolved_root = std::filesystem::weakly_canonical(root, root_ec);
        const std::filesystem::path resolved_candidate = std::filesystem::weakly_canonical(candidate, candidate_ec);
        if (root_ec || candidate_ec)
        {
            return false; // unresolvable is never "safe"
        }
        std::string normalized_root = generic_separators(resolved_root);
        std::string normalized_candidate = generic_separators(resolved_candidate);
        // Windows paths are case-insensitive (NTFS preserves
        // case but never distinguishes on it), unlike this function's own
        // boundary-char prefix compare below, which was a byte-for-byte
        // std::string::compare. A KAARNE_* root exported with different
        // casing than the candidate this call resolves (e.g. a
        // `c:\users\...\temp`-spelled env-isolation root against a
        // `C:\Users\...\Temp`-spelled worktree/build path -- both refer to
        // the identical directory on disk) used to fail this compare and
        // get refused by the env-isolation guard -- a FALSE REFUSAL, never
        // a false accept (the guard fails closed either way), but still
        // wrong: fold both sides to lowercase on Windows only, mirroring
        // normalize_for_basedir_compare's own tolower loop elsewhere in
        // this file, rather than pull in std::filesystem::equivalent (which
        // requires BOTH paths to already exist on disk -- not true for
        // every resolves_under caller, e.g. a not-yet-created worktree
        // path).
        normalized_root = Platform::path_key(std::move(normalized_root));
        normalized_candidate = Platform::path_key(std::move(normalized_candidate));
        // Same real '/'-boundary prefix compare reap_worktrees' own
        // registered-worktree loop already uses on git's un-resolved
        // porcelain text -- applied here to the RESOLVED (weakly_canonical)
        // form instead, so a reparse point or a literal `..` component in
        // the original path can't defeat it.
        if (normalized_candidate.size() <= normalized_root.size() ||
            normalized_candidate.compare(0, normalized_root.size(), normalized_root) != 0 ||
            normalized_candidate[normalized_root.size()] != '/')
        {
            return false;
        }
        return true;
    }

    bool remove_directory_with_retry(const std::filesystem::path& dir_path, int max_attempts, std::chrono::milliseconds pause)
    {
        std::error_code ec;
        if (!std::filesystem::exists(dir_path, ec) || ec)
        {
            return true; // nothing to remove -- gone (or never existed) is success, not a retry target
        }

        if (is_reparse_point(dir_path))
        {
            // `dir_path` itself is a junction/directory-symlink (the
            // build link deliberately makes
            // <worktree>/build one) -- remove ONLY the link, never
            // remove_all through it: std::filesystem::remove on a
            // directory reparse point calls RemoveDirectoryW, which
            // deletes the link itself without ever touching what it
            // points at (the target can be anywhere on the filesystem).
            for (int attempt = 0; attempt < max_attempts; ++attempt)
            {
                ec.clear();
                std::filesystem::remove(dir_path, ec);
                if (!ec)
                {
                    return true;
                }
                if (!is_retryable_delete_error(ec, dir_path) || attempt + 1 >= max_attempts)
                {
                    write_reap_log(
                        "remove_directory_with_retry: fail-fast removing reparse point path=\"" + utf8_string(dir_path)
                        + "\" code=" + std::to_string(ec.value()) + " message=\"" + ec.message() + "\"");
                    return false;
                }
                std::this_thread::sleep_for(pause);
            }
            return false;
        }

        for (int attempt = 0; attempt < max_attempts; ++attempt)
        {
            ec.clear();
            std::filesystem::remove_all(dir_path, ec);
            if (!ec)
            {
                return true;
            }
            if (!is_retryable_delete_error(ec, dir_path) || attempt + 1 >= max_attempts)
            {
                write_reap_log(
                    "remove_directory_with_retry: fail-fast path=\"" + utf8_string(dir_path) + "\" code=" + std::to_string(ec.value())
                    + " message=\"" + ec.message() + "\"");
                return false;
            }
            std::this_thread::sleep_for(pause);
        }
        return false;
    }

    bool any_running_session_for_working_dir(const std::vector<ReapSessionRecord>& records, const std::filesystem::path& working_dir)
    {
        const std::string normalized_target = normalize_for_join(working_dir);
        for (const auto& record : records)
        {
            if (reap_status_holds_worktree(record.status) && !record.working_dir.empty()
                && normalize_for_join(path_from_utf8(record.working_dir)) == normalized_target)
            {
                return true;
            }
        }
        return false;
    }

    ReapSessionLookup build_session_lookup(std::vector<ReapSessionRecord> records)
    {
        // The join is built ONCE, linear in the records:
        // every record's working_dir is normalised a single time into a map, and a lookup is one normalisation of
        // the queried path plus one hash probe (re-normalising every record for every queried path would be quadratic).
        // Semantics are unchanged: per working_dir, the FIRST running record (in `records` order) wins, otherwise the
        // first record at all; no match = a default-constructed ReapSessionInfo.
        struct Joined
        {
            ReapSessionInfo first;
            std::optional<ReapSessionInfo> running;
        };
        std::unordered_map<std::string, Joined> by_dir;
        by_dir.reserve(records.size());
        for (const auto& record : records)
        {
            if (record.working_dir.empty())
            {
                continue;
            }
            auto [slot, inserted] = by_dir.try_emplace(normalize_for_join(path_from_utf8(record.working_dir)));
            Joined& joined = slot->second;
            if (inserted)
            {
                joined.first = {.session_id = record.session_id, .status = record.status};
            }
            // A running session ANYWHERE in the list for this working_dir wins,
            // regardless of fetch order: a killed Implementer row coming back before a running Verifier's row for
            // the exact same working_dir would make the reaper delete the Verifier's live build.
            if (!joined.running && reap_status_holds_worktree(record.status))
            {
                joined.running = ReapSessionInfo{.session_id = record.session_id, .status = record.status};
            }
        }
        // shared_ptr, not a by-value capture: the returned std::function must stay cheap to copy (a caller -- the
        // periodic tick -- may reuse one lookup across several repos).
        auto shared_map = std::make_shared<const std::unordered_map<std::string, Joined>>(std::move(by_dir));
        return [shared_map](const std::filesystem::path& worktree_path) -> ReapSessionInfo {
            const auto found = shared_map->find(normalize_for_join(worktree_path));
            if (found == shared_map->end())
            {
                // No dir-name fallback (see ReapSessionLookup's header
                // comment): "no row has this working_dir" is the honest, final answer.
                return {};
            }
            return found->second.running ? *found->second.running : found->second.first;
        };
    }

    // Worktree-cap ground truth — see this function's own header comment (Worktree
    // .hpp) for the full contract. Reuses build_session_lookup's own
    // join (a RUNNING record anywhere in `records` for a given
    // working_dir always wins, same as reap_worktrees' own classify_and_
    // act) rather than re-deriving the match itself, so this can never
    // drift from the exact same "does this worktree have a live owner"
    // answer the reaper uses.
    std::vector<RunningWorktreeEntry> list_running_worktrees_for_repo(
        const std::filesystem::path& repo_root, const std::vector<ReapSessionRecord>& records)
    {
        std::vector<RunningWorktreeEntry> entries;
        auto listed = list_worktrees(repo_root);
        if (!listed || listed->size() < 2)
        {
            return entries; // no linked worktrees at all (index 0 is always the main checkout)
        }
        const ReapSessionLookup lookup = build_session_lookup(records);
        entries.reserve(listed->size() - 1);
        for (std::size_t i = 1; i < listed->size(); ++i)
        {
            const auto& worktree = (*listed)[i];
            const ReapSessionInfo info = lookup(worktree.path);
            if (reap_status_holds_worktree(info.status))
            {
                entries.push_back(RunningWorktreeEntry{.path = worktree.path, .session_id = info.session_id, .status = info.status});
            }
        }
        return entries;
    }

    ReapOneOutcome reap_one_worktree(
        const std::filesystem::path& repo_root, const std::filesystem::path& worktree_path, const std::string& base_commit, bool force,
        bool keep_build_if_worktree_survives)
    {
        ReapOneOutcome outcome;

        // This function used to wipe the central build dir AND
        // unlink the `<worktree>/build` junction BEFORE deciding whether the
        // worktree itself survives -- so a dirty/ahead worktree that stayed
        // (and is resumed in place, which never re-provisions) came back with
        // no junction and the generated .bat's `.\build\kaarne_tests.exe` test
        // step failed with a bare "path not found". The rules now:
        //   * the `<worktree>/build` junction is unlinked ONLY when the
        //     worktree itself is being removed (force, or unchanged) -- and
        //     then FIRST, before the central content, so a failure midway can
        //     never leave a live worktree pointing at half-deleted output;
        //   * a worktree that SURVIVES always keeps its junction. Whether its
        //     central build CONTENT is still wiped ("delete build/ --
        //     regenerable", the disk-budget rule the daily reap and the
        //     stop/kill/exit routes depend on) is the caller's call via
        //     `keep_build_if_worktree_survives`: the startup reconcile passes
        //     true (never touch the build of a
        //     worktree that still exists dirty/unmerged), everyone else
        //     keeps the wipe, through the still-intact junction.
        const std::filesystem::path build_dir = worktree_build_dir(worktree_path);
        const std::filesystem::path build_link = worktree_path / "build";
        std::error_code exists_ec;
        outcome.build_existed = std::filesystem::exists(build_dir, exists_ec) && !exists_ec;

        const auto unlink_build_junction = [&]() {
            if (is_reparse_point(build_link))
            {
                std::error_code remove_ec;
                std::filesystem::remove(build_link, remove_ec);
            }
        };
        const auto wipe_build = [&]() {
            if (!outcome.build_existed)
            {
                return;
            }
            const std::uint64_t build_bytes = worktree_disk_usage_bytes(build_dir);
            outcome.build_removed = remove_directory_with_retry(build_dir);
            if (outcome.build_removed)
            {
                outcome.build_bytes_freed = build_bytes;
            }
        };
        // A worktree another
        // process holds stays whole -- junction and build content included (a
        // surviving worktree keeps its junction, see above).
        const auto refused_in_use = [&]() {
            auto in_use = worktree_folder_in_use(worktree_path);
            if (!in_use)
            {
                return false;
            }
            kaarne::append_server_log_line("worktree-remove failed path=" + utf8_string(worktree_path) + " reason=" + *in_use);
            outcome.remove_error = *in_use;
            return true;
        };
        const auto remove_whole_worktree = [&]() {
            if (refused_in_use())
            {
                outcome.build_kept = outcome.build_existed;
                return;
            }
            unlink_build_junction(); // junction first, then its (now unreferenced) central content
            wipe_build();
            auto removed = remove_worktree(repo_root, worktree_path);
            outcome.worktree_removed = removed.has_value();
            if (!removed)
            {
                outcome.remove_error = removed.error().message;
            }
        };

        if (force)
        {
            // The operator/cascade already decided: take it down
            // regardless of is_worktree_clean's own verdict -- never
            // evaluated here, `outcome.clean` stays false (see this
            // function's own header comment on why that's deliberate,
            // not an oversight).
            remove_whole_worktree();
            return outcome;
        }

        // `base_commit` empty -- no caller-supplied creation commit (a
        // fresh CLI/periodic-tick sweep, or any worktree this process
        // didn't itself create) -- falls back to repo_root's own current
        // HEAD, the same honest stand-in ToolsGit.cpp's `worktree_remove`
        // action already uses for exactly this gap.
        std::string effective_base_commit = base_commit;
        if (effective_base_commit.empty())
        {
            if (auto head = resolve_commit(repo_root, ""); head)
            {
                effective_base_commit = *head;
            }
        }

        if (keep_build_if_worktree_survives)
        {
            // Decide FIRST: nothing on disk is touched unless the worktree
            // is genuinely going away.
            outcome.clean = is_worktree_clean(worktree_path, effective_base_commit).value_or(false);
            if (outcome.clean)
            {
                remove_whole_worktree();
            }
            else if (outcome.build_existed)
            {
                outcome.build_removed = false; // honest: kept on purpose
                outcome.build_kept = true;
            }
            return outcome;
        }

        // build content is regenerable and always reclaimed for a
        // stopped worktree -- but through the still-intact junction, which is
        // only unlinked below if the worktree itself goes too.
        wipe_build();
        outcome.clean = is_worktree_clean(worktree_path, effective_base_commit).value_or(false);
        if (outcome.clean && !refused_in_use())
        {
            unlink_build_junction();
            auto removed = remove_worktree(repo_root, worktree_path);
            outcome.worktree_removed = removed.has_value();
            if (!removed)
            {
                outcome.remove_error = removed.error().message;
            }
        }
        return outcome;
    }

    BuildLinkHealResult ensure_worktree_build_link_if_provisioned(const std::filesystem::path& worktree_path)
    {
        BuildLinkHealResult result;
        std::error_code dir_ec;
        // Only an existing directory strictly UNDER central_worktrees_root()
        // is ever touched: the primary checkout (an operator's own IDE
        // checkout) and anything outside the worktrees root are refused,
        // never healed, whatever the caller passed.
        if (worktree_path.empty() || !std::filesystem::is_directory(worktree_path, dir_ec) || dir_ec
            || !resolves_under(central_worktrees_root(), worktree_path))
        {
            return result; // NotApplicable
        }

        result.link_path = worktree_path / "build";
        result.central_target = healed_worktree_build_dir(worktree_path);

        std::error_code status_ec;
        const auto link_status = std::filesystem::symlink_status(result.link_path, status_ec);
        const bool something_there = !status_ec && std::filesystem::exists(link_status);
        std::error_code target_ec;
        const bool target_live = something_there && std::filesystem::exists(result.link_path, target_ec) && !target_ec;
        if (target_live && !read_worktree_build_link(worktree_path).stale)
        {
            result.status = BuildLinkHealStatus::AlreadyPresent; // live junction/link, or a real (old-scheme) directory
            return result;
        }

        // Missing entirely, or a junction whose central target was wiped
        // (a dangling link): recreate the central directory, and the
        // junction if it isn't there at all. A link to another place than
        // this worktree's central dir under the current build root, live or
        // dangling (the roots moved): the link entry is
        // replaced, the old target is left exactly as it is.
        auto linked = ensure_worktree_build_link(worktree_path);
        if (!linked)
        {
            result.status = BuildLinkHealStatus::Failed;
            result.error = "cannot restore build junction " + utf8_string(result.link_path) + " -> " + utf8_string(result.central_target)
                + ": " + linked.error().message;
            return result;
        }
        std::error_code verify_ec;
        if (!std::filesystem::exists(result.link_path, verify_ec) || verify_ec)
        {
            result.status = BuildLinkHealStatus::Failed;
            result.error = "build junction " + utf8_string(result.link_path) + " -> " + utf8_string(result.central_target)
                + " still does not resolve after the heal attempt";
            return result;
        }
        result.status = BuildLinkHealStatus::Healed;
        return result;
    }

    namespace
    {
        // Factored out of build_budget_candidate_from_cached's own
        // inline check (below, later in this file) so reap_worktrees' own
        // third-pass stray-central-build-dir sweep just below can reuse
        // the EXACT SAME "is this the primary checkout's own build dir"
        // answer instead of re-deriving it. `repo_dir_name + "-main"` is
        // write_build_presets_for_checkout's own naming convention for a
        // checkout with no worktree slug of its own (see that function's
        // own `effective_slug` line for where "-main" comes from) -- the
        // one central build dir under build_root()/<repo-slug>/ that was
        // never created by, and never claimed via, the registered- or
        // stray-worktree passes above, since it has no matching entry in
        // `list_worktrees` at all. Declared here, ahead of reap_worktrees,
        // rather than next to build_budget_candidate_from_cached further
        // down, purely so both call sites see one single definition
        // before their first use of it -- an anonymous namespace has the
        // same (whole-TU) internal linkage regardless of which block in
        // this file it's written in.
        [[nodiscard]] bool is_primary_checkout_build_dir_slug(const std::string& repo_dir_name, const std::string& slug)
        {
            return slug == repo_dir_name + "-main";
        }

        // The checkout a repo's
        // worktree slot (central_worktrees_root()/<name>, build_root()/<name>)
        // is named after is the one that CREATED the worktrees --
        // create_worktree names it from its repo_root, or from the main
        // repository for a linked worktree -- never a subdirectory's leaf
        // (src/kaarne and the vault folder both used to land on the same leaf name).
        // `listed` is the pass's own `git worktree list`, main worktree first.
        // A repo_root that IS the main checkout keeps its own spelling, so
        // the ordinary pass names its slot exactly as before.
        [[nodiscard]] std::filesystem::path worktree_naming_root(
            const std::filesystem::path& repo_root, const std::vector<WorktreeListEntry>& listed)
        {
            if (listed.empty() || listed.front().path.empty() || same_directory(repo_root, listed.front().path))
            {
                return repo_root;
            }
            return listed.front().path;
        }
    } // namespace

    // See Worktree.hpp.
    std::optional<double> build_dir_idle_below(const std::filesystem::path& build_dir, double min_idle_hours)
    {
        if (!(min_idle_hours > 0.0))
        {
            return std::nullopt; // guard off
        }
        const auto newest = newest_file_mtime(build_dir);
        if (newest == std::filesystem::file_time_type::min())
        {
            return std::nullopt; // empty or missing -- no recent write to protect
        }
        const double idle_hours =
            std::chrono::duration<double, std::ratio<3600>>(std::filesystem::file_time_type::clock::now() - newest).count();
        if (idle_hours >= min_idle_hours)
        {
            return std::nullopt;
        }
        return std::max(0.0, idle_hours);
    }

    namespace
    {
        [[nodiscard]] std::string idle_guard_reason(double idle_hours, double min_idle_hours)
        {
            std::ostringstream text;
            text << std::fixed << std::setprecision(1) << "build dir idle " << idle_hours << "h < " << min_idle_hours
                 << "h (build_reap_after_hours)";
            return text.str();
        }
    } // namespace

    std::expected<ReapReport, Error> reap_worktrees(
        const std::filesystem::path& repo_root, const ReapSessionLookup& session_lookup, bool dry_run,
        bool include_non_canonical, double min_build_idle_hours, const SweepLiveGuard& live_guard)
    {
        ReapReport report;
        report.dry_run = dry_run;

        auto listed = list_worktrees(repo_root);
        if (!listed)
        {
            return std::unexpected(listed.error());
        }

        const std::string normalized_repo_root = generic_separators(repo_root);
        // The slot is named after the main checkout, not repo_root's leaf.
        const std::filesystem::path naming_root = worktree_naming_root(repo_root, *listed);
        const std::filesystem::path worktree_root = central_worktrees_root() / repo_worktree_subdir_name(naming_root);
        const std::string normalized_worktree_root = generic_separators(worktree_root);

        // The sweep no
        // longer removes a checkout, so it no longer needs repo_root's HEAD
        // for is_worktree_clean. What the live guard needs instead is the
        // shared git dir, for the branch reflog (logs/refs/heads/kaarne/
        // <leaf>) of a worktree whose directory may already be gone.
        // Resolved lazily, once, and only when the guard is on and a build
        // dir is actually about to be reclaimed; empty on any failure (the
        // reflog signal is then simply absent, the other signals remain).
        std::optional<std::filesystem::path> git_common_dir;
        const auto common_dir = [&]() -> const std::filesystem::path& {
            if (!git_common_dir)
            {
                git_common_dir.emplace();
                if (auto out = run_git(repo_root, {"rev-parse", "--path-format=absolute", "--git-common-dir"}); out && out->first == 0)
                {
                    std::string text = out->second;
                    while (!text.empty() && (text.back() == '\n' || text.back() == '\r'))
                    {
                        text.pop_back();
                    }
                    if (!text.empty())
                    {
                        *git_common_dir = path_from_utf8(text);
                    }
                }
            }
            return *git_common_dir;
        };

        std::unordered_set<std::string> registered_normalized_paths;
        // path -> branch, for the entry's log line.
        std::unordered_map<std::string, std::string> branch_by_path;
        for (const auto& listed_entry : *listed)
        {
            branch_by_path.emplace(generic_separators(listed_entry.path), listed_entry.branch);
        }

        // Every branch-slug a worktree
        // processed below (registered OR stray, running OR not — a
        // running session's own central build dir must never be swept,
        // same as its checkout) would claim under build_root()'s own
        // repo-slug directory, populated as classify_and_act visits each
        // one. The stray-central-dir sweep after both loops below treats
        // anything left over as orphaned.
        std::unordered_set<std::string> claimed_branch_slugs;

        const auto classify_and_act = [&](const std::filesystem::path& path, bool stray) {
            // Checked FIRST, before session_lookup/disk-usage/age even
            // run, and before the claimed_branch_slugs
            // bookkeeping just below: a reparse point (symlink/junction)
            // composed into the rest of a path is resolved by the OS
            // while parsing/opening it, not by any std::filesystem
            // symlink-following OPTION (those only govern a RECURSIVE
            // walk below an already-opened directory) -- so
            // `<reparse-point>/build` is a perfectly walkable path
            // through the link at the OS level, and
            // worktree_disk_usage_split's own recursive_directory_iterator
            // would silently traverse straight through it even for a
            // read-only byte count. Never even that much implicit
            // traversal happens here -- is_reparse_point/resolves_under
            // are the only two calls made on `path` before this function
            // decides "not safe to act on at all." An unsafe/outside-root
            // path must never feed a central-dir claim either, which is
            // exactly why this stays the very first statement, ahead of
            // the claimed_branch_slugs.insert() below.
            if (is_reparse_point(path) || !resolves_under(worktree_root, path))
            {
                ReapEntry unsafe_entry;
                unsafe_entry.path = path;
                unsafe_entry.stray = stray;
                unsafe_entry.action = "skip";
                unsafe_entry.reason = "reparse point / resolves outside the worktree root";
                report.entries.push_back(std::move(unsafe_entry));
                return;
            }

            claimed_branch_slugs.insert(utf8_string(central_build_dir_candidate(path).filename()));
            claimed_branch_slugs.insert(utf8_string(central_build_dir_uncapped(path).filename())); // built before the name cap

            const ReapSessionInfo session = session_lookup(path);
            const WorktreeDiskUsage usage = worktree_disk_usage_split(path);

            ReapEntry entry;
            entry.path = path;
            entry.session_id = session.session_id;
            entry.session_status = session.status;
            entry.age_hours = worktree_age_hours(path);
            entry.checkout_bytes = usage.checkout_bytes;
            entry.build_bytes = usage.build_bytes;
            entry.stray = stray;
            if (const auto found_branch = branch_by_path.find(generic_separators(path)); found_branch != branch_by_path.end())
            {
                entry.branch = found_branch->second;
            }

            if (reap_status_holds_worktree(session.status))
            {
                // The one hard safety rule no dry_run=false pass may ever
                // cross — never touched, not even build/.
                entry.action = "skip";
                entry.reason = "session " + session.session_id + " is " + session.status;
                report.entries.push_back(std::move(entry));
                return;
            }

            // The same hardcoded owner keep-list the build-budget
            // exemption honors (is_hardcoded_protected_build_dir_slug's
            // own header comment): "session not running" alone is NOT
            // enough to sweep one of these away -- an intentionally-held
            // worktree (a fork branch kept for later, a provenance clone)
            // routinely has an exited/no-row session and an unchanged
            // checkout, which is exactly what this function's own "clean"
            // rule just below would otherwise remove, build/ AND
            // worktree together. Checked on the worktree directory's own
            // leaf name, matching the central build dir's own naming
            // (repo_dir_name/slug == worktree_root/slug in this layout).
            if (is_hardcoded_protected_build_dir_slug(utf8_string(path.filename())))
            {
                entry.action = "skip";
                entry.reason = "hardcoded protected slug (owner keep-list)";
                report.entries.push_back(std::move(entry));
                return;
            }

            // A
            // REGISTERED worktree (stray=false) or an unregistered STRAY
            // directory (stray=true) alike, named anything other than
            // Kaarne's own session-<12 hex>[-verify] shape, must never
            // reach the "unchanged checkout, no session row -- reap it"
            // logic just below purely because its session row is gone and
            // its checkout happens to be clean -- that exact shape is
            // what an older or manually created (non-Kaarne) worktree
            // looks like too. Same is_canonical_session_build_dir_name
            // predicate the stray-central-build-dir sweep (third pass,
            // below) already gates on -- never a second,
            // drifted shape check. `include_non_canonical` is the one
            // escape hatch, owner-run CLI only (AdminCli.cpp's own
            // `--include-non-canonical`) -- every other caller passes
            // false, because Kaarne's automatic
            // reaper may delete only what it itself provisioned.
            if (!include_non_canonical && !is_canonical_session_build_dir_name(utf8_string(path.filename())))
            {
                entry.action = "skip";
                entry.reason = "non-canonical name -- not Kaarne-provisioned, left for manual review";
                report.entries.push_back(std::move(entry));
                return;
            }

            const std::string status_reason =
                session.session_id.empty() ? "no agent_session row" : ("session " + session.session_id + " " + session.status);

            // build_reap_after_
            // hours: after every guard above, a build dir written to within
            // the last `min_build_idle_hours` keeps the whole entry (build/
            // and checkout) for a later pass. 0 = no-op.
            if (const auto idle = build_dir_idle_below(worktree_build_dir(path), min_build_idle_hours))
            {
                entry.action = "skip";
                entry.reason = status_reason + ", " + idle_guard_reason(*idle, min_build_idle_hours) + " -- kept for a later pass";
                report.entries.push_back(std::move(entry));
                return;
            }

            // build dirs
            // ONLY. A registered worktree's checkout is never removed here any
            // more (it used to go when is_worktree_clean said "unchanged" --
            // which is exactly the state of a fresh worktree launched after
            // the caller's snapshot); checkout removal belongs to the
            // session-age pass and its STALE rule. A stray directory's
            // checkout was already never removed. The `<worktree>/build`
            // junction always stays (a resume heals a dangling one).
            const std::string kept_note = stray
                ? std::string("stray directory (not registered with git) -- checkout left for manual review")
                : std::string("checkout kept -- the sweep never removes a checkout (the session-age pass does)");
            const std::filesystem::path build_dir = worktree_build_dir(path);
            std::error_code exists_ec;
            const bool build_existed = std::filesystem::exists(build_dir, exists_ec) && !exists_ec;

            if (!build_existed)
            {
                entry.action = "skip";
                entry.reason = status_reason + ", no build/ to reclaim; " + kept_note;
            }
            else if (const auto hold = sweep_build_hold_reason(
                         path, build_dir, live_guard.hold_hours > 0.0 ? common_dir() : std::filesystem::path{}, live_guard))
            {
                entry.action = "skip";
                entry.reason = status_reason + ", " + *hold + " -- build/ kept; " + kept_note;
            }
            else if (dry_run)
            {
                entry.action = "delete_build";
                entry.reason = status_reason + ", build/ would be reclaimed; " + kept_note;
            }
            else if (remove_directory_with_retry(build_dir))
            {
                report.build_dirs_deleted++;
                report.build_bytes_freed += entry.build_bytes;
                entry.action = "delete_build";
                entry.reason = status_reason + ", build/ reclaimed; " + kept_note;
            }
            else
            {
                entry.action = "skip";
                entry.delete_failed = true;
                entry.reason = status_reason + ", build/ delete failed after retries (sharing violation?); " + kept_note;
            }

            report.entries.push_back(std::move(entry));
        };

        for (const auto& worktree_entry : *listed)
        {
            const std::string normalized_path = generic_separators(worktree_entry.path);
            if (normalized_path == normalized_repo_root)
            {
                continue; // never the repo root's own main checkout
            }
            // A registered worktree must live strictly UNDER this repo's
            // own worktree-root slot (a real '/' boundary, not just a
            // string prefix — "…/kaarne_repo_other" must never match
            // "…/kaarne_repo") — defensive, even though every worktree
            // this codebase creates already lives there by construction;
            // "never any path outside the configured worktree root" is
            // a safety rule, not just a convention to trust.
            if (normalized_path.size() <= normalized_worktree_root.size() ||
                normalized_path.compare(0, normalized_worktree_root.size(), normalized_worktree_root) != 0 ||
                normalized_path[normalized_worktree_root.size()] != '/')
            {
                continue;
            }
            registered_normalized_paths.insert(normalized_path);
            classify_and_act(worktree_entry.path, /*stray=*/false);
        }

        std::error_code root_exists_ec;
        if (std::filesystem::exists(worktree_root, root_exists_ec) && !root_exists_ec)
        {
            std::error_code iter_ec;
            std::filesystem::directory_iterator it(worktree_root, iter_ec);
            const std::filesystem::directory_iterator end;
            for (; !iter_ec && it != end; it.increment(iter_ec))
            {
                std::error_code is_dir_ec;
                if (!it->is_directory(is_dir_ec) || is_dir_ec)
                {
                    continue;
                }
                const std::string normalized_path = generic_separators(it->path());
                if (registered_normalized_paths.contains(normalized_path))
                {
                    continue; // already handled above as a registered worktree
                }
                classify_and_act(it->path(), /*stray=*/true);
            }
        }

        // Sweeps the
        // build_root/<repo-slug>/ level — see reap_worktrees'
        // own header comment. A THIRD, independent pass: any subdirectory
        // of build_root()/<repo-slug> whose name isn't in
        // claimed_branch_slugs belongs to no worktree this sweep just
        // saw at all (its own worktree was fully removed already, by a
        // prior reap pass or by `git worktree remove` called directly)
        // and is reclaimed the same way any other build/ is.
        //
        // "not in claimed_branch_slugs" is NOT by itself enough to
        // reap one of these away for real (with no
        // keep-list/shape/primary-checkout guard at all, a real,
        // non-dry-run tick would delete the main checkout's slot, every
        // evidence-shaped dir, and anything else
        // that happens to not be a currently-registered worktree).
        // classify_and_act's own three guards above (reparse/outside-root
        // skip, session-running skip, hardcoded-protected-slug skip) have
        // no worktree left to run here -- this pass exists precisely
        // BECAUSE the worktree is already gone -- so each of those
        // guards' own underlying answer is re-derived by hand from the
        // build dir's OWN leaf name instead, through the exact same
        // shared functions the other two passes already trust, never a
        // second re-implementation of any of them (checked in this
        // order so the report's own reason column always lands on the
        // most specific true answer, never a duller one that would
        // otherwise shadow it -- see is_primary_checkout_build_dir_slug's
        // own check below for exactly which case that protects):
        //   (1) is_primary_checkout_build_dir_slug -- the SAME "-main"
        //       predicate build_budget_candidate_from_cached (above)
        //       uses, never a second inline `slug == repo_dir_name +
        //       "-main"` copy;
        //   (2) is_canonical_session_build_dir_name -- the same
        //       `^session-[0-9a-f]{12}(-verify)?$` shape reap-build-
        //       dirs.ps1's own $SessionDirPattern requires (see that
        //       function's own Worktree.hpp comment);
        //   (3) is_hardcoded_protected_build_dir_slug -- the SAME
        //       owner keep-list classify_and_act's own guard above
        //       checks on a registered/stray worktree's leaf name;
        //   (4) session_lookup, reconstructing the worktree path this
        //       slug used to name the same way build_budget_candidate_
        //       from_cached's own `presumed_worktree` does for a build
        //       dir with no live worktree left to ask about directly --
        //       the SAME closure (backed by agent_session DB rows, i.e.
        //       "pid-by-row", never a by-name process check) classify_
        //       and_act's own running-session skip above calls.
        // A candidate failing ANY of the four is logged once as "skipped
        // (...)" below and never touched, dry_run or not -- only a
        // candidate clearing all four reaches the existing delete path.
        const std::string repo_dir_name = repo_worktree_subdir_name(naming_root);
        const std::filesystem::path repo_build_root = build_root() / path_from_utf8(repo_dir_name);
        std::error_code build_root_exists_ec;
        if (std::filesystem::exists(repo_build_root, build_root_exists_ec) && !build_root_exists_ec)
        {
            std::error_code iter_ec;
            std::filesystem::directory_iterator it(repo_build_root, iter_ec);
            const std::filesystem::directory_iterator end;
            for (; !iter_ec && it != end; it.increment(iter_ec))
            {
                std::error_code is_dir_ec;
                if (!it->is_directory(is_dir_ec) || is_dir_ec)
                {
                    continue;
                }
                const std::string branch_slug = utf8_string(it->path().filename());
                if (claimed_branch_slugs.contains(branch_slug))
                {
                    continue; // still referenced by a worktree processed above (running or not)
                }

                // Checked BEFORE the canonical-shape gate below: a
                // primary checkout's own build dir is named
                // "<repo_dir_name>-main" (write_build_presets_for_
                // checkout's own `effective_slug` fallback) and would
                // therefore NEVER match session-<12 hex>[-verify] --
                // is_canonical_session_build_dir_name would shadow this
                // check with a duller "non-canonical" reason forever if
                // it ran first, for a slug this codebase creates itself
                // on purpose. Checked here, ahead of it, purely so the
                // report's own reason column stays the specific,
                // meaningful one an operator would want to read.
                if (is_primary_checkout_build_dir_slug(repo_dir_name, branch_slug))
                {
                    ReapEntry skip_entry;
                    skip_entry.path = it->path();
                    skip_entry.stray = true;
                    skip_entry.action = "skip";
                    skip_entry.reason = "skipped (primary) -- primary checkout's own central build dir";
                    report.entries.push_back(std::move(skip_entry));
                    continue;
                }
                if (!include_non_canonical && !is_canonical_session_build_dir_name(branch_slug))
                {
                    ReapEntry skip_entry;
                    skip_entry.path = it->path();
                    skip_entry.stray = true;
                    skip_entry.action = "skip";
                    skip_entry.reason = "skipped (non-canonical) -- name doesn't match session-<12 hex>[-verify]";
                    report.entries.push_back(std::move(skip_entry));
                    continue;
                }
                if (is_hardcoded_protected_build_dir_slug(branch_slug))
                {
                    ReapEntry skip_entry;
                    skip_entry.path = it->path();
                    skip_entry.stray = true;
                    skip_entry.action = "skip";
                    skip_entry.reason = "skipped (protected) -- hardcoded owner keep-list";
                    report.entries.push_back(std::move(skip_entry));
                    continue;
                }
                const ReapSessionInfo presumed_session = session_lookup(worktree_root / path_from_utf8(branch_slug));
                if (reap_status_holds_worktree(presumed_session.status))
                {
                    ReapEntry skip_entry;
                    skip_entry.path = it->path();
                    skip_entry.stray = true;
                    skip_entry.action = "skip";
                    skip_entry.reason = "skipped (live) -- session " + presumed_session.session_id + " is " + presumed_session.status;
                    report.entries.push_back(std::move(skip_entry));
                    continue;
                }
                // Fifth guard,
                // after the four above: too recently written. 0 = no-op.
                if (const auto idle = build_dir_idle_below(it->path(), min_build_idle_hours))
                {
                    ReapEntry skip_entry;
                    skip_entry.path = it->path();
                    skip_entry.stray = true;
                    skip_entry.action = "skip";
                    skip_entry.reason = "skipped (young) -- " + idle_guard_reason(*idle, min_build_idle_hours);
                    report.entries.push_back(std::move(skip_entry));
                    continue;
                }
                // Sixth guard, last
                // before the delete: the snapshot behind session_lookup (4)
                // may predate this slug's session, and (5) never holds an
                // EMPTY dir. A fresh re-read of the rows plus the on-disk
                // age (the dir itself, the branch reflog) keeps the build
                // dir of a fresh, young or resumable session, so the
                // worktree's junction never loses its target.
                if (const auto hold = sweep_build_hold_reason(worktree_root / path_from_utf8(branch_slug), it->path(),
                        live_guard.hold_hours > 0.0 ? common_dir() : std::filesystem::path{}, live_guard))
                {
                    ReapEntry skip_entry;
                    skip_entry.path = it->path();
                    skip_entry.stray = true;
                    skip_entry.action = "skip";
                    skip_entry.reason = "skipped (held) -- " + *hold;
                    report.entries.push_back(std::move(skip_entry));
                    continue;
                }

                ReapEntry entry;
                entry.path = it->path();
                entry.stray = true;
                entry.build_bytes = worktree_disk_usage_bytes(it->path());

                if (dry_run)
                {
                    entry.action = "delete_build";
                    entry.reason = "stray central build dir -- no worktree references it";
                }
                else if (remove_directory_with_retry(it->path()))
                {
                    report.build_dirs_deleted++;
                    report.build_bytes_freed += entry.build_bytes;
                    entry.action = "delete_build";
                    entry.reason = "stray central build dir -- reclaimed, no worktree references it";
                }
                else
                {
                    entry.action = "skip";
                    entry.delete_failed = true;
                    entry.reason = "stray central build dir -- delete failed after retries (sharing violation?)";
                }
                report.entries.push_back(std::move(entry));
            }
        }

        // The shared secondary-
        // cargo target dir (shared_cargo_target_dir, above) is a SIBLING
        // of repo_build_root, so the stray-central-dir sweep just above
        // never walks into it (by construction, not by an exclusion
        // check) and it has been invisible to every reap pass until now.
        // Reported here as its own INFORMATIONAL entry -- action
        // "informational", never "delete_build" -- so a human reading the
        // table sees its path and size without this function ever
        // deleting it itself (an automatic cap/delete
        // policy is still undecided; see shared_cargo_target_dir's own
        // header comment). Listed unconditionally when the directory
        // exists, dry_run or real pass alike -- there is no "act on it"
        // branch to gate behind dry_run here, only "report on it."
        const std::filesystem::path cargo_target_dir = shared_cargo_target_dir(naming_root);
        std::error_code cargo_target_exists_ec;
        if (std::filesystem::exists(cargo_target_dir, cargo_target_exists_ec) && !cargo_target_exists_ec)
        {
            ReapEntry cargo_target_entry;
            cargo_target_entry.path = cargo_target_dir;
            cargo_target_entry.build_bytes = worktree_disk_usage_bytes(cargo_target_dir);
            cargo_target_entry.action = "informational";
            cargo_target_entry.reason = "shared cargo secondary target dir -- never reaped automatically; run `cargo clean` "
                                         "inside it or delete by hand";
            cargo_target_entry.stray = false;
            report.entries.push_back(std::move(cargo_target_entry));
        }

        return report;
    }

    std::optional<std::string> format_reap_entry_log_line(const ReapEntry& entry, bool dry_run)
    {
        if (dry_run)
        {
            return std::nullopt;
        }
        const char* verdict = nullptr;
        std::uint64_t bytes = 0;
        if (entry.delete_failed)
        {
            verdict = "failed";
        }
        else if (entry.action == "delete_build_and_worktree")
        {
            verdict = "removed";
            bytes = entry.checkout_bytes + entry.build_bytes;
        }
        else if (entry.action == "delete_build")
        {
            verdict = "build-only";
            bytes = entry.build_bytes;
        }
        else
        {
            return std::nullopt;
        }
        std::ostringstream age;
        age << std::fixed << std::setprecision(1) << entry.age_hours;
        return std::string("worktree-reap ") + verdict + " worktree=" + utf8_string(entry.path)
            + " branch=" + (entry.branch.empty() ? std::string("none") : entry.branch)
            + " session=" + (entry.session_id.empty() ? std::string("none") : entry.session_id)
            + " status=" + (entry.session_status.empty() ? std::string("none") : entry.session_status) + " age_h=" + age.str()
            + " reason=\"" + entry.reason + "\" bytes=" + std::to_string(bytes);
    }

    std::vector<std::string> format_reap_sweep_log_lines(
        const std::filesystem::path& repo_root, const ReapReport& report, std::string_view snapshot_at)
    {
        std::vector<std::string> lines;
        for (const auto& entry : report.entries)
        {
            if (auto line = format_reap_entry_log_line(entry, report.dry_run))
            {
                lines.push_back(std::move(*line));
            }
        }
        lines.push_back(
            "worktree-reap repo=" + utf8_string(repo_root) + " entries=" + std::to_string(report.entries.size())
            + " build_dirs_deleted=" + std::to_string(report.build_dirs_deleted)
            + " worktrees_removed=" + std::to_string(report.worktrees_removed)
            + " build_bytes_freed=" + std::to_string(report.build_bytes_freed)
            + " checkout_bytes_freed=" + std::to_string(report.checkout_bytes_freed) + " snapshot_at=" + std::string(snapshot_at));
        return lines;
    }

    std::string format_reap_report_table(const ReapReport& report)
    {
        std::ostringstream out;
        out << (report.dry_run ? "DRY RUN -- nothing below was deleted\n" : "REAL PASS\n");
        out << "path | session | status | age(h) | checkout(MB) | build(MB) | action | reason\n";
        out << std::fixed << std::setprecision(2);
        for (const auto& entry : report.entries)
        {
            out << utf8_string(entry.path) << " | " << (entry.session_id.empty() ? "-" : entry.session_id) << " | "
                << (entry.session_status.empty() ? "-" : entry.session_status) << " | " << entry.age_hours << " | "
                << bytes_to_mb(entry.checkout_bytes) << " | " << bytes_to_mb(entry.build_bytes) << " | " << entry.action << " | "
                << entry.reason << (entry.stray ? " [stray]" : "") << "\n";
        }
        out << "summary: entries=" << report.entries.size() << " build_dirs_deleted=" << report.build_dirs_deleted
            << " worktrees_removed=" << report.worktrees_removed << " build_bytes_freed=" << bytes_to_mb(report.build_bytes_freed)
            << "MB checkout_bytes_freed=" << bytes_to_mb(report.checkout_bytes_freed) << "MB\n";
        return out.str();
    }

    // ======================================================================
    // The session-
    // AGE reaper. See Worktree.hpp's own section comment for the policy.

    bool is_local_pid_alive(std::int64_t pid)
    {
        if (pid <= 0)
        {
            return false;
        }
        // On Platform::ProcessTable (the Toolhelp/OpenProcess copy and the kill(pid, 0)
        // twin that lived here). Conservative on any doubt, as before: a pid the OS cannot name (out of range)
        // is not alive; a refused query is alive; "no such pid" is confirmed with a snapshot walk, and a
        // snapshot that cannot be taken reports alive, never "gone".
        switch (Platform::process_liveness(pid))
        {
        case Platform::Liveness::alive:
        case Platform::Liveness::unknown:
            return true;
        case Platform::Liveness::exited:
            return false;
        case Platform::Liveness::gone:
            break;
        }
        return Platform::process_listed(pid);
    }

    std::optional<std::chrono::system_clock::time_point> parse_storage_utc_timestamp(std::string_view text)
    {
        // "YYYY-MM-DD HH:MM:SS" = 19 chars minimum.
        if (text.size() < 19)
        {
            return std::nullopt;
        }
        const auto read_number = [&](std::size_t pos, std::size_t len, int& out) {
            int value = 0;
            for (std::size_t i = pos; i < pos + len; ++i)
            {
                const char c = text[i];
                if (c < '0' || c > '9')
                {
                    return false;
                }
                value = value * 10 + (c - '0');
            }
            out = value;
            return true;
        };
        int year = 0;
        int month = 0;
        int day = 0;
        int hour = 0;
        int minute = 0;
        int second = 0;
        if (!read_number(0, 4, year) || text[4] != '-' || !read_number(5, 2, month) || text[7] != '-' || !read_number(8, 2, day) ||
            (text[10] != ' ' && text[10] != 'T') || !read_number(11, 2, hour) || text[13] != ':' || !read_number(14, 2, minute) ||
            text[16] != ':' || !read_number(17, 2, second))
        {
            return std::nullopt;
        }
        std::string_view rest = text.substr(19);
        if (!rest.empty() && rest.front() == '.')
        {
            rest.remove_prefix(1);
            std::size_t digits = 0;
            while (digits < rest.size() && rest[digits] >= '0' && rest[digits] <= '9')
            {
                ++digits;
            }
            if (digits == 0)
            {
                return std::nullopt;
            }
            rest.remove_prefix(digits); // sub-second precision is irrelevant at an hours-scale threshold
        }
        if (rest == "Z")
        {
            rest = {};
        }
        if (!rest.empty())
        {
            return std::nullopt; // an offset or trailing junk -- never guessed
        }
        const std::chrono::year_month_day ymd{
            std::chrono::year{year}, std::chrono::month{static_cast<unsigned>(month)}, std::chrono::day{static_cast<unsigned>(day)}};
        if (!ymd.ok() || hour > 23 || minute > 59 || second > 59)
        {
            return std::nullopt;
        }
        return std::chrono::system_clock::time_point{
            std::chrono::sys_days{ymd} + std::chrono::hours{hour} + std::chrono::minutes{minute} + std::chrono::seconds{second}};
    }

    namespace
    {
        // Windows paths compare case-insensitively; a build-link target
        // read back from a junction can also carry an NT "\??\" prefix.
        // Only ever used for an EQUALITY check that gates a delete, so a
        // mismatch is always the safe direction (skip).
        [[nodiscard]] std::string normalize_for_link_compare(const std::filesystem::path& path)
        {
            std::string text = normalize_for_join(path);
            for (const std::string_view prefix : {std::string_view{"//?/"}, std::string_view{"/??/"}, std::string_view{"//./"}})
            {
                if (text.starts_with(prefix))
                {
                    text.erase(0, prefix.size());
                    break;
                }
            }
            return Platform::path_key(std::move(text));
        }

        // The liveness/age half of the session-age policy, shared by the
        // first classification pass and the real pass's own pre-delete
        // re-check (refresh_records) so the two can never disagree.
        // state: "candidate" (old enough, everything terminal, no live
        // pid) | "live" | "young" | "skip".
        struct SessionAgeVerdict
        {
            std::string state;
            std::string reason;
            double age_hours = -1.0;
            std::vector<std::string> session_ids;
        };

        [[nodiscard]] SessionAgeVerdict classify_session_age(
            const std::string& normalized_worktree_path, const std::vector<SessionAgeRecord>& records,
            std::chrono::system_clock::time_point now, const std::function<bool(std::int64_t)>& pid_alive, double older_than_hours)
        {
            SessionAgeVerdict verdict;
            std::string live_reason;
            std::string unknown_reason;
            std::optional<std::chrono::system_clock::time_point> newest_terminal;
            for (const auto& record : records)
            {
                if (record.working_dir.empty() || normalize_for_join(path_from_utf8(record.working_dir)) != normalized_worktree_path)
                {
                    continue;
                }
                verdict.session_ids.push_back(record.session_id);
                if (reap_status_holds_worktree(record.status))
                {
                    if (live_reason.empty())
                    {
                        live_reason = "session " + record.session_id + " is " + record.status;
                    }
                    continue;
                }
                if (record.status != "exited" && record.status != "killed")
                {
                    if (unknown_reason.empty())
                    {
                        unknown_reason = "session " + record.session_id + " has unrecognized status \"" + record.status + "\"";
                    }
                    continue;
                }
                if (record.os_pid && pid_alive(*record.os_pid))
                {
                    if (live_reason.empty())
                    {
                        live_reason = "session " + record.session_id + " is " + record.status + " but its pid " +
                            std::to_string(*record.os_pid) + " is still alive";
                    }
                    continue;
                }
                const std::string& stamp = record.closed_at.empty() ? record.updated_at : record.closed_at;
                const auto terminal_at = parse_storage_utc_timestamp(stamp);
                if (!terminal_at)
                {
                    if (unknown_reason.empty())
                    {
                        unknown_reason = "session " + record.session_id + " has no parseable closed_at/updated_at (\"" + stamp + "\")";
                    }
                    continue;
                }
                if (!newest_terminal || *terminal_at > *newest_terminal)
                {
                    newest_terminal = *terminal_at;
                }
            }

            if (verdict.session_ids.empty())
            {
                verdict.state = "skip";
                verdict.reason = "no agent_session row owns this exact worktree path -- not Kaarne's to reap";
                return verdict;
            }
            if (!live_reason.empty())
            {
                verdict.state = "live";
                verdict.reason = live_reason;
                return verdict;
            }
            if (!unknown_reason.empty())
            {
                verdict.state = "skip";
                verdict.reason = unknown_reason + " -- left alone";
                return verdict;
            }
            const auto elapsed = now - *newest_terminal;
            verdict.age_hours = std::max(0.0, std::chrono::duration<double, std::ratio<3600>>(elapsed).count());
            std::ostringstream age_text;
            age_text << std::fixed << std::setprecision(1) << verdict.age_hours << "h";
            if (verdict.age_hours < older_than_hours)
            {
                verdict.state = "young";
                verdict.reason = "terminal for " + age_text.str() + " (< " + std::to_string(older_than_hours) + "h threshold)";
                return verdict;
            }
            verdict.state = "candidate";
            verdict.reason = std::to_string(verdict.session_ids.size()) + " session(s) all terminal for " + age_text.str() +
                ", no live pid";
            return verdict;
        }

        // Uncommitted work in `worktree_path` -- `git status --porcelain`
        // with the SAME exclusions is_worktree_clean uses (the
        // provisioning manifest, Kaarne-planted, never the agent's own
        // work) plus `build` itself (a junction git may list as an
        // untracked symlink). fsmonitor forced off: this may run against
        // 150+ worktrees and must never leave a watcher daemon behind in
        // each (watcher daemons would otherwise pile up). Error = could not tell ->
        // the caller skips.
        [[nodiscard]] std::expected<std::size_t, Error> count_uncommitted_paths(const std::filesystem::path& worktree_path)
        {
            std::vector<std::string> args{"-c", "core.fsmonitor=false", "status", "--porcelain", "--", "."};
            for (const auto& entry : provisioning_manifest())
            {
                args.push_back(":!" + entry.relative_path);
            }
            args.push_back(":!build");
            auto result = run_git(worktree_path, args);
            if (!result)
            {
                return std::unexpected(result.error());
            }
            if (result->first != 0)
            {
                return std::unexpected(Error{.code = result->first, .message = "git status failed: " + result->second});
            }
            std::size_t count = 0;
            std::istringstream lines(result->second);
            std::string line;
            while (std::getline(lines, line))
            {
                if (!line.empty() && line.back() == '\r')
                {
                    line.pop_back();
                }
                if (!line.empty())
                {
                    ++count;
                }
            }
            return count;
        }
    } // namespace

    // ======================================================================
    // Helpers of the opt-in
    // include_unowned pass. See SessionAgeReapOptions in Worktree.hpp.
    // ======================================================================
    namespace
    {
        // Lower-cased (Windows), '/'-separated, repeated '/' collapsed, no
        // trailing '/': the one comparison form for paths AND for command
        // lines that may name one.
        [[nodiscard]] std::string fold_for_use_match(std::string text)
        {
            std::replace(text.begin(), text.end(), '\\', '/');
            std::string collapsed;
            collapsed.reserve(text.size());
            for (const char c : text)
            {
                if (c == '/' && !collapsed.empty() && collapsed.back() == '/')
                {
                    continue;
                }
                collapsed.push_back(c);
            }
            while (collapsed.size() > 1 && collapsed.back() == '/')
            {
                collapsed.pop_back();
            }
            return Platform::path_key(std::move(collapsed));
        }

        [[nodiscard]] bool folded_at_or_under(const std::string& dir, const std::string& candidate)
        {
            return !dir.empty() && !candidate.empty() &&
                (candidate == dir || (candidate.size() > dir.size() && candidate.compare(0, dir.size(), dir) == 0 && candidate[dir.size()] == '/'));
        }

        // `dir` (folded) occurs in the folded command line as a whole path
        // prefix: followed by the end, a '/', a space/tab, a quote, ';' or
        // ','. "t5" is not found in "...\t5-s2\..." (the next char is '-').
        [[nodiscard]] bool command_line_names_dir(const std::string& command_line, const std::string& dir)
        {
            if (dir.empty())
            {
                return false;
            }
            for (std::size_t pos = command_line.find(dir); pos != std::string::npos; pos = command_line.find(dir, pos + 1))
            {
                const std::size_t after = pos + dir.size();
                if (after >= command_line.size())
                {
                    return true;
                }
                switch (command_line[after])
                {
                case '/':
                case ' ':
                case '\t':
                case '"':
                case '\'':
                case ';':
                case ',':
                    return true;
                default:
                    break;
                }
            }
            return false;
        }

        struct ProcessUsageRow
        {
            long long pid = 0;
            std::string image_name; // display
            std::string image;      // folded
            std::string cwd;        // folded; empty = unreadable
            std::string command_line; // folded
        };

        struct ProcessUsageSnapshot
        {
            bool ok = false; // false = the table could not be read -> nothing can be said
            std::vector<ProcessUsageRow> rows;
        };

        [[nodiscard]] ProcessUsageSnapshot capture_process_usage()
        {
            ProcessUsageSnapshot snapshot;
            const auto processes = Platform::snapshot_processes(/*details=*/true);
            if (processes.empty())
            {
                return snapshot;
            }
            snapshot.ok = true;
            snapshot.rows.reserve(processes.size());
            for (const auto& process : processes)
            {
                ProcessUsageRow row;
                row.pid = process.pid;
                row.image_name = utf8_string(path_from_utf8(process.image).filename());
                row.image = fold_for_use_match(process.image);
                row.command_line = fold_for_use_match(process.command_line);
                row.cwd = fold_for_use_match(Platform::process_current_directory(process.pid));
                snapshot.rows.push_back(std::move(row));
            }
            return snapshot;
        }

        // "" = nothing in `snapshot` works inside any of `dirs`; else the
        // first hit, described.
        [[nodiscard]] std::string describe_process_use(
            const ProcessUsageSnapshot& snapshot, const std::vector<std::pair<std::string, std::filesystem::path>>& labelled_dirs)
        {
            for (const auto& [label, dir] : labelled_dirs)
            {
                const std::string folded = fold_for_use_match(utf8_string(dir));
                for (const auto& row : snapshot.rows)
                {
                    const std::string who = "pid " + std::to_string(row.pid) + (row.image_name.empty() ? "" : " (" + row.image_name + ")");
                    if (folded_at_or_under(folded, row.cwd))
                    {
                        return who + " has its working directory inside the " + label;
                    }
                    if (folded_at_or_under(folded, row.image))
                    {
                        return who + " runs an image from the " + label;
                    }
                    if (command_line_names_dir(row.command_line, folded))
                    {
                        return who + " names the " + label + " on its command line";
                    }
                }
            }
            return {};
        }

        [[nodiscard]] std::optional<double> file_idle_days(const std::filesystem::path& path, std::chrono::system_clock::time_point now)
        {
            std::error_code ec;
            const auto written = std::filesystem::last_write_time(path, ec);
            if (ec)
            {
                return std::nullopt;
            }
            const auto written_sys = std::chrono::clock_cast<std::chrono::system_clock>(written);
            return std::max(0.0, std::chrono::duration<double, std::ratio<86400>>(now - written_sys).count());
        }

        // The git admin dir of a linked worktree (`<wt>/.git` is a file
        // reading "gitdir: <admin dir>"); empty when it cannot be read.
        [[nodiscard]] std::filesystem::path linked_worktree_admin_dir(const std::filesystem::path& worktree_path)
        {
            std::ifstream in(worktree_path / ".git", std::ios::binary);
            std::string line;
            if (!in || !std::getline(in, line))
            {
                return {};
            }
            while (!line.empty() && (line.back() == '\r' || line.back() == '\n' || line.back() == ' '))
            {
                line.pop_back();
            }
            constexpr std::string_view kPrefix = "gitdir:";
            if (!line.starts_with(kPrefix))
            {
                return {};
            }
            std::string_view rest(line);
            rest.remove_prefix(kPrefix.size());
            while (!rest.empty() && rest.front() == ' ')
            {
                rest.remove_prefix(1);
            }
            return rest.empty() ? std::filesystem::path{} : path_from_utf8(std::string(rest));
        }

        // Youngest idle time (days) over the directory itself and its
        // immediate children -- one listing, never a recursive walk of a
        // build tree. nullopt = nothing readable.
        [[nodiscard]] std::optional<double> shallow_idle_days(const std::filesystem::path& dir, std::chrono::system_clock::time_point now)
        {
            constexpr std::size_t kMaxChildren = 5000;
            std::optional<double> youngest = file_idle_days(dir, now);
            std::error_code ec;
            std::filesystem::directory_iterator it(dir, std::filesystem::directory_options::skip_permission_denied, ec);
            std::size_t seen = 0;
            for (const std::filesystem::directory_iterator end{}; !ec && it != end && seen < kMaxChildren; it.increment(ec), ++seen)
            {
                if (const auto idle = file_idle_days(it->path(), now); idle && (!youngest || *idle < *youngest))
                {
                    youngest = idle;
                }
            }
            return youngest;
        }

        // The include_unowned age rule for a worktree: the YOUNGEST signal
        // among the checkout dir, the git admin dir's HEAD / logs/HEAD and
        // (when present) the build dir's newest top-level entry.
        [[nodiscard]] std::optional<double> unowned_worktree_idle_days(
            const std::filesystem::path& worktree_path, const std::filesystem::path& build_dir, std::chrono::system_clock::time_point now)
        {
            std::optional<double> youngest;
            const auto take = [&youngest](std::optional<double> idle) {
                if (idle && (!youngest || *idle < *youngest))
                {
                    youngest = idle;
                }
            };
            take(file_idle_days(worktree_path, now));
            if (const auto admin = linked_worktree_admin_dir(worktree_path); !admin.empty())
            {
                take(file_idle_days(admin / "HEAD", now));
                take(file_idle_days(admin / "logs" / "HEAD", now));
            }
            std::error_code ec;
            if (!build_dir.empty() && std::filesystem::exists(build_dir, ec) && !ec)
            {
                take(shallow_idle_days(build_dir, now));
            }
            return youngest;
        }

        [[nodiscard]] std::string format_days(double days)
        {
            std::ostringstream text;
            text << std::fixed << std::setprecision(1) << days << "d";
            return text.str();
        }
    } // namespace

    // See Worktree.hpp. Defined here,
    // after classify_session_age and unowned_worktree_idle_days, so it calls
    // those two directly: the sweep's hold rule IS the session-age pass's
    // STALE rule plus its on-disk age signals, never a second copy.
    std::optional<std::string> sweep_build_hold_reason(
        const std::filesystem::path& worktree_path, const std::filesystem::path& build_dir,
        const std::filesystem::path& git_common_dir, const SweepLiveGuard& guard)
    {
        if (!(guard.hold_hours > 0.0))
        {
            return std::nullopt; // guard off
        }
        const auto now = guard.now.value_or(std::chrono::system_clock::now());
        std::ostringstream threshold;
        threshold << std::fixed << std::setprecision(1) << guard.hold_hours << "h";

        if (guard.refresh_records)
        {
            const auto fresh = guard.refresh_records();
            if (!fresh)
            {
                return std::string("agent_session re-read failed -- kept (never assumed reapable)");
            }
            const std::function<bool(std::int64_t)> pid_alive =
                guard.pid_alive ? guard.pid_alive : std::function<bool(std::int64_t)>(&is_local_pid_alive);
            const SessionAgeVerdict verdict =
                classify_session_age(normalize_for_join(worktree_path), *fresh, now, pid_alive, guard.hold_hours);
            // No row at all ("skip", empty session_ids) and "candidate" (every
            // row terminal >= hold_hours, no live pid) fall through to the
            // on-disk age check; everything else holds.
            if (!verdict.session_ids.empty() && verdict.state != "candidate")
            {
                return "fresh agent_session re-read: " + verdict.reason;
            }
        }

        std::optional<double> youngest_days = unowned_worktree_idle_days(worktree_path, build_dir, now);
        std::string youngest_what = "worktree/build dir";
        if (!git_common_dir.empty())
        {
            const std::filesystem::path leaf = worktree_path.filename();
            const auto reflog = git_common_dir / "logs" / "refs" / "heads" / "kaarne" / leaf;
            if (const auto idle = file_idle_days(reflog, now); idle && (!youngest_days || *idle < *youngest_days))
            {
                youngest_days = idle;
                youngest_what = "branch kaarne/" + utf8_string(leaf) + " reflog";
            }
        }
        if (youngest_days && *youngest_days * 24.0 < guard.hold_hours)
        {
            std::ostringstream text;
            text << std::fixed << std::setprecision(1) << "on-disk activity " << (*youngest_days * 24.0) << "h ago (youngest: "
                 << youngest_what << ") < " << threshold.str() << " (session_reap_after_hours)";
            return text.str();
        }
        return std::nullopt;
    }

    std::filesystem::path unowned_reap_build_dir(const std::filesystem::path& worktree_path)
    {
        const std::string leaf = utf8_string(worktree_path.filename());
        if (leaf.empty() || leaf.front() == '.' || is_hardcoded_protected_build_dir_slug(leaf))
        {
            return {};
        }
        const std::filesystem::path candidate = owned_central_build_dir(worktree_path);
        const std::filesystem::path root = build_root();
        const std::filesystem::path relative = candidate.lexically_normal().lexically_relative(root.lexically_normal());
        std::vector<std::string> parts;
        for (const auto& part : relative)
        {
            parts.push_back(utf8_string(part));
        }
        if (parts.size() != 2 || parts[0].empty() || parts[1].empty() || parts[1].front() == '.' || parts[0] == "." || parts[0] == ".." ||
            parts[1] == "..")
        {
            return {};
        }
        std::string first_lower = parts[0];
        for (char& c : first_lower)
        {
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
        if (first_lower.front() == '.' || first_lower == "evidence" || is_hardcoded_protected_build_dir_slug(parts[1]) ||
            is_primary_checkout_build_dir_slug(parts[0], parts[1]))
        {
            return {};
        }
        if (is_reparse_point(candidate))
        {
            return {};
        }
        std::error_code exists_ec;
        if (std::filesystem::exists(candidate, exists_ec) && !exists_ec && !resolves_under(root, candidate))
        {
            return {};
        }
        return candidate;
    }

    std::filesystem::path session_reap_build_dir(const std::filesystem::path& worktree_path)
    {
        const std::string leaf = utf8_string(worktree_path.filename());
        if (leaf.empty() || !is_canonical_session_build_dir_name(leaf))
        {
            return {};
        }
        const std::filesystem::path candidate = central_build_dir_candidate(worktree_path);
        if (utf8_string(candidate.filename()) != leaf)
        {
            return {};
        }
        const std::filesystem::path root = build_root();
        const std::filesystem::path relative = candidate.lexically_normal().lexically_relative(root.lexically_normal());
        std::vector<std::string> parts;
        for (const auto& part : relative)
        {
            parts.push_back(utf8_string(part));
        }
        if (parts.size() != 2 || parts[1] != leaf)
        {
            return {};
        }
        std::string first_lower = parts[0];
        for (char& c : first_lower)
        {
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
        if (first_lower.empty() || first_lower.front() == '.' || first_lower == "evidence")
        {
            return {}; // never evidence/, never .gate-lock or any dot-dir, never "." / ".."
        }
        if (is_reparse_point(candidate))
        {
            return {};
        }
        std::error_code exists_ec;
        if (std::filesystem::exists(candidate, exists_ec) && !exists_ec && !resolves_under(root, candidate))
        {
            return {};
        }
        return candidate;
    }

    namespace
    {
        // The ORPHAN build-dir half of include_unowned: every
        // directory directly under build_root()/<repo-slug>/ that no worktree
        // claims. Entries are listed only when they are NOT simply claimed by
        // an existing / registered worktree (those are the worktree pass's).
        void reap_orphan_build_dirs(const std::filesystem::path& repo_root, const std::filesystem::path& worktree_root,
            const std::vector<WorktreeListEntry>& listed, const std::vector<SessionAgeRecord>& records, const SessionAgeReapOptions& options,
            std::chrono::system_clock::time_point now, const std::function<bool(std::int64_t)>& pid_alive,
            const std::function<std::optional<std::string>(const std::filesystem::path&, const std::filesystem::path&, bool)>& dir_in_use,
            SessionAgeReapReport& report)
        {
            const std::string repo_dir_name = repo_worktree_subdir_name(repo_root);
            const std::filesystem::path root = build_root();
            const std::filesystem::path repo_build_root = root / path_from_utf8(repo_dir_name);
            std::error_code exists_ec;
            if (!std::filesystem::exists(repo_build_root, exists_ec) || exists_ec || is_reparse_point(repo_build_root) ||
                !resolves_under(root, repo_build_root))
            {
                return;
            }

            std::unordered_set<std::string> claimed; // folded build-dir leaf names of every registered worktree
            for (const auto& worktree : listed)
            {
                claimed.insert(Platform::path_key(utf8_string(central_build_dir_candidate(worktree.path).filename())));
                claimed.insert(Platform::path_key(utf8_string(central_build_dir_uncapped(worktree.path).filename()))); // before the name cap
            }

            // A capped folder name does not name its worktree: every worktree
            // path still known here (a session row, a folder on disk) whose
            // name is over the cap, by the folder name the cap gives it.
            std::unordered_map<std::string, std::filesystem::path> former_by_capped_name;
            const auto note_capped = [&](const std::filesystem::path& path) {
                if (utf8_string(path.filename()).size() <= kMaxCentralBuildDirNameLen ||
                    normalize_for_join(path.parent_path()) != normalize_for_join(worktree_root))
                {
                    return;
                }
                former_by_capped_name.emplace(Platform::path_key(utf8_string(central_build_dir_candidate(path).filename())), path);
            };
            for (const auto& record : records)
            {
                note_capped(path_from_utf8(record.working_dir));
            }
            std::error_code worktrees_ec;
            std::filesystem::directory_iterator on_disk(worktree_root, worktrees_ec);
            for (const std::filesystem::directory_iterator end{}; !worktrees_ec && on_disk != end; on_disk.increment(worktrees_ec))
            {
                note_capped(on_disk->path());
            }

            std::vector<std::filesystem::path> candidates;
            std::error_code iter_ec;
            std::filesystem::directory_iterator it(repo_build_root, iter_ec);
            for (const std::filesystem::directory_iterator end{}; !iter_ec && it != end; it.increment(iter_ec))
            {
                std::error_code dir_ec;
                if (it->is_directory(dir_ec) && !dir_ec)
                {
                    candidates.push_back(it->path());
                }
            }
            std::sort(candidates.begin(), candidates.end());

            for (const auto& build_dir : candidates)
            {
                const std::string name = utf8_string(build_dir.filename());
                if (name.empty() || name.front() == '.' || claimed.contains(Platform::path_key(name)))
                {
                    continue; // a hidden dir (.gate-lock) or a live worktree's own build dir
                }

                OrphanBuildEntry entry;
                entry.build_dir = build_dir;
                const auto finish = [&report](OrphanBuildEntry&& done) {
                    if (done.state == "reapable" || done.state == "reaped" || done.state == "failed")
                    {
                        report.orphans_reapable++;
                        report.reapable_bytes += done.bytes.value_or(0);
                        report.bytes_freed += done.bytes_freed;
                        if (done.state == "reaped")
                        {
                            report.orphans_reaped++;
                        }
                        else if (done.state == "failed")
                        {
                            report.orphans_failed++;
                        }
                    }
                    report.orphans.push_back(std::move(done));
                };

                if (is_primary_checkout_build_dir_slug(repo_dir_name, name))
                {
                    entry.state = "skip";
                    entry.reason = "the primary checkout's own central build dir -- never touched";
                    finish(std::move(entry));
                    continue;
                }
                if (is_hardcoded_protected_build_dir_slug(name))
                {
                    entry.state = "skip";
                    entry.reason = "hardcoded protected slug (owner keep-list)";
                    finish(std::move(entry));
                    continue;
                }
                if (is_reparse_point(build_dir) || !resolves_under(root, build_dir))
                {
                    entry.state = "skip";
                    entry.reason = "a reparse point or outside the build root -- never touched";
                    finish(std::move(entry));
                    continue;
                }
                // The would-be worktree path this build dir used to serve.
                const auto capped = former_by_capped_name.find(Platform::path_key(name));
                const std::filesystem::path former_worktree =
                    capped != former_by_capped_name.end() ? capped->second : worktree_root / path_from_utf8(name);
                std::error_code former_ec;
                if (std::filesystem::exists(former_worktree, former_ec) || former_ec)
                {
                    entry.state = "skip";
                    entry.reason = "a directory " + utf8_string(former_worktree) + " exists but is not a registered worktree -- left for manual review";
                    finish(std::move(entry));
                    continue;
                }
                const SessionAgeVerdict owner =
                    classify_session_age(normalize_for_join(former_worktree), records, now, pid_alive, options.older_than_hours);
                if (!owner.session_ids.empty() && (owner.state == "live" || owner.state == "skip"))
                {
                    entry.state = owner.state;
                    entry.reason = "a session row still references the former worktree: " + owner.reason;
                    finish(std::move(entry));
                    continue;
                }
                const auto idle = shallow_idle_days(build_dir, now);
                if (!idle)
                {
                    entry.state = "skip";
                    entry.reason = "orphan build dir whose own age could not be read -- left alone";
                    finish(std::move(entry));
                    continue;
                }
                entry.idle_days = *idle;
                if (*idle < options.unowned_older_than_days)
                {
                    entry.state = "young";
                    entry.reason = "orphan build dir (no worktree); idle " + format_days(*idle) + " (< " +
                        format_days(options.unowned_older_than_days) + " threshold)";
                    finish(std::move(entry));
                    continue;
                }
                const auto use = dir_in_use(former_worktree, build_dir, /*fresh=*/false);
                if (!use || !use->empty())
                {
                    entry.state = use ? "live" : "skip";
                    entry.reason = use ? "in use: " + *use : "could not tell whether a process works inside it -- left alone";
                    finish(std::move(entry));
                    continue;
                }
                if (options.measure_sizes)
                {
                    entry.bytes = worktree_disk_usage_bytes(build_dir);
                }
                const std::string reason = "orphan build dir (no worktree of that name); idle " + format_days(*idle) + ", nothing running in it";
                if (options.dry_run)
                {
                    entry.state = "reapable";
                    entry.reason = reason + " -- would be removed";
                    finish(std::move(entry));
                    continue;
                }
                if (options.should_stop && options.should_stop())
                {
                    entry.state = "skip";
                    entry.reason = "stop requested (daemon shutting down) -- not reaped this pass";
                    finish(std::move(entry));
                    continue;
                }
                if (options.refresh_records)
                {
                    const auto fresh = options.refresh_records();
                    if (!fresh)
                    {
                        entry.state = "skip";
                        entry.reason = "could not re-read session rows right before deleting -- skipped";
                        finish(std::move(entry));
                        continue;
                    }
                    const SessionAgeVerdict recheck =
                        classify_session_age(normalize_for_join(former_worktree), *fresh, now, pid_alive, options.older_than_hours);
                    if (!recheck.session_ids.empty() && (recheck.state == "live" || recheck.state == "skip"))
                    {
                        entry.state = recheck.state;
                        entry.reason = "re-checked before deleting: " + recheck.reason;
                        finish(std::move(entry));
                        continue;
                    }
                }
                const auto use_now = dir_in_use(former_worktree, build_dir, /*fresh=*/true);
                if (!use_now || !use_now->empty())
                {
                    entry.state = use_now ? "live" : "skip";
                    entry.reason = use_now ? "re-checked before deleting, in use: " + *use_now
                                           : "re-checked before deleting: could not tell whether a process works inside it -- left alone";
                    finish(std::move(entry));
                    continue;
                }
                if (is_reparse_point(build_dir) || !resolves_under(root, build_dir))
                {
                    entry.state = "skip";
                    entry.reason = "no longer passes its guards -- left in place";
                    finish(std::move(entry));
                    continue;
                }
                if (remove_directory_with_retry(build_dir))
                {
                    entry.state = "reaped";
                    entry.bytes_freed = entry.bytes.value_or(0);
                    entry.reason = reason + " -- removed";
                }
                else
                {
                    entry.state = "failed";
                    entry.reason = reason + " -- delete failed after retries, left in place";
                }
                finish(std::move(entry));
            }
        }
    } // namespace

    std::expected<SessionAgeReapReport, Error> reap_terminal_session_worktrees(
        const std::filesystem::path& repo_root, const std::vector<SessionAgeRecord>& records, const SessionAgeReapOptions& options)
    {
        if (!(options.older_than_hours > 0.0))
        {
            return std::unexpected(Error{
                .code = 0,
                .message = "reap_terminal_session_worktrees: older_than_hours must be > 0 (0 means the session reaper is off)"});
        }

        if (options.include_unowned && !(options.unowned_older_than_days > 0.0))
        {
            return std::unexpected(Error{
                .code = 0, .message = "reap_terminal_session_worktrees: unowned_older_than_days must be > 0 when include_unowned is set"});
        }

        SessionAgeReapReport report;
        report.repo_root = repo_root;
        report.dry_run = options.dry_run;
        report.older_than_hours = options.older_than_hours;
        report.include_unowned = options.include_unowned;
        report.unowned_older_than_days = options.include_unowned ? options.unowned_older_than_days : 0.0;

        auto listed = list_worktrees(repo_root);
        if (!listed)
        {
            return std::unexpected(listed.error());
        }

        const auto now = options.now.value_or(std::chrono::system_clock::now());
        const std::function<bool(std::int64_t)> pid_alive =
            options.pid_alive ? options.pid_alive : std::function<bool(std::int64_t)>(is_local_pid_alive);
        const std::string normalized_repo_root = normalize_for_join(repo_root);
        // The slot is named after the main checkout, not repo_root's leaf.
        const std::filesystem::path naming_root = worktree_naming_root(repo_root, *listed);
        const std::filesystem::path worktree_root = central_worktrees_root() / path_from_utf8(repo_worktree_subdir_name(naming_root));
        const std::string normalized_worktree_root = normalize_for_join(worktree_root);

        const auto finish = [&report](SessionAgeReapEntry&& entry) {
            if (entry.unowned)
            {
                report.unowned++;
            }
            if (entry.state == "live")
            {
                report.live++;
            }
            else if (entry.state == "young")
            {
                report.young++;
            }
            else if (entry.state == "skip")
            {
                report.skipped++;
                if (entry.outside_root)
                {
                    report.outside_root++;
                }
            }
            else
            {
                report.reapable++; // reapable | reaped | failed
                if (entry.unowned)
                {
                    report.unowned_reapable++;
                }
                if (entry.state == "reaped")
                {
                    report.reaped++;
                }
                else if (entry.state == "failed")
                {
                    report.failed++;
                }
                report.reapable_bytes += entry.checkout_bytes.value_or(0) + entry.build_bytes.value_or(0);
                report.bytes_freed += entry.bytes_freed;
            }
            report.entries.push_back(std::move(entry));
        };

        // Steps (7)-(9) of a real pass, shared by the owned and the
        // include_unowned paths: unlink the build junction first (never
        // follow it), `git worktree remove --force`, verify the branch is
        // still there, then delete the exact build dir -- re-derived by
        // `derive_build_dir` right before the delete and compared with the
        // one classified. Fills `entry`; the caller finishes it.
        const auto remove_worktree_and_build_dir = [&](SessionAgeReapEntry& entry, const WorktreeListEntry& worktree,
                                                       const std::string& reason_prefix, const std::string& dirty_note,
                                                       const std::function<std::filesystem::path(const std::filesystem::path&)>& derive_build_dir,
                                                       bool detached_head_is_reachable) {
            // A tree another
            // process holds is refused before the junction unlink -- nothing removed.
            if (auto in_use = worktree_folder_in_use(worktree.path))
            {
                kaarne::append_server_log_line("worktree-remove failed path=" + utf8_string(worktree.path) + " reason=" + *in_use);
                entry.state = "failed";
                entry.reason = "git worktree remove failed: " + *in_use + " -- build dir left in place";
                return;
            }
            const std::filesystem::path build_link = worktree.path / "build";
            if (is_reparse_point(build_link))
            {
                std::error_code unlink_ec;
                std::filesystem::remove(build_link, unlink_ec);
                if (is_reparse_point(build_link))
                {
                    entry.state = "failed";
                    entry.reason = "could not unlink the build link (" + unlink_ec.message() + ") -- nothing removed";
                    return;
                }
            }
            auto removed = remove_worktree(repo_root, worktree.path);
            if (!removed)
            {
                entry.state = "failed";
                entry.reason = "git worktree remove failed: " + removed.error().message + " -- build dir left in place";
                return;
            }
            entry.worktree_removed = true;
            entry.bytes_freed += entry.checkout_bytes.value_or(0);

            // The branch must still be there (git worktree remove never
            // deletes one -- verified, not assumed).
            if (worktree.branch.empty())
            {
                entry.branch_preserved = detached_head_is_reachable;
            }
            else
            {
                auto branch_check = run_git(repo_root, {"rev-parse", "--verify", "--quiet", "refs/heads/" + worktree.branch});
                entry.branch_preserved = branch_check && branch_check->first == 0;
            }

            std::string build_note;
            std::error_code build_exists_ec;
            if (std::filesystem::exists(entry.build_dir, build_exists_ec) && !build_exists_ec)
            {
                if (derive_build_dir(worktree.path) != entry.build_dir)
                {
                    build_note = "; build dir no longer passes its guards -- left in place";
                }
                else if (remove_directory_with_retry(entry.build_dir))
                {
                    entry.build_dir_removed = true;
                    entry.bytes_freed += entry.build_bytes.value_or(0);
                }
                else
                {
                    build_note = "; build dir delete failed after retries -- left in place";
                }
            }

            entry.state = "reaped";
            const std::string branch_text = worktree.branch.empty() ? std::string("detached HEAD (reachable from a ref)")
                                                                      : "branch " + worktree.branch;
            entry.reason = reason_prefix + " -- worktree removed, " + branch_text +
                (entry.branch_preserved ? " kept" : " NOT FOUND after removal (check the repo)") +
                (entry.build_dir_removed ? ", build dir removed" : "") + build_note + dirty_note;
        };

        // Lazily captured, once per pass (a fresh capture right before each
        // real deletion): the default `dir_in_use`.
        std::optional<ProcessUsageSnapshot> process_snapshot;
        const auto dir_in_use = [&](const std::filesystem::path& worktree_path, const std::filesystem::path& build_dir,
                                    bool fresh) -> std::optional<std::string> {
            if (options.dir_in_use)
            {
                return options.dir_in_use(worktree_path, build_dir);
            }
            if (fresh || !process_snapshot)
            {
                process_snapshot = capture_process_usage();
            }
            if (!process_snapshot->ok)
            {
                return std::nullopt;
            }
            return describe_process_use(*process_snapshot, {{"worktree", worktree_path}, {"build dir", build_dir}});
        };

        for (const auto& worktree : *listed)
        {
            const std::string normalized_path = normalize_for_join(worktree.path);
            if (normalized_path == normalized_repo_root)
            {
                continue; // never the main checkout
            }

            SessionAgeReapEntry entry;
            entry.worktree_path = worktree.path;
            entry.branch = worktree.branch;

            // (1) Roots: strictly under this repo's own worktree-root slot,
            // lexically AND resolved, and never itself a reparse point --
            // checked before ANY other filesystem/git call on the path.
            const bool lexically_under = normalized_path.size() > normalized_worktree_root.size() &&
                normalized_path.compare(0, normalized_worktree_root.size(), normalized_worktree_root) == 0 &&
                normalized_path[normalized_worktree_root.size()] == '/';
            if (!lexically_under || is_reparse_point(worktree.path) || !resolves_under(worktree_root, worktree.path))
            {
                entry.state = "skip";
                entry.outside_root = !lexically_under;
                entry.reason = "outside the configured worktree root (or a reparse point) -- never touched";
                finish(std::move(entry));
                continue;
            }

            // (2) Ownership, liveness and age.
            const SessionAgeVerdict verdict =
                classify_session_age(normalized_path, records, now, pid_alive, options.older_than_hours);
            entry.session_ids = verdict.session_ids;
            entry.terminal_age_hours = verdict.age_hours;

            // A registration whose
            // directory is gone is never scanned (no git spawn in a
            // nonexistent cwd, which would land in "could not read git
            // status") and is reported as what it is: prunable. Nothing is
            // deleted or pruned here; `git worktree prune` is the user's.
            // Never makes anything MORE deletable: a missing entry was
            // never reapable before either.
            std::error_code missing_ec;
            if (!std::filesystem::exists(worktree.path, missing_ec) && !missing_ec)
            {
                entry.state = "skip";
                entry.reason = std::string("directory missing -- prunable git registration (`git worktree prune` clears it); "
                                           "nothing on disk to reap") +
                    (verdict.state == "live" ? " [an owning session is still live]" : "");
                report.missing++;
                finish(std::move(entry));
                continue;
            }

            if (verdict.session_ids.empty())
            {
                entry.unowned = true;
                entry.build_dir = unowned_reap_build_dir(worktree.path);
                if (!options.include_unowned)
                {
                    entry.state = verdict.state;
                    entry.reason = verdict.reason;
                    finish(std::move(entry));
                    continue;
                }

                // ---- include_unowned -- see the option's comment.
                const std::string leaf = utf8_string(worktree.path.filename());
                // A row whose working_dir lies INSIDE the tree (a sub-directory
                // launch) owns it just as much as an exact match.
                const auto row_is_inside = [&normalized_path](const SessionAgeRecord& record) {
                    if (record.working_dir.empty())
                    {
                        return false;
                    }
                    const std::string row_path = normalize_for_join(path_from_utf8(record.working_dir));
                    return row_path.size() > normalized_path.size() && row_path.compare(0, normalized_path.size(), normalized_path) == 0 &&
                        row_path[normalized_path.size()] == '/';
                };
                if (const auto inside = std::find_if(records.begin(), records.end(), row_is_inside); inside != records.end())
                {
                    entry.state = "skip";
                    entry.session_ids.push_back(inside->session_id);
                    entry.reason = "session " + inside->session_id + " works inside this tree -- left alone";
                    finish(std::move(entry));
                    continue;
                }
                if (leaf.empty() || leaf.front() == '.' || is_hardcoded_protected_build_dir_slug(leaf))
                {
                    entry.state = "skip";
                    entry.reason = leaf.empty() || leaf.front() == '.' ? "hidden or unnamed directory -- never touched"
                                                                         : "hardcoded protected slug (owner keep-list)";
                    finish(std::move(entry));
                    continue;
                }
                if (entry.build_dir.empty())
                {
                    entry.state = "skip";
                    entry.reason = "no provably safe central build dir derivable -- left alone";
                    finish(std::move(entry));
                    continue;
                }
                const auto sharing = std::find_if(listed->begin(), listed->end(), [&](const WorktreeListEntry& other) {
                    return normalize_for_join(other.path) != normalized_path &&
                        (central_build_dir_candidate(other.path) == entry.build_dir || central_build_dir_uncapped(other.path) == entry.build_dir);
                });
                if (sharing != listed->end())
                {
                    entry.state = "skip";
                    entry.reason = "its build dir is also the central build dir of " + utf8_string(sharing->path) + " -- left alone";
                    finish(std::move(entry));
                    continue;
                }
                const auto idle = unowned_worktree_idle_days(worktree.path, entry.build_dir, now);
                if (!idle)
                {
                    entry.state = "skip";
                    entry.reason = "no session row owns it and its own age could not be read -- left alone";
                    finish(std::move(entry));
                    continue;
                }
                entry.idle_days = *idle;
                if (*idle < options.unowned_older_than_days)
                {
                    entry.state = "young";
                    entry.reason = "no session row owns it; idle " + format_days(*idle) + " (< " + format_days(options.unowned_older_than_days) +
                        " threshold)";
                    finish(std::move(entry));
                    continue;
                }
                bool detached_head_is_reachable = false;
                if (worktree.branch.empty())
                {
                    auto containing =
                        run_git(worktree.path, {"for-each-ref", "--count=1", "--contains", "HEAD", "refs/heads", "refs/remotes", "refs/tags"});
                    detached_head_is_reachable = containing && containing->first == 0 && !containing->second.empty();
                    if (!detached_head_is_reachable)
                    {
                        entry.state = "skip";
                        entry.reason = "detached HEAD not reachable from any branch or tag -- its commits would be lost, left for manual review";
                        finish(std::move(entry));
                        continue;
                    }
                }
                else if (!is_kaarne_branch(worktree.branch))
                {
                    entry.state = "skip";
                    entry.reason = "no session row owns it and " + unmanaged_branch_reason(worktree.branch);
                    finish(std::move(entry));
                    continue;
                }
                const std::filesystem::path unowned_build_link = worktree.path / "build";
                if (is_reparse_point(unowned_build_link))
                {
                    std::error_code read_ec;
                    const std::filesystem::path target = std::filesystem::read_symlink(unowned_build_link, read_ec);
                    if (read_ec || target.empty() ||
                        normalize_for_link_compare(target.is_absolute() ? target : (worktree.path / target)) !=
                            normalize_for_link_compare(entry.build_dir))
                    {
                        entry.state = "skip";
                        entry.reason = "build link points somewhere other than its own central build dir -- left for manual review";
                        finish(std::move(entry));
                        continue;
                    }
                }
                const auto use = dir_in_use(worktree.path, entry.build_dir, /*fresh=*/false);
                if (!use)
                {
                    entry.state = "skip";
                    entry.reason = "could not tell whether a process works inside it -- left alone";
                    finish(std::move(entry));
                    continue;
                }
                if (!use->empty())
                {
                    entry.state = "live";
                    entry.reason = "in use: " + *use;
                    finish(std::move(entry));
                    continue;
                }
                const auto uncommitted = count_uncommitted_paths(worktree.path);
                if (!uncommitted)
                {
                    entry.state = "skip";
                    entry.reason = "could not read git status (" + uncommitted.error().message + ") -- left alone";
                    finish(std::move(entry));
                    continue;
                }
                if (*uncommitted > 0 && !options.include_dirty)
                {
                    entry.state = "skip";
                    entry.reason = "uncommitted work (" + std::to_string(*uncommitted) +
                        " path(s)) -- kept; `" + Brand::brand_command("--reap-worktrees --include-dirty` reaps it anyway");
                    finish(std::move(entry));
                    continue;
                }
                if (options.measure_sizes)
                {
                    entry.checkout_bytes = worktree_disk_usage_bytes(worktree.path);
                    std::error_code build_exists_ec;
                    entry.build_bytes = (std::filesystem::exists(entry.build_dir, build_exists_ec) && !build_exists_ec)
                        ? worktree_disk_usage_bytes(entry.build_dir)
                        : 0;
                }
                const std::string reason_prefix = "no session row owns it; idle " + format_days(*idle) + ", nothing running in it";
                const std::string dirty_note =
                    *uncommitted > 0 ? " (" + std::to_string(*uncommitted) + " uncommitted path(s) will be lost)" : "";
                if (options.dry_run)
                {
                    entry.state = "reapable";
                    entry.reason = reason_prefix + " -- would remove the worktree (" +
                        (worktree.branch.empty() ? std::string("detached HEAD, reachable from a ref") : "branch " + worktree.branch + " kept") +
                        ") and its build dir" + dirty_note;
                    finish(std::move(entry));
                    continue;
                }
                if (options.should_stop && options.should_stop())
                {
                    entry.state = "skip";
                    entry.reason = "stop requested (daemon shutting down) -- not reaped this pass";
                    finish(std::move(entry));
                    continue;
                }
                // Re-check everything that can change under a long pass,
                // right before the delete.
                if (options.refresh_records)
                {
                    const auto fresh = options.refresh_records();
                    if (!fresh)
                    {
                        entry.state = "skip";
                        entry.reason = "could not re-read session rows right before deleting -- skipped";
                        finish(std::move(entry));
                        continue;
                    }
                    const auto owned_now = std::find_if(fresh->begin(), fresh->end(), [&](const SessionAgeRecord& record) {
                        return !record.working_dir.empty() &&
                            (normalize_for_join(path_from_utf8(record.working_dir)) == normalized_path || row_is_inside(record));
                    });
                    if (owned_now != fresh->end())
                    {
                        entry.state = "skip";
                        entry.session_ids.push_back(owned_now->session_id);
                        entry.reason = "re-checked before deleting: session " + owned_now->session_id + " now owns it -- left alone";
                        finish(std::move(entry));
                        continue;
                    }
                }
                const auto use_now = dir_in_use(worktree.path, entry.build_dir, /*fresh=*/true);
                if (!use_now || !use_now->empty())
                {
                    entry.state = use_now ? "live" : "skip";
                    entry.reason = use_now ? "re-checked before deleting, in use: " + *use_now
                                           : "re-checked before deleting: could not tell whether a process works inside it -- left alone";
                    finish(std::move(entry));
                    continue;
                }
                if (const auto recount = count_uncommitted_paths(worktree.path); !recount || (*recount > 0 && !options.include_dirty))
                {
                    entry.state = "skip";
                    entry.reason = "re-checked before deleting: the tree changed or its status is unreadable -- left alone";
                    finish(std::move(entry));
                    continue;
                }
                remove_worktree_and_build_dir(entry, worktree, reason_prefix, dirty_note, unowned_reap_build_dir, detached_head_is_reachable);
                finish(std::move(entry));
                continue;
            }

            if (verdict.state != "candidate")
            {
                entry.state = verdict.state;
                entry.reason = verdict.reason;
                finish(std::move(entry));
                continue;
            }

            // (3) Name guards -- only what Kaarne itself provisioned.
            const std::string leaf = utf8_string(worktree.path.filename());
            if (is_hardcoded_protected_build_dir_slug(leaf))
            {
                entry.state = "skip";
                entry.reason = "hardcoded protected slug (owner keep-list)";
                finish(std::move(entry));
                continue;
            }
            if (!is_canonical_session_build_dir_name(leaf))
            {
                entry.state = "skip";
                entry.reason = "non-canonical name -- not Kaarne-provisioned, left for manual review";
                finish(std::move(entry));
                continue;
            }
            if (worktree.branch.empty())
            {
                entry.state = "skip";
                entry.reason = "detached HEAD -- no branch would preserve its commits, left for manual review";
                finish(std::move(entry));
                continue;
            }
            if (!is_kaarne_branch(worktree.branch))
            {
                entry.state = "skip";
                entry.reason = unmanaged_branch_reason(worktree.branch);
                finish(std::move(entry));
                continue;
            }

            // (4) The exact build dir, and the build link must point at it.
            entry.build_dir = session_reap_build_dir(worktree.path);
            if (entry.build_dir.empty())
            {
                entry.state = "skip";
                entry.reason = "no provably session-owned central build dir derivable -- left alone";
                finish(std::move(entry));
                continue;
            }
            const std::filesystem::path build_link = worktree.path / "build";
            if (is_reparse_point(build_link))
            {
                std::error_code read_ec;
                const std::filesystem::path target = std::filesystem::read_symlink(build_link, read_ec);
                if (read_ec || target.empty() ||
                    normalize_for_link_compare(target.is_absolute() ? target : (worktree.path / target)) !=
                        normalize_for_link_compare(entry.build_dir))
                {
                    entry.state = "skip";
                    entry.reason = "build link points somewhere other than its own central build dir -- left for manual review";
                    finish(std::move(entry));
                    continue;
                }
            }

            // (5) Uncommitted work. The read-only census pays for each
            // `git status` from a budget; past it the tree is reported, not examined.
            if (options.git_status_budget != nullptr && !options.git_status_budget->try_take())
            {
                entry.state = "skip";
                entry.not_examined = true;
                entry.reason = std::string("not examined: ") +
                    (options.git_status_budget->time_exhausted ? "the census time bound passed"
                                                               : "the census git cap of " + std::to_string(options.git_status_budget->max_spawns) +
                            " spawns was reached") +
                    " before its `git status`; aged and canonical, uncommitted work unknown (`" +
                    Brand::brand_command("--reap-worktrees --dry-run` examines every tree)");
                report.not_examined++;
                finish(std::move(entry));
                continue;
            }
            const auto uncommitted = count_uncommitted_paths(worktree.path);
            if (!uncommitted)
            {
                entry.state = "skip";
                entry.reason = "could not read git status (" + uncommitted.error().message + ") -- left alone";
                finish(std::move(entry));
                continue;
            }
            if (*uncommitted > 0 && !options.include_dirty)
            {
                entry.state = "skip";
                entry.reason = "uncommitted work (" + std::to_string(*uncommitted) +
                    " path(s)) -- kept; `" + Brand::brand_command("--reap-worktrees --include-dirty` reaps it anyway");
                finish(std::move(entry));
                continue;
            }

            if (options.measure_sizes && options.git_status_budget != nullptr && options.git_status_budget->time_is_up())
            {
                report.sizes_not_measured++; // The walk is bounded by the same time bound as the git
            }
            else if (options.measure_sizes)
            {
                entry.checkout_bytes = worktree_disk_usage_bytes(worktree.path);
                std::error_code build_exists_ec;
                entry.build_bytes = (std::filesystem::exists(entry.build_dir, build_exists_ec) && !build_exists_ec)
                    ? worktree_disk_usage_bytes(entry.build_dir)
                    : 0;
            }

            const std::string dirty_note = *uncommitted > 0 ? " (" + std::to_string(*uncommitted) + " uncommitted path(s) will be lost)" : "";
            if (options.dry_run)
            {
                entry.state = "reapable";
                entry.reason = verdict.reason + " -- would remove the worktree (branch " + worktree.branch + " kept) and its build dir" +
                    dirty_note;
                finish(std::move(entry));
                continue;
            }

            // REAL PASS. (6) Stop requested? Then nothing more is deleted.
            if (options.should_stop && options.should_stop())
            {
                entry.state = "skip";
                entry.reason = "stop requested (daemon shutting down) -- not reaped this pass";
                finish(std::move(entry));
                continue;
            }
            // Re-read the rows right before deleting.
            if (options.refresh_records)
            {
                const auto fresh = options.refresh_records();
                if (!fresh)
                {
                    entry.state = "skip";
                    entry.reason = "could not re-read session rows right before deleting -- skipped";
                    finish(std::move(entry));
                    continue;
                }
                const SessionAgeVerdict recheck = classify_session_age(normalized_path, *fresh,
                    options.now.value_or(std::chrono::system_clock::now()), pid_alive, options.older_than_hours);
                if (recheck.state != "candidate")
                {
                    entry.state = recheck.state;
                    entry.session_ids = recheck.session_ids;
                    entry.terminal_age_hours = recheck.age_hours;
                    entry.reason = "re-checked before deleting: " + recheck.reason;
                    finish(std::move(entry));
                    continue;
                }
            }

            // (7)-(9) Unlink the build junction, remove the worktree, verify
            // the branch, delete the exact build dir.
            remove_worktree_and_build_dir(entry, worktree, verdict.reason, dirty_note, session_reap_build_dir, /*detached_head_is_reachable=*/false);
            finish(std::move(entry));
        }

        if (options.include_unowned)
        {
            reap_orphan_build_dirs(naming_root, worktree_root, *listed, records, options, now, pid_alive, dir_in_use, report); // named like the worktree slot
        }

        if (options.list_branches)
        {
            report.branches_listed = true;
            auto branches = list_kaarne_branches(repo_root);
            if (!branches)
            {
                report.branches_error = branches.error().message;
            }
            else
            {
                for (auto& branch : *branches)
                {
                    ReapBranchEntry row{.name = std::move(branch.name), .sha = std::move(branch.sha)};
                    bool has_session = false;
                    const auto checked_out =
                        std::find_if(listed->begin(), listed->end(), [&](const WorktreeListEntry& worktree) { return worktree.branch == row.name; });
                    if (checked_out != listed->end())
                    {
                        row.worktree_path = checked_out->path;
                        has_session = !classify_session_age(normalize_for_join(checked_out->path), records, now, pid_alive, options.older_than_hours)
                                           .session_ids.empty();
                    }
                    row.record = has_session ? "session" : (options.commit_attested && options.commit_attested(row.sha) ? "attestation" : "none");
                    ++report.branches_new_prefix;
                    report.branches_without_record += row.record == "none" ? 1 : 0;
                    report.branches.push_back(std::move(row));
                }
            }
        }

        return report;
    }

    SessionAgeIndex index_session_age_records_by_working_dir(const std::vector<SessionAgeRecord>& records)
    {
        SessionAgeIndex index;
        for (const auto& record : records)
        {
            if (!record.working_dir.empty())
            {
                index[normalize_for_join(path_from_utf8(record.working_dir))].push_back(record);
            }
        }
        return index;
    }

    BoardWorktreeState classify_worktree_for_board(
        const std::filesystem::path& worktree_path, std::string_view branch, bool clean, const SessionAgeIndex& index,
        double older_than_hours, std::optional<std::chrono::system_clock::time_point> now,
        const std::function<bool(std::int64_t)>& pid_alive)
    {
        static const std::vector<SessionAgeRecord> kNoRecords;
        const std::string normalized_path = normalize_for_join(worktree_path);
        const auto owned = index.find(normalized_path);
        const SessionAgeVerdict verdict = classify_session_age(
            normalized_path, owned != index.end() ? owned->second : kNoRecords, now.value_or(std::chrono::system_clock::now()),
            pid_alive ? pid_alive : std::function<bool(std::int64_t)>(&is_local_pid_alive), older_than_hours);

        BoardWorktreeState state;
        state.session_ids = verdict.session_ids;
        state.terminal_age_hours = verdict.age_hours;
        state.state = verdict.state;
        state.reason = verdict.reason;
        if (verdict.state != "candidate")
        {
            return state;
        }

        // The reaper's guards after the age rule, in its own order, minus the ones that need a spawn or a probe the
        // route does not make (process-in-use, build-link target): the word says "would be reaped", the reaper still
        // re-checks everything before it deletes.
        const std::string leaf = utf8_string(worktree_path.filename());
        state.state = "skip";
        if (is_hardcoded_protected_build_dir_slug(leaf))
        {
            state.reason = "hardcoded protected slug (owner keep-list)";
        }
        else if (!is_canonical_session_build_dir_name(leaf))
        {
            state.reason = "non-canonical name -- not Kaarne-provisioned, left for manual review";
        }
        else if (branch.empty())
        {
            state.reason = "detached HEAD -- no branch would preserve its commits, left for manual review";
        }
        else if (!is_kaarne_branch(branch))
        {
            state.reason = unmanaged_branch_reason(branch);
        }
        else if (session_reap_build_dir(worktree_path).empty())
        {
            state.reason = "no provably session-owned central build dir derivable -- left alone";
        }
        else if (!clean)
        {
            state.reason = "uncommitted work (or its status could not be read) -- kept";
        }
        else
        {
            state.state = "reapable";
            state.reason = verdict.reason + " -- would remove the worktree (branch " + std::string(branch) + " kept) and its build dir";
        }
        return state;
    }

    std::string format_session_age_reap_table(const SessionAgeReapReport& report)
    {
        std::ostringstream out;
        out << std::fixed << std::setprecision(2);
        out << (report.dry_run ? "DRY RUN -- nothing below was deleted" : "REAL PASS") << " -- repo " << utf8_string(report.repo_root)
            << ", terminal for >= " << report.older_than_hours << "h\n";
        out << "state | terminal age(h) | checkout(MB) | build(MB) | worktree | sessions | reason\n";
        const auto mb_or_unknown = [](const std::optional<std::uint64_t>& bytes) {
            if (!bytes)
            {
                return std::string("?");
            }
            std::ostringstream text;
            text << std::fixed << std::setprecision(2) << bytes_to_mb(*bytes);
            return text.str();
        };
        for (const auto& entry : report.entries)
        {
            std::string sessions;
            for (const auto& id : entry.session_ids)
            {
                sessions += (sessions.empty() ? "" : ",") + id;
            }
            out << entry.state << " | ";
            if (entry.terminal_age_hours < 0)
            {
                out << "-";
            }
            else
            {
                out << entry.terminal_age_hours;
            }
            out << " | " << mb_or_unknown(entry.checkout_bytes) << " | " << mb_or_unknown(entry.build_bytes) << " | "
                << utf8_string(entry.worktree_path) << " | " << (sessions.empty() ? "-" : sessions) << " | " << entry.reason << "\n";
        }
        if (report.include_unowned)
        {
            out << "orphan build dirs (no worktree of that name) -- state | idle(d) | size(MB) | build dir | reason\n";
            for (const auto& orphan : report.orphans)
            {
                out << orphan.state << " | ";
                if (orphan.idle_days < 0)
                {
                    out << "-";
                }
                else
                {
                    out << orphan.idle_days;
                }
                out << " | " << mb_or_unknown(orphan.bytes) << " | " << utf8_string(orphan.build_dir) << " | " << orphan.reason << "\n";
            }
        }
        if (report.branches_listed)
        {
            // Each row carries the FULL commit -- a confirmed line of the user's list file for --delete-listed-branches is
            // "<commit> refs/heads/<name>".
            out << "branches under " << Brand::kBranchPrefix << " -- name | commit | worktree | record | status\n";
            for (const auto& branch : report.branches)
            {
                out << branch.name << " | " << branch.sha << " | "
                    << (branch.worktree_path.empty() ? std::string("-") : utf8_string(branch.worktree_path)) << " | " << branch.record << " | "
                    << "managed\n";
            }
            if (!report.branches_error.empty())
            {
                out << "branch listing failed: " << report.branches_error << "\n";
            }
            out << "branches: " << Brand::kBranchPrefix << "=" << report.branches_new_prefix << " no_record=" << report.branches_without_record
                << " (reported only: no reaper deletes a branch; a branch leaves only through an owner-confirmed list file, "
                   "--reap-worktrees --delete-listed-branches <file> --repo <root>)\n";
        }
        out << "summary: worktrees=" << report.entries.size() << " live=" << report.live << " young=" << report.young
            << " skipped=" << report.skipped << " reapable=" << report.reapable << " reaped=" << report.reaped
            << " failed=" << report.failed << " reapable_mb=" << bytes_to_mb(report.reapable_bytes)
            << " freed_mb=" << bytes_to_mb(report.bytes_freed) << "\n";
        if (report.include_unowned)
        {
            out << "unowned (include-unowned, idle >= " << report.unowned_older_than_days << "d): unowned=" << report.unowned
                << " unowned_reapable=" << report.unowned_reapable << " orphan_build_dirs_reapable=" << report.orphans_reapable
                << " orphan_build_dirs_reaped=" << report.orphans_reaped << " orphan_build_dirs_failed=" << report.orphans_failed
                << " (reapable_mb/freed_mb above include them)\n";
        }
        return out.str();
    }

    // ======================================================================
    // The list-driven
    // branch deleter. See Worktree.hpp. Reads the whole file first; a single
    // malformed line refuses the file before any git call. Then read-only
    // listings (target, refs, merged refs, worktrees), then one
    // compare-and-delete per qualifying line. Never selects by prefix.
    // ======================================================================
    namespace
    {
        [[nodiscard]] bool is_full_hex_sha(std::string_view text)
        {
            return text.size() == 40 &&
                std::all_of(text.begin(), text.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); });
        }

        [[nodiscard]] std::string lowercase_ascii(std::string text)
        {
            for (char& c : text)
            {
                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            }
            return text;
        }

        // A conservative subset of git's check-ref-format for a branch ref: "" when `ref` is acceptable, else the reason.
        [[nodiscard]] std::string listed_ref_problem(std::string_view ref)
        {
            constexpr std::string_view kHeads = "refs/heads/";
            if (!ref.starts_with(kHeads) || ref.size() == kHeads.size())
            {
                return "the ref must be a full branch ref refs/heads/<name>";
            }
            if (ref.find("..") != std::string_view::npos || ref.find("//") != std::string_view::npos || ref.find("@{") != std::string_view::npos ||
                ref.back() == '/' || ref.back() == '.' || ref.ends_with(".lock"))
            {
                return "not a valid branch ref name";
            }
            for (const char c : ref)
            {
                const auto byte = static_cast<unsigned char>(c);
                if (byte < 0x20 || byte == 0x7f || c == ' ' || c == '~' || c == '^' || c == ':' || c == '?' || c == '*' || c == '[' || c == '\\')
                {
                    return "not a valid branch ref name";
                }
            }
            return {};
        }

        [[nodiscard]] std::string short_sha12(const std::string& sha)
        {
            return sha.substr(0, 12);
        }

        [[nodiscard]] std::string last_output_line(const std::string& text)
        {
            std::string trimmed = text;
            while (!trimmed.empty() && (trimmed.back() == '\n' || trimmed.back() == '\r' || trimmed.back() == ' '))
            {
                trimmed.pop_back();
            }
            const auto cut = trimmed.find_last_of('\n');
            return cut == std::string::npos ? trimmed : trimmed.substr(cut + 1);
        }

        // "<40-hex> refs/heads/<name>" lines -> ref -> sha. Strict: any other line is an error (git's combined stream).
        [[nodiscard]] std::expected<std::map<std::string, std::string>, Error> read_branch_refs(const std::filesystem::path& repo_root,
            const std::vector<std::string>& args, const std::string& what)
        {
            auto out = run_git(repo_root, args);
            if (!out)
            {
                return std::unexpected(out.error());
            }
            if (out->first != 0)
            {
                return std::unexpected(Error{.code = 0, .message = what + ": git exited " + std::to_string(out->first) + ": " + last_output_line(out->second)});
            }
            std::map<std::string, std::string> refs;
            std::istringstream lines(out->second);
            std::string line;
            while (std::getline(lines, line))
            {
                if (!line.empty() && line.back() == '\r')
                {
                    line.pop_back();
                }
                if (line.empty())
                {
                    continue;
                }
                const auto space = line.find(' ');
                if (space == std::string::npos || !is_full_hex_sha(std::string_view(line).substr(0, space)) ||
                    !std::string_view(line).substr(space + 1).starts_with("refs/heads/"))
                {
                    return std::unexpected(Error{.code = 0, .message = what + ": unexpected git output line \"" + line + "\""});
                }
                refs[line.substr(space + 1)] = lowercase_ascii(line.substr(0, space));
            }
            return refs;
        }
    } // namespace

    std::expected<ListedBranchDeleteReport, Error> delete_listed_branches(
        const std::filesystem::path& repo_root, const std::filesystem::path& list_file, const ListedBranchDeleteOptions& options)
    {
        ListedBranchDeleteReport report;
        report.repo_root = repo_root;
        report.list_file = list_file;
        report.dry_run = options.dry_run;
        report.merged_into = options.merged_into.empty() ? std::string("HEAD") : options.merged_into;

        std::ifstream in(list_file, std::ios::binary);
        if (!in)
        {
            return std::unexpected(Error{.code = 0, .message = "cannot read the list file " + utf8_string(list_file)});
        }

        // (1) Parse every line; nothing runs before the whole file is known to be well formed.
        std::map<std::string, std::size_t> first_line_of_ref;
        std::string line;
        std::size_t line_number = 0;
        while (std::getline(in, line))
        {
            ++line_number;
            if (!line.empty() && line.back() == '\r')
            {
                line.pop_back();
            }
            std::size_t start = 0;
            while (start < line.size() && (line[start] == ' ' || line[start] == '\t'))
            {
                ++start;
            }
            std::size_t end = line.size();
            while (end > start && (line[end - 1] == ' ' || line[end - 1] == '\t'))
            {
                --end;
            }
            const std::string text = line.substr(start, end - start);
            if (text.empty() || text.front() == '#')
            {
                continue;
            }
            ListedBranchDeleteEntry entry{.line_number = line_number};
            const auto gap = text.find_first_of(" \t");
            const std::string sha = gap == std::string::npos ? text : text.substr(0, gap);
            std::string ref;
            if (gap != std::string::npos)
            {
                const auto ref_start = text.find_first_not_of(" \t", gap);
                ref = ref_start == std::string::npos ? std::string() : text.substr(ref_start);
            }
            std::string problem;
            if (gap == std::string::npos || ref.empty())
            {
                problem = "expected \"<40-hex sha> refs/heads/<name>\"";
            }
            else if (!is_full_hex_sha(sha))
            {
                problem = "\"" + sha + "\" is not a full 40-hex commit sha";
            }
            else if (ref.find_first_of(" \t") != std::string::npos)
            {
                problem = "more than two fields; expected \"<40-hex sha> refs/heads/<name>\"";
            }
            else
            {
                problem = listed_ref_problem(ref);
            }
            if (problem.empty())
            {
                if (const auto seen = first_line_of_ref.find(ref); seen != first_line_of_ref.end())
                {
                    problem = "the ref " + ref + " is already listed on line " + std::to_string(seen->second);
                }
            }
            if (!problem.empty())
            {
                entry.outcome = "malformed";
                entry.reason = "line " + std::to_string(line_number) + ": " + problem + " -- got \"" + text + "\"";
                ++report.malformed;
            }
            else
            {
                first_line_of_ref.emplace(ref, line_number);
                entry.sha = lowercase_ascii(sha);
                entry.ref = ref;
            }
            report.entries.push_back(std::move(entry));
        }
        if (report.malformed > 0)
        {
            report.refused = true;
            for (auto& entry : report.entries)
            {
                if (entry.outcome.empty())
                {
                    entry.outcome = "not-processed";
                    entry.reason = "the file has " + std::to_string(report.malformed) + " malformed line(s): nothing was done";
                }
            }
            return report;
        }
        if (report.entries.empty())
        {
            return report;
        }

        // (2) Read-only facts, once: the target, every branch ref, the merged refs, the checked-out branches.
        auto target = run_git(repo_root, {"rev-parse", "--verify", "--quiet", report.merged_into + "^{commit}"});
        if (!target)
        {
            return std::unexpected(target.error());
        }
        const std::string target_sha = lowercase_ascii(last_output_line(target->second));
        if (target->first != 0 || !is_full_hex_sha(target_sha))
        {
            return std::unexpected(
                Error{.code = 0, .message = "the merge target \"" + report.merged_into + "\" does not resolve to a commit in " + utf8_string(repo_root)});
        }
        report.merged_into_sha = target_sha;
        auto refs = read_branch_refs(repo_root, {"for-each-ref", "--format=%(objectname) %(refname)", "refs/heads"}, "listing the branch refs");
        if (!refs)
        {
            return std::unexpected(refs.error());
        }
        auto merged = read_branch_refs(repo_root, {"for-each-ref", "--merged=" + target_sha, "--format=%(objectname) %(refname)", "refs/heads"},
            "listing the merged branch refs");
        if (!merged)
        {
            return std::unexpected(merged.error());
        }
        auto worktrees = list_worktrees(repo_root);
        if (!worktrees)
        {
            return std::unexpected(worktrees.error());
        }

        // (3) One decision per line, then the compare-and-delete.
        for (auto& entry : report.entries)
        {
            const auto current = refs->find(entry.ref);
            const std::string short_name = entry.ref.substr(std::string_view("refs/heads/").size());
            const auto checked_out = std::find_if(worktrees->begin(), worktrees->end(),
                [&](const WorktreeListEntry& worktree) { return worktree.branch == short_name || worktree.branch == entry.ref; });
            const auto keep = [&](std::string reason) {
                entry.outcome = "kept";
                entry.reason = std::move(reason);
                ++report.kept;
            };
            if (current == refs->end())
            {
                keep("the ref does not exist (nothing to delete)");
                continue;
            }
            if (current->second != entry.sha)
            {
                keep("moved since the list was made: it points at " + short_sha12(current->second) + ", the list says " + short_sha12(entry.sha));
                continue;
            }
            if (checked_out != worktrees->end())
            {
                keep("checked out in the worktree " + utf8_string(checked_out->path));
                continue;
            }
            if (!options.is_recorded || !options.is_recorded(entry.ref, entry.sha))
            {
                keep("no record: no session row and no gate attestation names it");
                continue;
            }
            if (!merged->contains(entry.ref))
            {
                keep("not merged: " + short_sha12(entry.sha) + " is not reachable from " + report.merged_into + " (" + short_sha12(target_sha) + ")");
                continue;
            }
            if (options.dry_run)
            {
                entry.outcome = "would-delete";
                entry.reason = "still at the listed commit, recorded, merged into " + report.merged_into;
                ++report.would_delete;
                continue;
            }
            // Compare-and-delete: git refuses when the ref no longer points at entry.sha.
            auto deleted = run_git(repo_root, {"update-ref", "-d", entry.ref, entry.sha});
            if (!deleted || deleted->first != 0)
            {
                entry.outcome = "failed";
                entry.reason = "git update-ref -d refused: " + (deleted ? last_output_line(deleted->second) : deleted.error().message);
                ++report.failed;
                continue;
            }
            entry.outcome = "deleted";
            entry.reason = "was at the listed commit, recorded, merged into " + report.merged_into;
            ++report.deleted;
        }
        return report;
    }

    std::string format_listed_branch_delete_report(const ListedBranchDeleteReport& report)
    {
        std::ostringstream out;
        out << (report.dry_run ? "DRY RUN -- nothing below was deleted" : "REAL PASS") << " -- repo " << utf8_string(report.repo_root) << ", list "
            << utf8_string(report.list_file) << ", merged into " << report.merged_into
            << (report.merged_into_sha.empty() ? std::string() : " (" + short_sha12(report.merged_into_sha) + ")") << "\n";
        if (report.refused)
        {
            out << "REFUSED -- the list file has " << report.malformed << " malformed line(s); nothing was done\n";
        }
        out << "line | outcome | ref | commit | reason\n";
        for (const auto& entry : report.entries)
        {
            out << entry.line_number << " | " << entry.outcome << " | " << (entry.ref.empty() ? std::string("-") : entry.ref) << " | "
                << (entry.sha.empty() ? std::string("-") : entry.sha) << " | " << entry.reason << "\n";
        }
        out << "summary: lines=" << report.entries.size() << " deleted=" << report.deleted << " would_delete=" << report.would_delete
            << " kept=" << report.kept << " malformed=" << report.malformed << " failed=" << report.failed << "\n";
        return out.str();
    }

    // ======================================================================
    // The
    // quick-chat scratch directory sweep. See Worktree.hpp's section
    // comment for the policy; this is purely the mechanism.

    namespace
    {
        // "session-" + exactly 12 lowercase hex digits -- the one shape
        // generate_session_slug() ever gives a scratch dir. Stricter than
        // is_canonical_session_build_dir_name (no "-verify" variant).
        [[nodiscard]] bool is_scratch_leaf_name(const std::string& leaf)
        {
            if (leaf.size() != 20 || leaf.compare(0, 8, "session-") != 0)
            {
                return false;
            }
            for (std::size_t i = 8; i < leaf.size(); ++i)
            {
                const char c = leaf[i];
                if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')))
                {
                    return false;
                }
            }
            return true;
        }

        // `candidate` (already normalize_for_join'ed) is `dir` itself or
        // lies strictly under it at a real '/' boundary.
        [[nodiscard]] bool normalized_at_or_under(const std::string& dir, const std::string& candidate)
        {
            if (candidate == dir)
            {
                return true;
            }
            return candidate.size() > dir.size() && candidate.compare(0, dir.size(), dir) == 0 &&
                (dir.empty() || dir.back() == '/' || candidate[dir.size()] == '/');
        }

        enum class ScratchTreeScan
        {
            Clean,
            ContainsLink,
            TooLarge,
            Unreadable,
        };

        // Bounded walk of a scratch dir's tree: any reparse point anywhere
        // (a junction/symlink a remove_all could otherwise be tricked
        // through) or an implausibly big/deep tree (a scratch dir holds a
        // handful of small files) => not swept.
        [[nodiscard]] ScratchTreeScan scan_scratch_tree(const std::filesystem::path& dir)
        {
            constexpr std::size_t kMaxEntries = 20000;
            constexpr std::size_t kMaxDepth = 16;
            std::vector<std::pair<std::filesystem::path, std::size_t>> pending;
            pending.emplace_back(dir, 0);
            std::size_t seen = 0;
            while (!pending.empty())
            {
                const auto [current, depth] = std::move(pending.back());
                pending.pop_back();
                std::error_code ec;
                std::filesystem::directory_iterator it(current, std::filesystem::directory_options::skip_permission_denied, ec);
                if (ec)
                {
                    return ScratchTreeScan::Unreadable;
                }
                for (const std::filesystem::directory_iterator end{}; it != end; it.increment(ec))
                {
                    if (ec)
                    {
                        return ScratchTreeScan::Unreadable;
                    }
                    if (++seen > kMaxEntries)
                    {
                        return ScratchTreeScan::TooLarge;
                    }
                    const std::filesystem::path child = it->path();
                    if (is_reparse_point(child))
                    {
                        return ScratchTreeScan::ContainsLink;
                    }
                    std::error_code dir_ec;
                    if (it->is_directory(dir_ec) && !dir_ec)
                    {
                        if (depth + 1 > kMaxDepth)
                        {
                            return ScratchTreeScan::TooLarge;
                        }
                        pending.emplace_back(child, depth + 1);
                    }
                }
                if (ec)
                {
                    return ScratchTreeScan::Unreadable; // an increment failure ends the loop as the end iterator
                }
            }
            return ScratchTreeScan::Clean;
        }

        struct ScratchVerdict
        {
            std::string state; // "reapable" | "live" | "young" | "skip"
            std::string reason;
            double age_days = -1.0;
            std::vector<std::string> session_ids;
        };

        // The row/liveness/age half of the policy, shared by the first
        // classification pass and the real pass's pre-delete re-check so the
        // two can never disagree.
        [[nodiscard]] ScratchVerdict classify_quick_chat_scratch(
            const std::string& normalized_dir, const std::vector<SessionAgeRecord>& records, std::chrono::system_clock::time_point now,
            const std::function<bool(std::int64_t)>& pid_alive, double older_than_days, std::optional<double> dir_age_hours,
            double missing_row_grace_hours)
        {
            ScratchVerdict verdict;
            std::string live_reason;
            std::string unknown_reason;
            std::optional<std::chrono::system_clock::time_point> newest_terminal;
            for (const auto& record : records)
            {
                if (record.working_dir.empty() ||
                    !normalized_at_or_under(normalized_dir, normalize_for_join(path_from_utf8(record.working_dir))))
                {
                    continue;
                }
                verdict.session_ids.push_back(record.session_id);
                if (record.status != "exited" && record.status != "killed")
                {
                    if (live_reason.empty())
                    {
                        live_reason = "session " + record.session_id + " is " + (record.status.empty() ? "in an unknown state" : record.status);
                    }
                    continue;
                }
                if (record.os_pid && pid_alive(*record.os_pid))
                {
                    if (live_reason.empty())
                    {
                        live_reason = "session " + record.session_id + " is " + record.status + " but its pid " +
                            std::to_string(*record.os_pid) + " is still alive";
                    }
                    continue;
                }
                const std::string& stamp = record.closed_at.empty() ? record.updated_at : record.closed_at;
                const auto terminal_at = parse_storage_utc_timestamp(stamp);
                if (!terminal_at)
                {
                    if (unknown_reason.empty())
                    {
                        unknown_reason = "session " + record.session_id + " has no parseable closed_at/updated_at (\"" + stamp + "\")";
                    }
                    continue;
                }
                if (!newest_terminal || *terminal_at > *newest_terminal)
                {
                    newest_terminal = *terminal_at;
                }
            }

            if (verdict.session_ids.empty())
            {
                if (!dir_age_hours)
                {
                    verdict.state = "skip";
                    verdict.reason = "no agent_session row owns it and its own age could not be read -- left alone";
                    return verdict;
                }
                std::ostringstream text;
                text << std::fixed << std::setprecision(1) << *dir_age_hours << "h";
                if (*dir_age_hours < missing_row_grace_hours)
                {
                    verdict.state = "young";
                    verdict.reason = "no agent_session row, but the directory is only " + text.str() + " old (< " +
                        std::to_string(missing_row_grace_hours) + "h launch grace)";
                    return verdict;
                }
                verdict.age_days = std::max(0.0, *dir_age_hours / 24.0);
                verdict.state = "reapable";
                verdict.reason = "no agent_session row owns it (directory " + text.str() + " old)";
                return verdict;
            }
            if (!live_reason.empty())
            {
                verdict.state = "live";
                verdict.reason = live_reason;
                return verdict;
            }
            if (!unknown_reason.empty())
            {
                verdict.state = "skip";
                verdict.reason = unknown_reason + " -- left alone";
                return verdict;
            }
            const auto elapsed = now - *newest_terminal;
            verdict.age_days = std::max(0.0, std::chrono::duration<double, std::ratio<86400>>(elapsed).count());
            std::ostringstream age_text;
            age_text << std::fixed << std::setprecision(2) << verdict.age_days << "d";
            if (verdict.age_days < older_than_days)
            {
                verdict.state = "young";
                verdict.reason = "terminal for " + age_text.str() + " (< " + std::to_string(older_than_days) + "d threshold)";
                return verdict;
            }
            verdict.state = "reapable";
            verdict.reason = std::to_string(verdict.session_ids.size()) + " session(s) all terminal for " + age_text.str() + ", no live pid";
            return verdict;
        }

        [[nodiscard]] std::optional<double> scratch_dir_age_hours(
            const std::filesystem::path& dir, std::chrono::system_clock::time_point now)
        {
            std::error_code ec;
            const auto written = std::filesystem::last_write_time(dir, ec);
            if (ec)
            {
                return std::nullopt;
            }
            const auto written_sys = std::chrono::clock_cast<std::chrono::system_clock>(written);
            return std::max(0.0, std::chrono::duration<double, std::ratio<3600>>(now - written_sys).count());
        }
    } // namespace

    std::filesystem::path quick_chat_sweep_profile_dir()
    {
#ifdef _WIN32
        auto home = getenv_string("USERPROFILE");
#else
        auto home = getenv_string("HOME");
#endif
        return (home && !home->empty()) ? std::filesystem::path(*home) : std::filesystem::path{};
    }

    bool is_quick_chat_scratch_child(const std::filesystem::path& root, const std::filesystem::path& dir)
    {
        if (root.empty() || dir.empty())
        {
            return false;
        }
        if (!is_scratch_leaf_name(utf8_string(dir.filename())))
        {
            return false;
        }
        return normalize_for_join(dir.parent_path()) == normalize_for_join(root);
    }

    std::expected<QuickChatScratchReport, Error> sweep_quick_chat_scratch(
        const std::filesystem::path& root, const std::vector<SessionAgeRecord>& records, const QuickChatScratchSweepOptions& options)
    {
        QuickChatScratchReport report;
        report.root = root;
        report.dry_run = options.dry_run;
        report.older_than_days = options.older_than_days;

        const auto refuse = [](const std::string& why) {
            return std::unexpected(Error{.code = 1, .message = "sweep_quick_chat_scratch: refusing root -- " + why});
        };
        if (options.older_than_days < 0.0 || options.missing_row_grace_hours < 0.0)
        {
            return std::unexpected(Error{.code = 1, .message = "sweep_quick_chat_scratch: older_than_days and missing_row_grace_hours must be >= 0"});
        }
        if (root.empty())
        {
            return refuse("root is empty");
        }
        std::filesystem::path clean_root = root.lexically_normal();
        if (clean_root.filename().empty())
        {
            clean_root = clean_root.parent_path();
        }
        if (clean_root.empty() || clean_root == clean_root.root_path() || clean_root.filename().empty())
        {
            return refuse("\"" + utf8_string(root) + "\" is a drive/filesystem root");
        }
        if (!options.profile_dir.empty())
        {
            const std::string normalized_root = normalize_for_join(clean_root);
            const std::string normalized_profile = normalize_for_join(options.profile_dir);
            if (normalized_at_or_under(normalized_root, normalized_profile))
            {
                return refuse("\"" + utf8_string(root) + "\" is the user profile directory itself or one of its ancestors");
            }
        }
        std::error_code exists_ec;
        if (!std::filesystem::exists(clean_root, exists_ec) || exists_ec)
        {
            return report; // nothing there -- a valid empty report
        }
        if (is_reparse_point(clean_root))
        {
            return refuse("\"" + utf8_string(root) + "\" is itself a junction/symlink");
        }
        if (!std::filesystem::is_directory(clean_root, exists_ec) || exists_ec)
        {
            return refuse("\"" + utf8_string(root) + "\" is not a directory");
        }

        const auto pid_alive = options.pid_alive ? options.pid_alive : std::function<bool(std::int64_t)>(is_local_pid_alive);
        const auto now = options.now.value_or(std::chrono::system_clock::now());
        const std::string normalized_only_dir = options.only_dir.empty() ? std::string{} : normalize_for_join(options.only_dir);

        std::vector<std::filesystem::path> children;
        {
            std::error_code list_ec;
            std::filesystem::directory_iterator it(clean_root, std::filesystem::directory_options::skip_permission_denied, list_ec);
            if (list_ec)
            {
                return std::unexpected(Error{.code = 1, .message = "sweep_quick_chat_scratch: could not list " + utf8_string(clean_root) + ": " + list_ec.message()});
            }
            for (const std::filesystem::directory_iterator end{}; it != end; it.increment(list_ec))
            {
                if (list_ec)
                {
                    return std::unexpected(Error{.code = 1, .message = "sweep_quick_chat_scratch: could not list " + utf8_string(clean_root) + ": " + list_ec.message()});
                }
                const std::filesystem::path child = it->path();
                if (!normalized_only_dir.empty() && normalize_for_join(child) != normalized_only_dir)
                {
                    continue;
                }
                children.push_back(child);
            }
            if (list_ec)
            {
                return std::unexpected(Error{.code = 1, .message = "sweep_quick_chat_scratch: could not list " + utf8_string(clean_root) + ": " + list_ec.message()});
            }
        }
        std::sort(children.begin(), children.end());

        const auto tally = [&report](QuickChatScratchEntry entry) {
            if (entry.state == "live")
            {
                ++report.live;
            }
            else if (entry.state == "young")
            {
                ++report.young;
            }
            else if (entry.state == "skip")
            {
                ++report.skipped;
            }
            else if (entry.state == "reapable")
            {
                ++report.reapable;
            }
            else if (entry.state == "reaped")
            {
                ++report.reapable;
                ++report.reaped;
            }
            else if (entry.state == "failed")
            {
                ++report.reapable;
                ++report.failed;
            }
            report.entries.push_back(std::move(entry));
        };

        for (const auto& child : children)
        {
            QuickChatScratchEntry entry;
            entry.path = child;

            // Shape gates: a direct child (by construction), Kaarne's own
            // slug shape, a plain directory that is not a link.
            if (!is_quick_chat_scratch_child(clean_root, child))
            {
                entry.state = "skip";
                entry.reason = "not a `session-<12 hex>` directory -- not Kaarne-provisioned, left alone";
                tally(std::move(entry));
                continue;
            }
            std::error_code type_ec;
            if (is_reparse_point(child) || !std::filesystem::is_directory(child, type_ec) || type_ec)
            {
                entry.state = "skip";
                entry.reason = "not a plain directory (junction/symlink or file) -- never followed, left alone";
                tally(std::move(entry));
                continue;
            }

            const std::string normalized_child = normalize_for_join(child);
            const ScratchVerdict verdict = classify_quick_chat_scratch(
                normalized_child, records, now, pid_alive, options.older_than_days, scratch_dir_age_hours(child, now),
                options.missing_row_grace_hours);
            entry.state = verdict.state;
            entry.reason = verdict.reason;
            entry.age_days = verdict.age_days;
            entry.session_ids = verdict.session_ids;
            entry.had_session_row = !verdict.session_ids.empty();
            if (verdict.state != "reapable")
            {
                tally(std::move(entry));
                continue;
            }

            switch (scan_scratch_tree(child))
            {
            case ScratchTreeScan::Clean:
                break;
            case ScratchTreeScan::ContainsLink:
                entry.state = "skip";
                entry.reason = "contains a junction/symlink -- never followed, left alone";
                tally(std::move(entry));
                continue;
            case ScratchTreeScan::TooLarge:
                entry.state = "skip";
                entry.reason = "implausibly large/deep for a scratch dir -- left for manual review";
                tally(std::move(entry));
                continue;
            case ScratchTreeScan::Unreadable:
                entry.state = "skip";
                entry.reason = "could not be read -- left alone";
                tally(std::move(entry));
                continue;
            }

            if (options.dry_run)
            {
                entry.reason += " -- would remove";
                tally(std::move(entry)); // state stays "reapable"
                continue;
            }

            if (options.should_stop && options.should_stop())
            {
                entry.state = "skip";
                entry.reason = "stop requested (daemon shutting down) -- not reaped this pass";
                tally(std::move(entry));
                continue;
            }
            if (options.refresh_records)
            {
                const auto fresh = options.refresh_records();
                if (!fresh)
                {
                    entry.state = "skip";
                    entry.reason = "could not re-read session rows right before deleting -- skipped";
                    tally(std::move(entry));
                    continue;
                }
                const ScratchVerdict recheck = classify_quick_chat_scratch(
                    normalized_child, *fresh, now, pid_alive, options.older_than_days, scratch_dir_age_hours(child, now),
                    options.missing_row_grace_hours);
                if (recheck.state != "reapable")
                {
                    entry.state = recheck.state;
                    entry.session_ids = recheck.session_ids;
                    entry.had_session_row = !recheck.session_ids.empty();
                    entry.age_days = recheck.age_days;
                    entry.reason = "re-checked before deleting: " + recheck.reason;
                    tally(std::move(entry));
                    continue;
                }
            }
            if (is_reparse_point(child))
            {
                entry.state = "skip";
                entry.reason = "became a junction/symlink before deleting -- left alone";
                tally(std::move(entry));
                continue;
            }

            const bool removed = remove_directory_with_retry(child);
            std::error_code gone_ec;
            if (removed && !std::filesystem::exists(child, gone_ec))
            {
                entry.state = "reaped";
                entry.reason += " -- removed";
            }
            else
            {
                entry.state = "failed";
                entry.reason += " -- delete failed after retries, left in place";
            }
            tally(std::move(entry));
        }

        return report;
    }

    std::string format_quick_chat_scratch_table(const QuickChatScratchReport& report)
    {
        std::ostringstream out;
        out << std::fixed << std::setprecision(2);
        out << (report.dry_run ? "DRY RUN -- nothing below was deleted" : "REAL PASS") << " -- quick-chat root " << utf8_string(report.root)
            << ", terminal for >= " << report.older_than_days << "d\n";
        out << "state | age(d) | path | sessions | reason\n";
        for (const auto& entry : report.entries)
        {
            std::string sessions;
            for (const auto& id : entry.session_ids)
            {
                sessions += (sessions.empty() ? "" : ",") + id;
            }
            out << entry.state << " | ";
            if (entry.age_days < 0)
            {
                out << "-";
            }
            else
            {
                out << entry.age_days;
            }
            out << " | " << utf8_string(entry.path) << " | " << (sessions.empty() ? "-" : sessions) << " | " << entry.reason << "\n";
        }
        out << "summary: dirs=" << report.entries.size() << " live=" << report.live << " young=" << report.young
            << " skipped=" << report.skipped << " reapable=" << report.reapable << " reaped=" << report.reaped
            << " failed=" << report.failed << "\n";
        return out.str();
    }

    // ======================================================================
    // build-root disk BUDGET. See this section's own
    // Worktree.hpp header comment for the guard/exemption semantics; this
    // is purely the mechanism.

    std::string build_dir_kind_label(BuildDirKind kind)
    {
        switch (kind)
        {
        case BuildDirKind::Cmake:
            return "cmake";
        case BuildDirKind::Cargo:
        default:
            return "cargo";
        }
    }

    bool lock_file_is_held(const std::filesystem::path& lock_path)
    {
        std::error_code exists_ec;
        if (!std::filesystem::exists(lock_path, exists_ec) || exists_ec)
        {
            return false; // missing -- no build has ever run there, not a guard failure
        }
#ifdef _WIN32
        // dwShareMode=0 -- no sharing at all: this call itself fails with
        // ERROR_SHARING_VIOLATION iff some OTHER handle already has the
        // file open (cargo's/ninja's own advisory lock, held for the
        // duration of their build) -- exactly the exclusive-open
        // probe. Closed immediately on success
        // (this process never wants to actually hold the lock itself).
        const HANDLE handle =
            CreateFileW(lock_path.c_str(), GENERIC_READ, /*dwShareMode=*/0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (handle == INVALID_HANDLE_VALUE)
        {
            return true; // could not get exclusive access -- someone else holds it
        }
        CloseHandle(handle);
        return false;
#else
        const int fd = ::open(lock_path.c_str(), O_RDONLY);
        if (fd < 0)
        {
            return false; // couldn't even open it (permissions, a delete race) -- not a trustworthy "held" signal
        }
        const int rc = ::flock(fd, LOCK_EX | LOCK_NB);
        if (rc != 0)
        {
            ::close(fd);
            return true; // LOCK_NB refused -- another process holds it
        }
        ::flock(fd, LOCK_UN);
        ::close(fd);
        return false;
#endif
    }

    bool cmake_build_lock_held(const std::filesystem::path& build_dir)
    {
        return lock_file_is_held(build_dir / ".ninja_lock");
    }

    bool cargo_target_lock_held(const std::filesystem::path& cargo_target_dir)
    {
        return lock_file_is_held(cargo_target_dir / "debug" / ".cargo-lock")
            || lock_file_is_held(cargo_target_dir / "release" / ".cargo-lock");
    }

    bool any_running_session_under_dir(const std::vector<ReapSessionRecord>& records, const std::filesystem::path& dir_prefix)
    {
        const std::string normalized_prefix = normalize_for_join(dir_prefix);
        for (const auto& record : records)
        {
            if (!reap_status_holds_worktree(record.status) || record.working_dir.empty())
            {
                continue;
            }
            const std::string normalized_working_dir = normalize_for_join(path_from_utf8(record.working_dir));
            if (normalized_working_dir == normalized_prefix)
            {
                return true;
            }
            // Real '/'-boundary prefix compare -- same defensiveness
            // resolves_under/reap_worktrees' own registered-worktree loop
            // already apply, so "…/kaarne_repo_other" can never match a
            // prefix of "…/kaarne_repo".
            if (normalized_working_dir.size() > normalized_prefix.size()
                && normalized_working_dir.compare(0, normalized_prefix.size(), normalized_prefix) == 0
                && normalized_working_dir[normalized_prefix.size()] == '/')
            {
                return true;
            }
        }
        return false;
    }

    std::filesystem::file_time_type newest_file_mtime(const std::filesystem::path& dir)
    {
        // Same denylist/tolerance as worktree_disk_usage_bytes above --
        // deliberately the identical two names, not a third hand-copied
        // list.
        static constexpr std::array<const char*, 2> kSkipRecurseDirNames{"node_modules", ".git"};

        std::filesystem::file_time_type newest = std::filesystem::file_time_type::min();
        std::error_code construct_ec;
        auto it = std::filesystem::recursive_directory_iterator(
            dir, std::filesystem::directory_options::skip_permission_denied, construct_ec);
        if (construct_ec)
        {
            return newest; // missing/unreadable -- the oldest possible value, never a crash
        }
        const auto end = std::filesystem::recursive_directory_iterator();
        while (it != end)
        {
            std::error_code entry_ec;
            if (it->is_regular_file(entry_ec) && !entry_ec)
            {
                std::error_code time_ec;
                const auto mtime = it->last_write_time(time_ec);
                if (!time_ec && mtime > newest)
                {
                    newest = mtime;
                }
            }
            else if (it->is_directory(entry_ec) && !entry_ec)
            {
                const std::string name = utf8_string(it->path().filename());
                if (std::find_if(kSkipRecurseDirNames.begin(), kSkipRecurseDirNames.end(),
                        [&](const char* skip) { return name == skip; }) != kSkipRecurseDirNames.end())
                {
                    it.disable_recursion_pending();
                }
            }
            std::error_code increment_ec;
            it.increment(increment_ec);
            if (increment_ec)
            {
                break; // a real iterator error -- stop rather than loop on a stuck entry
            }
        }
        return newest;
    }

    namespace
    {
        // "%Y-%m-%dT%H:%M:%SZ", UTC -- the board/log/table's own
        // last-write rendering. file_time_type::min() (newest_file_mtime's
        // own "empty directory" sentinel) prints as "-", never a bogus
        // 1601/1970 timestamp.
        [[nodiscard]] std::string format_file_time_utc(std::filesystem::file_time_type time)
        {
            if (time == std::filesystem::file_time_type::min())
            {
                return "-";
            }
            const auto system_time = std::chrono::clock_cast<std::chrono::system_clock>(time);
            const std::time_t tt = std::chrono::system_clock::to_time_t(system_time);
            std::tm tm_utc{};
            Platform::utc_tm(tt, tm_utc);
            std::ostringstream out;
            out << std::put_time(&tm_utc, "%Y-%m-%dT%H:%M:%SZ");
            return out.str();
        }
    } // namespace

    namespace
    {
        // test-only seam onto
        // walk_build_dir_usage_and_mtime's own walk count, see that
        // function's own Worktree.hpp comment. A plain (non-atomic)
        // counter would be fine too -- doctest runs this suite single-
        // threaded -- but std::atomic costs nothing here and matches this
        // file's own general caution around shared mutable state.
        std::atomic<std::uint64_t> g_build_dir_walk_count{0};

        // A second test-only
        // seam, this one for the shutdown-race regression test rather than
        // the "one walk not two" property g_build_dir_walk_count proves.
        // See set_slow_build_dir_walk_for_test's own Worktree.hpp comment
        // for what flipping this does and why. Also atomic even though
        // doctest runs single-threaded: the background census-refresh
        // thread (Server::run_periodic_build_census_refresh) reads it from
        // a different OS thread than the test that set it.
        std::atomic<bool> g_slow_build_dir_walk_for_test{false};
    } // namespace

    void reset_build_dir_walk_count_for_test()
    {
        g_build_dir_walk_count.store(0);
    }

    std::uint64_t build_dir_walk_count_for_test()
    {
        return g_build_dir_walk_count.load();
    }

    void set_slow_build_dir_walk_for_test(bool slow)
    {
        g_slow_build_dir_walk_for_test.store(slow);
    }

    DirUsageAndMtime walk_build_dir_usage_and_mtime(const std::filesystem::path& dir)
    {
        // Same denylist as worktree_disk_usage_bytes/newest_file_mtime
        // above -- deliberately the identical two names, not a third
        // hand-copied list.
        static constexpr std::array<const char*, 2> kSkipRecurseDirNames{"node_modules", ".git"};

        DirUsageAndMtime result;
        std::error_code construct_ec;
        auto it = std::filesystem::recursive_directory_iterator(
            dir, std::filesystem::directory_options::skip_permission_denied, construct_ec);
        if (construct_ec)
        {
            return result; // missing/unreadable -- zero bytes, the oldest possible mtime, never a crash
        }
        // Counted ONCE per successful construction -- i.e. once per real
        // walk of `dir`, never once per file visited inside it. This is
        // the exact seam a test uses to prove "one walk per build dir,"
        // not two.
        g_build_dir_walk_count.fetch_add(1);

        // Deliberately AFTER
        // the walk-count increment above (a slow walk still counts as a
        // walk) and BEFORE any real directory traversal, so a shutdown
        // test can reliably land a Server destructor's request_stop()/
        // join() while this call is still on the stack: real disk walks
        // over a couple of temp-dir entries finish in microseconds, far
        // too fast to hit the tick-in-progress window deterministically
        // without this. Off by default (production never pays this).
        if (g_slow_build_dir_walk_for_test.load())
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
        }

        const auto end = std::filesystem::recursive_directory_iterator();
        while (it != end)
        {
            std::error_code entry_ec;
            if (it->is_regular_file(entry_ec) && !entry_ec)
            {
                std::error_code size_ec;
                if (const auto size = it->file_size(size_ec); !size_ec)
                {
                    result.bytes += size;
                }
                std::error_code time_ec;
                if (const auto mtime = it->last_write_time(time_ec); !time_ec && mtime > result.newest_mtime)
                {
                    result.newest_mtime = mtime;
                }
            }
            else if (it->is_directory(entry_ec) && !entry_ec)
            {
                const std::string name = utf8_string(it->path().filename());
                if (std::find_if(kSkipRecurseDirNames.begin(), kSkipRecurseDirNames.end(),
                        [&](const char* skip) { return name == skip; }) != kSkipRecurseDirNames.end())
                {
                    it.disable_recursion_pending();
                }
            }
            std::error_code increment_ec;
            it.increment(increment_ec);
            if (increment_ec)
            {
                break; // a real iterator error -- stop rather than loop on a stuck entry
            }
        }
        return result;
    }

    bool is_hardcoded_protected_build_dir_slug(const std::string& slug)
    {
        // The ONE list. packaging/windows/reap-build-dirs.ps1 has no copy:
        // it parses the string literals of this function body from this file
        // at run time (Get-ProtectedSlugsFromSource), and its self-test fails
        // when a hand copy drifts from it. Keep
        // the slugs as plain string literals here, one per line.
        static constexpr std::array<std::string_view, 4> kProtectedSlugs{
            "session-8e280797a5f3",        // held fork branch
            "session-4b8c720f3d9d",        // fork clone + provenance
            "session-4b8c720f3d9d-verify", // fork clone + provenance
            "session-0184e4538293",        // read-only sccache source
        };
        return std::find(kProtectedSlugs.begin(), kProtectedSlugs.end(), slug) != kProtectedSlugs.end();
    }

    bool is_canonical_session_build_dir_name(const std::string& slug)
    {
        // Mirrors packaging/windows/reap-build-dirs.ps1's own
        // `$SessionDirPattern = '^session-[0-9a-f]{12}(-verify)?$'` byte
        // for byte -- see that script's own comment just above its
        // definition and this function's own Worktree.hpp declaration
        // comment. No <regex> dependency: this codebase already parses
        // fixed shapes like this by hand (sanitize_identifier, above), and
        // the shape here is simple enough that a manual walk is both
        // cheaper and easier to eyeball against the PowerShell literal
        // than a regex object would be.
        static constexpr std::string_view kPrefix = "session-";
        static constexpr std::string_view kVerifySuffix = "-verify";
        constexpr std::size_t kHexLen = 12;

        std::string_view remaining(slug);
        if (remaining.size() <= kPrefix.size() || remaining.substr(0, kPrefix.size()) != kPrefix)
        {
            return false;
        }
        remaining.remove_prefix(kPrefix.size());

        if (remaining.size() > kVerifySuffix.size() &&
            remaining.substr(remaining.size() - kVerifySuffix.size()) == kVerifySuffix)
        {
            remaining.remove_suffix(kVerifySuffix.size());
        }

        if (remaining.size() != kHexLen)
        {
            return false;
        }
        return std::all_of(remaining.begin(), remaining.end(),
            [](unsigned char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
    }

    BuildBudgetCandidate build_budget_candidate_from_cached(
        const std::filesystem::path& path, BuildDirKind kind, std::uint64_t size_bytes,
        std::filesystem::file_time_type last_write, bool lock_held, const std::vector<ReapSessionRecord>& session_records)
    {
        BuildBudgetCandidate candidate;
        candidate.path = path;
        candidate.kind = kind;
        candidate.size_bytes = size_bytes;
        candidate.last_write = last_write;
        candidate.lock_held = lock_held;

        std::vector<std::string> reasons;
        if (candidate.lock_held)
        {
            reasons.push_back("guarded: lock file held (builder active)");
        }

        if (!resolves_under(build_root(), path))
        {
            candidate.exempt = true;
            reasons.push_back("exempt: resolves outside build_root()");
        }

        if (kind == BuildDirKind::Cmake)
        {
            const std::string repo_dir_name = utf8_string(path.parent_path().filename());
            const std::string slug = utf8_string(path.filename());
            if (!candidate.exempt && is_primary_checkout_build_dir_slug(repo_dir_name, slug))
            {
                candidate.exempt = true;
                reasons.push_back("exempt: primary checkout's central build dir");
            }
            // The automatic budget tick is one of the
            // "Kaarne's automatic reaper" mechanisms, same as reap_worktrees' classify_and_act/stray-
            // central-dir sweep above: a Cmake build dir whose own slug
            // isn't shaped session-<12 hex>[-verify] (and isn't the
            // primary checkout's own "-main" dir, already excluded above)
            // was never provisioned by Kaarne and is exempt from automatic
            // eviction regardless of age/size -- reused from
            // is_canonical_session_build_dir_name, never a second
            // shape check. No `include_non_canonical` escape hatch here
            // -- unlike reap_worktrees' CLI surface, the budget tick has
            // no owner-run manual override; `reap_mode="manual"` (run_
            // build_budget_tick) is that override already.
            if (!candidate.exempt && !is_canonical_session_build_dir_name(slug))
            {
                candidate.exempt = true;
                reasons.push_back("exempt: non-canonical name -- not Kaarne-provisioned, left for manual review");
            }
            if (!candidate.exempt && is_hardcoded_protected_build_dir_slug(slug))
            {
                candidate.exempt = true;
                reasons.push_back("exempt: hardcoded protected slug (owner keep-list)");
            }

            const std::filesystem::path presumed_worktree =
                central_worktrees_root() / path_from_utf8(repo_dir_name) / path_from_utf8(slug);
            candidate.running_session = any_running_session_for_working_dir(session_records, presumed_worktree);
            if (candidate.running_session)
            {
                reasons.push_back("guarded: running session for this worktree");
            }
        }
        else // BuildDirKind::Cargo
        {
            const std::string filename = utf8_string(path.filename());
            static constexpr std::string_view kCargoTargetPrefix = "cargo-target-";
            const std::string repo_dir_name =
                filename.size() > kCargoTargetPrefix.size() ? filename.substr(kCargoTargetPrefix.size()) : filename;

            const std::filesystem::path repo_worktrees_dir = central_worktrees_root() / path_from_utf8(repo_dir_name);
            candidate.running_session = any_running_session_under_dir(session_records, repo_worktrees_dir);
            if (candidate.running_session)
            {
                reasons.push_back("guarded: running session for a worktree of this repo");
            }
        }

        if (reasons.empty())
        {
            candidate.reason = "eligible";
        }
        else
        {
            std::ostringstream joined;
            for (std::size_t i = 0; i < reasons.size(); ++i)
            {
                if (i > 0)
                {
                    joined << "; ";
                }
                joined << reasons[i];
            }
            candidate.reason = joined.str();
        }

        return candidate;
    }

    BuildBudgetCandidate probe_build_budget_candidate(
        const std::filesystem::path& path, BuildDirKind kind, const std::vector<ReapSessionRecord>& session_records)
    {
        // ONE combined walk (walk_build_dir_usage_
        // and_mtime) instead of the two separate worktree_disk_usage_
        // bytes()/newest_file_mtime() calls this used to make; guard/
        // exempt/reason composition is shared with the persisted-census
        // path via build_budget_candidate_from_cached, so the two can
        // never drift on what counts as "eligible."
        const DirUsageAndMtime usage = walk_build_dir_usage_and_mtime(path);
        const bool locked = kind == BuildDirKind::Cmake ? cmake_build_lock_held(path) : cargo_target_lock_held(path);
        return build_budget_candidate_from_cached(path, kind, usage.bytes, usage.newest_mtime, locked, session_records);
    }

    namespace
    {
        // census_build_budget's own directory-
        // enumeration loop, extracted so refresh_build_census below can
        // walk the SAME build_root() layout (one level deep: an immediate
        // `cargo-target-*` child is one Cargo candidate; every other
        // immediate child is a repo-slug container whose own children,
        // one level deeper, are Cmake candidates) without a second, hand-
        // copied traversal that could silently drift from this one. Pure
        // enumeration -- no probing, no disk-usage walk, just paths +
        // kind.
        [[nodiscard]] std::vector<std::pair<std::filesystem::path, BuildDirKind>> enumerate_build_dirs()
        {
            std::vector<std::pair<std::filesystem::path, BuildDirKind>> result;
            const std::filesystem::path root = build_root();

            std::error_code exists_ec;
            if (!std::filesystem::exists(root, exists_ec) || exists_ec)
            {
                return result; // no build_root() on disk yet -- nothing to enumerate, not an error
            }

            std::error_code iter_ec;
            std::filesystem::directory_iterator it(root, iter_ec);
            const std::filesystem::directory_iterator end;
            for (; !iter_ec && it != end; it.increment(iter_ec))
            {
                std::error_code is_dir_ec;
                if (!it->is_directory(is_dir_ec) || is_dir_ec)
                {
                    continue;
                }
                const std::string name = utf8_string(it->path().filename());
                if (name.starts_with("cargo-target-"))
                {
                    result.emplace_back(it->path(), BuildDirKind::Cargo);
                    continue;
                }

                std::error_code inner_iter_ec;
                std::filesystem::directory_iterator inner(it->path(), inner_iter_ec);
                const std::filesystem::directory_iterator inner_end;
                for (; !inner_iter_ec && inner != inner_end; inner.increment(inner_iter_ec))
                {
                    std::error_code inner_is_dir_ec;
                    if (!inner->is_directory(inner_is_dir_ec) || inner_is_dir_ec)
                    {
                        continue;
                    }
                    result.emplace_back(inner->path(), BuildDirKind::Cmake);
                }
            }
            return result;
        }

        // The exact same "starts with cargo-target-" rule enumerate_
        // build_dirs uses to classify a build_root()-level child --
        // reused to infer a persisted census entry's own BuildDirKind
        // back from its path (BuildCensusEntry deliberately doesn't
        // persist `kind` on disk, see its own Worktree.hpp comment).
        [[nodiscard]] BuildDirKind infer_build_dir_kind_from_path(const std::filesystem::path& path)
        {
            const std::string name = utf8_string(path.filename());
            return name.starts_with("cargo-target-") ? BuildDirKind::Cargo : BuildDirKind::Cmake;
        }
    } // namespace

    BuildBudgetCensus census_build_budget(const std::vector<ReapSessionRecord>& session_records)
    {
        BuildBudgetCensus census;
        for (const auto& [path, kind] : enumerate_build_dirs())
        {
            census.candidates.push_back(probe_build_budget_candidate(path, kind, session_records));
        }
        for (const auto& candidate : census.candidates)
        {
            census.total_bytes += candidate.size_bytes;
        }
        return census;
    }

    bool is_build_root_litter_name(std::string_view name)
    {
        if (name.starts_with("kaarne_") || name.starts_with("kr_") || name == "scratch")
        {
            return true;
        }
        return name.starts_with("session-") && (name.ends_with("-env") || name.ends_with("-scratch"));
    }

    BuildRootLitter scan_build_root_litter(const std::filesystem::path& root, std::size_t max_entries, std::size_t max_walk_nodes)
    {
        BuildRootLitter litter;
        std::error_code ec;
        std::filesystem::directory_iterator it(root, ec);
        const std::filesystem::directory_iterator end;
        std::vector<std::filesystem::path> litter_paths;
        std::vector<std::string> names;
        for (; !ec && it != end; it.increment(ec))
        {
            if (litter.entries >= max_entries)
            {
                litter.truncated = true;
                break;
            }
            ++litter.entries;
            const std::string name = utf8_string(it->path().filename());
            if (is_build_root_litter_name(name))
            {
                litter_paths.push_back(it->path());
                names.push_back(name);
            }
        }
        litter.count = litter_paths.size();
        std::sort(names.begin(), names.end());
        for (std::size_t i = 0; i < names.size() && i < 5; ++i)
        {
            litter.sample.push_back(names[i]);
        }

        std::size_t nodes = 0;
        for (const auto& path : litter_paths)
        {
            if (nodes >= max_walk_nodes)
            {
                litter.truncated = true;
                break;
            }
            std::error_code stat_ec;
            ++nodes;
            if (std::filesystem::is_symlink(path, stat_ec))
            {
                continue;
            }
            if (!std::filesystem::is_directory(path, stat_ec))
            {
                const auto size = std::filesystem::file_size(path, stat_ec);
                if (!stat_ec)
                {
                    litter.bytes += size;
                }
                continue;
            }
            std::error_code walk_ec;
            std::filesystem::recursive_directory_iterator walk(path, std::filesystem::directory_options::skip_permission_denied, walk_ec);
            const std::filesystem::recursive_directory_iterator walk_end;
            for (; !walk_ec && walk != walk_end; walk.increment(walk_ec))
            {
                if (++nodes > max_walk_nodes)
                {
                    litter.truncated = true;
                    break;
                }
                std::error_code entry_ec;
                if (walk->is_symlink(entry_ec))
                {
                    walk.disable_recursion_pending();
                    continue;
                }
                if (walk->is_regular_file(entry_ec) && !entry_ec)
                {
                    const auto size = walk->file_size(entry_ec);
                    if (!entry_ec)
                    {
                        litter.bytes += size;
                    }
                }
            }
        }
        return litter;
    }

    bool census_gate_lock_present()
    {
        std::error_code ec;
        return std::filesystem::exists(build_root() / ".gate-lock", ec) && !ec;
    }

    PersistedBuildCensus refresh_build_census(const std::optional<PersistedBuildCensus>& previous, std::chrono::seconds interval)
    {
        PersistedBuildCensus result;
        result.at = std::chrono::system_clock::now();
        result.interval = interval;

        std::unordered_map<std::string, const BuildCensusEntry*> previous_by_path;
        if (previous)
        {
            previous_by_path.reserve(previous->entries.size());
            for (const auto& entry : previous->entries)
            {
                previous_by_path.emplace(utf8_string(entry.path), &entry);
            }
        }

        for (const auto& [dir_path, kind] : enumerate_build_dirs())
        {
            BuildCensusEntry entry;
            entry.path = dir_path;
            entry.kind = kind;

            const bool locked = kind == BuildDirKind::Cmake ? cmake_build_lock_held(dir_path) : cargo_target_lock_held(dir_path);
            if (locked)
            {
                entry.guard = "locked";
                // Carry the PREVIOUS tick's own value forward -- an
                // honest "don't know if this changed" rather than a
                // fabricated 0 for a dir this refresher has seen before.
                // A dir found already locked on the very first tick ever
                // (no `previous` to carry from) simply reports the zero
                // value, having nothing else to report.
                if (auto found = previous_by_path.find(utf8_string(dir_path)); found != previous_by_path.end())
                {
                    entry.bytes = found->second->bytes;
                    entry.newest_mtime = found->second->newest_mtime;
                }
            }
            else
            {
                const DirUsageAndMtime walked = walk_build_dir_usage_and_mtime(dir_path);
                entry.bytes = walked.bytes;
                entry.newest_mtime = walked.newest_mtime;
                // entry.guard stays "" -- walked fresh this tick.
            }

            result.entries.push_back(std::move(entry));
        }

        return result;
    }

    std::filesystem::path build_census_path()
    {
        return build_root() / "census.json";
    }

    std::string format_system_time_utc(std::chrono::system_clock::time_point time)
    {
        const std::time_t tt = std::chrono::system_clock::to_time_t(time);
        std::tm tm_utc{};
        Platform::utc_tm(tt, tm_utc);
        std::ostringstream out;
        out << std::put_time(&tm_utc, "%Y-%m-%dT%H:%M:%SZ");
        return out.str();
    }

    std::expected<void, Error> write_build_census_json(const PersistedBuildCensus& census)
    {
        const std::filesystem::path final_path = build_census_path();
        std::error_code dir_ec;
        std::filesystem::create_directories(final_path.parent_path(), dir_ec);

        nlohmann::json entries_json = nlohmann::json::array();
        for (const auto& entry : census.entries)
        {
            std::int64_t newest_mtime_unix_seconds = 0;
            if (entry.newest_mtime != std::filesystem::file_time_type::min())
            {
                const auto system_time = std::chrono::clock_cast<std::chrono::system_clock>(entry.newest_mtime);
                newest_mtime_unix_seconds = std::chrono::duration_cast<std::chrono::seconds>(system_time.time_since_epoch()).count();
            }
            entries_json.push_back(nlohmann::json{
                {"path", utf8_string(entry.path)},
                {"bytes", entry.bytes},
                {"newestMtime", newest_mtime_unix_seconds},
                {"guard", entry.guard},
            });
        }

        nlohmann::json object{
            {"at", census.at ? nlohmann::json(format_system_time_utc(*census.at)) : nlohmann::json(nullptr)},
            {"interval", static_cast<std::int64_t>(census.interval.count())},
            {"entries", entries_json},
        };
        // The folder census, additive -- every
        // reader of `entries` above sees exactly what it saw before.
        if (census.folders)
        {
            object["folders"] = folder_census_to_json(*census.folders);
        }
        // The reclaim listing, additive the same way.
        if (census.reclaim)
        {
            object["reclaim"] = reclaim_listing_to_json(*census.reclaim);
        }

        // Atomic: write to a temp file next to the real one, then rename
        // over it -- a concurrent reader (a human `cat`-ing census.json,
        // or a future daemon restart that decides to load it) never
        // observes a half-written file.
        std::filesystem::path temp_path = final_path;
        temp_path += ".tmp";

        std::ofstream out(temp_path, std::ios::binary | std::ios::trunc);
        if (!out)
        {
            return std::unexpected(
                Error{.code = 0, .message = "write_build_census_json: could not open " + utf8_string(temp_path) + " for writing"});
        }
        out << object.dump(2) << "\n";
        if (!out)
        {
            return std::unexpected(Error{.code = 0, .message = "write_build_census_json: write failed"});
        }
        out.close();

        std::error_code rename_ec;
        std::filesystem::rename(temp_path, final_path, rename_ec);
        if (rename_ec)
        {
            return std::unexpected(
                Error{.code = 0, .message = "write_build_census_json: rename failed: " + rename_ec.message()});
        }
        return {};
    }

    BuildBudgetCensus build_budget_census_from_persisted(
        const PersistedBuildCensus& persisted, const std::vector<ReapSessionRecord>& session_records)
    {
        BuildBudgetCensus census;
        census.candidates.reserve(persisted.entries.size());
        for (const auto& entry : persisted.entries)
        {
            const BuildDirKind kind = infer_build_dir_kind_from_path(entry.path);
            const bool locked = entry.guard == "locked";
            census.candidates.push_back(
                build_budget_candidate_from_cached(entry.path, kind, entry.bytes, entry.newest_mtime, locked, session_records));
        }
        for (const auto& candidate : census.candidates)
        {
            census.total_bytes += candidate.size_bytes;
        }
        return census;
    }

    std::uint64_t build_root_used_bytes()
    {
        std::uint64_t total = 0;
        const std::filesystem::path root = build_root();

        std::error_code exists_ec;
        if (!std::filesystem::exists(root, exists_ec) || exists_ec)
        {
            return 0;
        }

        std::error_code iter_ec;
        std::filesystem::directory_iterator it(root, iter_ec);
        const std::filesystem::directory_iterator end;
        for (; !iter_ec && it != end; it.increment(iter_ec))
        {
            std::error_code is_dir_ec;
            if (!it->is_directory(is_dir_ec) || is_dir_ec)
            {
                continue;
            }
            const std::string name = utf8_string(it->path().filename());
            if (name.starts_with("cargo-target-"))
            {
                total += worktree_disk_usage_bytes(it->path());
                continue;
            }

            std::error_code inner_iter_ec;
            std::filesystem::directory_iterator inner(it->path(), inner_iter_ec);
            const std::filesystem::directory_iterator inner_end;
            for (; !inner_iter_ec && inner != inner_end; inner.increment(inner_iter_ec))
            {
                std::error_code inner_is_dir_ec;
                if (!inner->is_directory(inner_is_dir_ec) || inner_is_dir_ec)
                {
                    continue;
                }
                total += worktree_disk_usage_bytes(inner->path());
            }
        }
        return total;
    }

    BuildBudgetEvictionPlan plan_build_budget_eviction(const BuildBudgetCensus& census, std::uint64_t budget_bytes)
    {
        BuildBudgetEvictionPlan plan;
        plan.used_bytes = census.total_bytes;
        plan.budget_bytes = budget_bytes;
        if (plan.used_bytes <= budget_bytes)
        {
            return plan; // already at or under budget -- nothing to evict
        }
        plan.over_budget_bytes = plan.used_bytes - budget_bytes;

        std::vector<BuildBudgetCandidate> eligible;
        for (const auto& candidate : census.candidates)
        {
            if (candidate.eligible())
            {
                eligible.push_back(candidate);
            }
        }
        // True LRU order -- oldest last-write first. std::stable_sort so
        // two candidates with an identical last_write (an empty directory,
        // say -- both file_time_type::min()) keep the census's own
        // deterministic order rather than an arbitrary one.
        std::stable_sort(eligible.begin(), eligible.end(), [](const BuildBudgetCandidate& a, const BuildBudgetCandidate& b) {
            return a.last_write < b.last_write;
        });

        std::uint64_t freed = 0;
        for (const auto& candidate : eligible)
        {
            if (freed >= plan.over_budget_bytes)
            {
                break; // never over-evict -- stop the instant we'd be at or under budget
            }
            plan.to_evict.push_back(candidate);
            freed += candidate.size_bytes;
        }
        return plan;
    }

    BuildBudgetDeleteOutcome reap_one_build_candidate(
        const std::filesystem::path& path, BuildDirKind kind, const std::vector<ReapSessionRecord>& session_records)
    {
        BuildBudgetDeleteOutcome outcome;

        // Never trust a caller's own (possibly stale, possibly client-
        // supplied) BuildBudgetCandidate -- re-probe every guard fresh,
        // right here, immediately before any delete.
        const BuildBudgetCandidate fresh = probe_build_budget_candidate(path, kind, session_records);
        if (!fresh.eligible())
        {
            outcome.deleted = false;
            outcome.reason = fresh.reason;
            return outcome;
        }

        if (remove_directory_with_retry(path))
        {
            outcome.deleted = true;
            outcome.bytes_freed = fresh.size_bytes;
            outcome.reason = "deleted";
        }
        else
        {
            outcome.deleted = false;
            outcome.reason = "delete failed after retries (sharing violation?)";
        }
        return outcome;
    }

    BuildBudgetTickResult run_build_budget_tick(
        const std::string& reap_mode, std::uint64_t budget_bytes, const std::vector<ReapSessionRecord>& session_records,
        const std::optional<PersistedBuildCensus>& persisted_census, double min_idle_hours)
    {
        BuildBudgetTickResult result;
        if (reap_mode != "auto")
        {
            return result; // manual (or anything else) -- never deletes, never even computes a census
        }
        result.ran = true;
        // Consume the background refresher's own
        // persisted census (never walk build_root() here) when one is
        // available; falls back to the old live census_build_budget()
        // walk only when `persisted_census` is nullopt (no refresher tick
        // has completed yet, or a caller/test that doesn't pass one) --
        // see this function's own Worktree.hpp declaration comment.
        BuildBudgetCensus census = persisted_census
            ? build_budget_census_from_persisted(*persisted_census, session_records)
            : census_build_budget(session_records);
        // build_reap_after_hours:
        // a candidate written to within `min_idle_hours` (by the census's
        // own last_write) is not eligible this tick. Its bytes still count
        // toward used_bytes (it is still on disk). 0 = no-op.
        if (min_idle_hours > 0.0)
        {
            const auto now = std::filesystem::file_time_type::clock::now();
            for (auto& candidate : census.candidates)
            {
                if (!candidate.eligible() || candidate.last_write == std::filesystem::file_time_type::min())
                {
                    continue;
                }
                const double idle_hours = std::chrono::duration<double, std::ratio<3600>>(now - candidate.last_write).count();
                if (idle_hours < min_idle_hours)
                {
                    candidate.exempt = true;
                    candidate.reason = idle_guard_reason(std::max(0.0, idle_hours), min_idle_hours);
                }
            }
        }
        result.plan = plan_build_budget_eviction(census, budget_bytes);
        result.outcomes.reserve(result.plan.to_evict.size());
        for (const auto& candidate : result.plan.to_evict)
        {
            // Re-checked fresh right before the delete (a build may have
            // written since the census) -- never trust a stale probe.
            if (const auto idle = build_dir_idle_below(candidate.path, min_idle_hours))
            {
                result.outcomes.push_back(
                    BuildBudgetDeleteOutcome{.deleted = false, .bytes_freed = 0, .reason = idle_guard_reason(*idle, min_idle_hours)});
                continue;
            }
            result.outcomes.push_back(reap_one_build_candidate(candidate.path, candidate.kind, session_records));
        }
        return result;
    }

    std::string format_build_budget_candidates_table(
        const BuildBudgetCensus& census, std::uint64_t budget_bytes, const std::string& reap_mode)
    {
        std::ostringstream out;
        out << "path | kind | size(MB) | lastWrite(UTC) | lockHeld | runningSession | exempt | eligible | reason\n";
        out << std::fixed << std::setprecision(2);
        for (const auto& candidate : census.candidates)
        {
            out << utf8_string(candidate.path) << " | " << build_dir_kind_label(candidate.kind) << " | "
                << bytes_to_mb(candidate.size_bytes) << " | " << format_file_time_utc(candidate.last_write) << " | "
                << (candidate.lock_held ? "true" : "false") << " | " << (candidate.running_session ? "true" : "false") << " | "
                << (candidate.exempt ? "true" : "false") << " | " << (candidate.eligible() ? "true" : "false") << " | "
                << candidate.reason << "\n";
        }
        const BuildBudgetEvictionPlan plan = plan_build_budget_eviction(census, budget_bytes);
        out << "summary: used_bytes=" << census.total_bytes << " budget_bytes=" << budget_bytes
            << " over_budget_bytes=" << plan.over_budget_bytes << " reap_mode=" << reap_mode
            << " candidates_to_evict=" << plan.to_evict.size() << "\n";
        return out.str();
    }
} // namespace kaarne::Orchestrator
